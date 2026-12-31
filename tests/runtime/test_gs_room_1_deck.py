"""Small deterministic timing models and CLI tests. No Godot process or hardware needed."""

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gs_room_1 as room  # noqa: E402
from test_gs_room_1_flight_report import observation, samples  # noqa: E402

SPEC = importlib.util.spec_from_file_location("deck", Path(__file__).with_name("gs_room_1_deck.py"))
deck = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(deck)


def model(stall_frame=-1):
    """Model exact boundaries, fixed scene time and delayed measurements with one gap."""
    phases = deck.flight.PHASES
    times = [33.333] * 5520
    times[17], times[4800] = 33.334, 81
    if stall_frame >= 0:
        times[stall_frame] = 80
    rows = samples(times)
    gpu = [4.0] * len(rows)
    gpu[0], gpu[1300] = 1000 / 30, 55
    gpu[720:800] = [40.0] * 80
    cooldown = [observation(900 + len(rows) + i) for i in range(3)]
    for phase, (begin, end) in phases.items():
        for i in range(begin * 60, end * 60):
            level = int(4140 <= i < 5280)
            rows[i].update(observation(900 + i))
            rows[i].update(frame=i, phase=phase, local_frame=i - begin * 60, gpu_ms=gpu[i],
                           level=level, source_generation=7 + level, drawn_splats=10, dropped_sources=0,
                           drop_signal_samples=i, overflow_drop_events=0, sampled_dropped_records_total=0,
                           raster_tile_cap_drop_events=0)
    for i, row in enumerate((rows + cooldown)[2:-1]):
        row["gpu_frame_ms"] = gpu[i]
    rows[-1].update(gpu_valid=False, gpu_frame=None, gpu_ms=None)
    cooldown[1].update(gpu_frame_valid=False, gpu_frame_ms=None)
    record = {"schema": "gs-room-1/flight/v1", "complete": True, "problem": "", "section": "",
              "content": "generated", "inspection": False, "scene_hz": 60, "stall_frame": -1,
              "frame_basis": "post_draw_to_post_draw", "render_thread": False, "warmup_ms": 400,
              "phases": {name: {"complete": True} for name in phases}, "frames": rows,
              "submission_before": 899, "timing_cooldown": cooldown, "keep_world_node": True,
              "start_usec": 100_000, "end_usec": rows[-1]["boundary_usec"], "size": [1280, 800],
              "fps_cap": 30, "deck_preset": True, "preset_before": True, "preset_after": True}
    # One main pass per draw. Submission serials have an independent origin.
    pairs = [dict(local_frame=row["local_frame"], submission=row["submission"], main_view=501 + i,
                  camera_frame=500 + i, view_frame=500 + i, active=True,
                  visible=60 if i == 0 else 100, admitted=60 if i == 0 else 100, refused=0)
             for i, row in enumerate(rows[4800:5160])]
    record["phases"]["outdoor"].update(copies=100, max_admitted=100, max_refused=0,
                                        spawn_local_frame=480, main_before_spawn=500, admission_samples=pairs)
    record["drop_tail"] = {key: rows[-1][key] for key in deck.flight.DROP_COUNTERS}
    record["drop_tail"]["drop_signal_samples"] += 2
    if stall_frame >= 0:
        boundary = rows[stall_frame]["boundary_usec"]
        record.update(stall_frame=stall_frame, stall_start_usec=boundary - 80_000, stall_end_usec=boundary)
    return record


class DeckProbe(unittest.TestCase):
    def test_control_reaches_capture_and_replay_but_never_a_normal_run(self):
        def fake_flight(options, work, raw, scan, *, deck_probe):
            self.assertTrue(deck_probe and options.deck)
            self.assertEqual(options.stall_frame, 0)
            (raw / "flight.json").write_text(json.dumps(model(stall_frame=0)))
            return {"complete": True}

        with tempfile.TemporaryDirectory() as folder, patch.object(room, "_fly", side_effect=fake_flight) as run:
            path = Path(folder) / "flight.json"
            for source, status in ((["--binary", sys.executable, "--out", folder], "CONTROL RECORDED"),
                                   (["--record", str(path)], "CONTROL ANALYZED")):
                with contextlib.redirect_stdout(io.StringIO()) as out:
                    self.assertEqual(deck.main([*source, "--stall-frame", "0"]), 0)
                report = json.loads(out.getvalue())
                self.assertEqual(report["status"], status)
                self.assertEqual(report["process_post_draw_ms"]["over_budget"], 3)
                self.assertEqual(report["gs_gpu_ms"]["over_budget"], 81)
                control = report["stall_control"]
                self.assertEqual((control["frame"], control["delay_ms"], control["process_post_draw_ms"]), (0, 80, 80))
                self.assertEqual(control["gs_gpu_ms"], 1000 / 30)
            run.assert_called_once()
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(deck.main(["--record", str(path)]), 1)
                self.assertEqual(deck.main(["--record", str(path), "--stall-frame", "4800"]), 1)

    def test_a_long_interval_alone_does_not_prove_the_requested_delay(self):
        record = model(stall_frame=4800)
        start, end = record["stall_start_usec"], record["stall_end_usec"]
        for change in ({"stall_start_usec": None}, {"stall_end_usec": False},
                       {"stall_end_usec": end - 1},
                       {"stall_start_usec": start - 1, "stall_end_usec": end - 1},
                       {"stall_start_usec": start + 1, "stall_end_usec": end + 1},
                       {"preset_before": False}):
            with self.subTest(change=change):
                result = deck.analyze(dict(record, **change), stall_frame=4800)
                self.assertEqual(result["status"], "INCOMPLETE")
        # A regular run cannot silently include the control.
        with self.assertRaises(ValueError):
            deck.analyze(dict(record, stall_frame=-1))
        record["frames"][4800]["frame_ms"] = 81
        with self.assertRaises(ValueError):
            deck.analyze(record, stall_frame=4800)

    def test_control_does_not_invent_the_last_gpu_sample(self):
        report = deck.analyze(model(stall_frame=5519), stall_frame=5519)
        self.assertEqual(report["status"], "CONTROL ANALYZED")
        self.assertEqual(report["gs_gpu_ms"]["missing"], 1)
        self.assertIsNone(report["stall_control"]["gs_gpu_ms"])
        self.assertEqual(report["stall_control"]["process_post_draw_ms"], 80)

    def test_control_outside_flight_cannot_launch_or_disable_itself(self):
        with tempfile.TemporaryDirectory() as output, patch.object(deck, "_capture") as capture, \
                contextlib.redirect_stderr(io.StringIO()):
            for frame in ("-1", "5520"):
                with self.assertRaises(SystemExit) as error:
                    deck.main(["--binary", sys.executable, "--out", output, "--stall-frame", frame])
                self.assertEqual(error.exception.code, 2)
            capture.assert_not_called()

    def test_outdoor_gap_despite_unchanged_peaks(self):
        record = model()
        outdoor = record["phases"]["outdoor"]
        missing = outdoor["admission_samples"].pop(180)
        for capture in (None, {"complete": True}):
            report = deck.analyze(record, capture=capture)
            self.assertEqual(report["status"], "INCOMPLETE")
            self.assertEqual((report["outdoor_pairs"], report["outdoor_expected_pairs"]), (359, 360))
        outdoor["admission_samples"].insert(180, missing)
        report = deck.analyze(record)
        self.assertEqual(report["status"], "ANALYZED")
        self.assertEqual(report["outdoor_pairs"], 360)

    def test_pairs_belong_to_active_views_from_spawn_through_the_last_draw(self):
        record = model()
        outdoor = record["phases"]["outdoor"]
        samples = outdoor["admission_samples"]
        for index, change in ((0, {"submission": samples[0]["submission"] - 1}),
                              (-1, {"local_frame": 838}), (83, {"active": False}),
                              (92, {"view_frame": samples[91]["view_frame"]}),
                              (82, {"view_frame": samples[81]["view_frame"], "camera_frame": samples[81]["camera_frame"]}),
                              (91, {"main_view": samples[90]["main_view"]}),
                              (22, {"admitted": None}), (73, {"refused": False}),
                              (76, {"refused": -1}), (95, {"refused": 1})):
            with self.subTest(index=index, change=change):
                original = samples[index]
                samples[index] = dict(original, **change)
                self.assertEqual(deck.analyze(record)["status"], "INCOMPLETE")
                samples[index] = original
        for key in ("spawn_local_frame", "main_before_spawn", "admission_samples"):
            original = outdoor.pop(key)
            self.assertEqual(deck.analyze(record)["status"], "INCOMPLETE")
            outdoor[key] = original
        samples.append(samples[-1])
        self.assertEqual(deck.analyze(record)["status"], "INCOMPLETE")
        samples.pop()
        outdoor["spawn_local_frame"] += 1
        self.assertEqual(deck.analyze(record)["status"], "INCOMPLETE")
        outdoor["spawn_local_frame"] -= 1
        for sample in samples:
            sample["submission"] += 1
        self.assertEqual(deck.analyze(record)["status"], "INCOMPLETE")

    def test_matching_camera_and_view_ids_must_belong_to_the_completed_main_view(self):
        record = model()
        outdoor = record["phases"]["outdoor"]
        samples = outdoor["admission_samples"]
        self.assertEqual(deck.analyze(record)["status"], "ANALYZED")
        for offset in (-1, 1, 1_000_000):
            with self.subTest(offset=offset):
                for sample in samples:
                    prior = sample["main_view"] - 1
                    sample.update(camera_frame=prior + offset, view_frame=prior + offset)
                self.assertEqual(deck.analyze(record)["status"], "INCOMPLETE")
        for before in (500, 0, 2**32 - len(samples)):
            with self.subTest(before=before):
                outdoor["main_before_spawn"] = before
                for prior, sample in enumerate(samples, before):
                    sample.update(main_view=prior + 1, camera_frame=prior, view_frame=prior)
                if before == 500:
                    samples[0].update(camera_frame=0, view_frame=0)
                self.assertEqual(deck.analyze(record)["status"], "INCOMPLETE")

    def test_strict_budget_and_clock_identity(self):
        report = deck.analyze(model())
        self.assertEqual(report["status"], "ANALYZED")
        self.assertEqual(report["scene_s"], 92)
        self.assertAlmostEqual(report["wall_s"], (5518 * 33.333 + 33.334 + 81) / 1000)
        process, gpu = report["process_post_draw_ms"], report["gs_gpu_ms"]
        self.assertEqual((process["samples"], process["over_budget"]), (5520, 2))
        self.assertEqual((gpu["samples"], gpu["over_budget"], gpu["missing"]), (5519, 81, 1))
        self.assertEqual(process["slowest"][0]["frame"], 4800)
        self.assertEqual(process["slowest"][0]["scene_s"], 80)
        self.assertEqual(gpu["slowest"][0]["frame"], 1300)
        self.assertEqual(gpu["worst_phase_by_p95"], "light_shadow")
        self.assertEqual(report["present"], "NOT MEASURED")
        self.assertEqual(report["steam_deck_hardware"], "UNVERIFIED")
        self.assertEqual(report["engine_and_picture_checks"], "NOT RECHECKED")

    def test_outdoor_peaks_are_independent_of_spawn_count_and_each_other(self):
        record = model()
        outdoor = record["phases"]["outdoor"]
        report = deck.analyze(record, capture={"complete": True})
        self.assertEqual(report["status"], "RECORDED")
        self.assertEqual((report["outdoor_copies"], report["outdoor_max_admitted"],
                          report["outdoor_max_refused"]), (100, 100, 0))
        # One frame can admit all 100 while a different frame refuses two.
        outdoor["max_refused"] = 2
        outdoor["admission_samples"][0]["visible"] = 62
        outdoor["admission_samples"][0]["refused"] = 2
        for capture in (None, {"complete": True}):
            report = deck.analyze(record, capture=capture)
            self.assertEqual(report["status"], "INCOMPLETE")
            self.assertEqual((report["outdoor_max_admitted"], report["outdoor_max_refused"]), (100, 2))
            self.assertIn("outdoor object refusal observed", report["errors"])

    def test_one_partial_frame_distinguishes_candidate_count_from_refusal(self):
        record = model()
        outdoor = record["phases"]["outdoor"]
        report = deck.analyze(record)
        self.assertEqual(report["status"], "ANALYZED")
        self.assertEqual(report["outdoor_partial_frames"], [
            {"frame": 4800, "visible": 60, "admitted": 60, "refused": 0}])
        self.assertEqual(report["outdoor_refusal_frames"], 0)
        self.assertEqual(report["outdoor_fewer_candidate_frames"], 1)
        outdoor["admission_samples"][0].update(visible=100, admitted=99, refused=1)
        # A stale zero peak cannot hide a real refusal in an otherwise valid row.
        self.assertEqual(deck.analyze(record)["status"], "INCOMPLETE")
        outdoor["max_refused"] = 1
        report = deck.analyze(record)
        self.assertEqual(report["status"], "INCOMPLETE")
        self.assertEqual(report["outdoor_pairs"], 360)
        self.assertEqual(report["outdoor_refusal_frames"], 1)
        self.assertEqual(report["outdoor_fewer_candidate_frames"], 0)
        self.assertEqual(report["outdoor_partial_frames"][0]["refused"], 1)
        outdoor["admission_samples"][0].update(visible=99, admitted=100, refused=0)
        outdoor["max_refused"] = 0
        self.assertEqual(deck.analyze(record)["status"], "INCOMPLETE")

    def test_a_lighter_scene_is_not_the_preset(self):
        record = model()
        for admitted in (1, 99):
            record["phases"]["outdoor"]["max_admitted"] = admitted
            for capture in (None, {"complete": True}):
                with self.subTest(admitted=admitted, capture=capture):
                    report = deck.analyze(record, capture=capture)
                    self.assertEqual(report["status"], "INCOMPLETE")
                    self.assertEqual(report["outdoor_max_admitted"], admitted)

    def test_late_or_unread_record_losses(self):
        for change in ({"overflow_drop_events": 1}, {"drop_signal_samples": 5519}):
            with self.subTest(**change):
                record = model()
                record["drop_tail"].update(change)
                self.assertEqual(deck.analyze(record, capture={"complete": True})["status"], "INCOMPLETE")
        record = model()
        del record["drop_tail"]
        self.assertEqual(deck.analyze(record)["status"], "INCOMPLETE")

    def test_missing_outdoor_signal_is_not_zero_refusals(self):
        record = model()
        outdoor = record["phases"]["outdoor"]
        for key in ("max_admitted", "max_refused"):
            original = outdoor.pop(key)
            for bad in (None, -1, False):
                if bad is not None:
                    outdoor[key] = bad
                report = deck.analyze(record)
                self.assertEqual(report["status"], "INCOMPLETE")
                self.assertIsNone(report["outdoor_" + key])
            outdoor[key] = original
        outdoor["max_admitted"] = 0
        self.assertEqual(deck.analyze(record)["status"], "INCOMPLETE")

    def test_old_synthetic_run_never_claims_effective_preset(self):
        record = model()
        del record["preset_before"], record["preset_after"]
        record.update(deck_preset=False, size=[1280, 720], fps_cap=60)
        del record["phases"]["outdoor"]["admission_samples"]
        for admitted, refused, status in ((120, 0, "ANALYZED"), (111, 4, "INCOMPLETE")):
            record["phases"]["outdoor"].update(copies=120, max_admitted=admitted, max_refused=refused)
            report = deck.analyze(record)
            self.assertEqual(report["status"], status)
            self.assertIsNone(report["outdoor_pairs"])
            self.assertEqual(report["preset_readback"], "UNVERIFIED")

    def test_requested_preset_is_not_a_readback(self):
        record = model()
        for change in ({"size": [1280, 720]}, {"preset_before": False}, {"preset_after": None},
                       {"deck_preset": False}, {"fps_cap": 0}):
            self.assertEqual(deck.analyze(dict(record, **change), capture={"complete": True})["status"], "INCOMPLETE")
        self.assertEqual(deck.analyze(record, capture={"complete": False})["status"], "INCOMPLETE")

    def test_unavailable_and_shifted_gpu_measurements(self):
        record = model()
        record["timing_cooldown"][0]["gpu_coherent_frame_serial"] += 1
        with self.assertRaises(ValueError):
            deck.analyze(record)
        for row in record["frames"] + record["timing_cooldown"]:
            row.update(gpu_valid=False, gpu_ms=None, gpu_frame=None, gpu_frame_valid=False, gpu_frame_ms=None)
        result = deck.analyze(record)
        self.assertEqual(result["status"], "INCOMPLETE")
        self.assertIsNone(result["gs_gpu_ms"]["over_budget"])
        self.assertIsNone(result["gs_gpu_ms"]["worst_phase_by_p95"])

    def test_partial_or_inspection_run_is_not_timing_evidence(self):
        record = model()
        for change in ({"section": "return"}, {"inspection": True}, {"content": "private"},
                       {"frames": record["frames"][:2760]}, {"stall_frame": 17}):
            with self.assertRaises(ValueError):
                deck.analyze(dict(record, **change))

    def test_only_the_probe_pins_vulkan_and_requests_readback(self):
        class StopBeforeGodot(Exception):
            pass

        def inspect(command, **_kwargs):
            plan = json.loads(Path(command[command.index("--plan") + 1]).read_bytes())
            self.assertEqual(plan.get("deck_probe", False), probe)
            self.assertEqual(plan["stall_frame"], stall)
            self.assertEqual(command[command.index("--resolution") + 1], "1280x800" if probe else "1280x720")
            self.assertEqual("--rendering-driver" in command, probe)
            if probe:
                self.assertEqual(command[command.index("--rendering-driver") + 1], "vulkan")
                config = Path(command[command.index("--path") + 1]) / "project.godot"
                self.assertIn("msaa_3d=0", config.read_text(encoding="utf-8"))
            raise StopBeforeGodot()

        with patch.object(room, "make_worlds", return_value=(["room", "yard", "shell"], "")), \
                patch.object(room, "flight_object"), patch.object(room.subprocess, "run", side_effect=inspect), \
                patch.dict(os.environ, GS_ROOM_SCAN=""), tempfile.TemporaryDirectory() as output:
            probe = True
            for stall in (4800, -1):
                with self.assertRaises(StopBeforeGodot):
                    deck._capture(sys.executable, False, stall)
            probe = False
            with self.assertRaises(StopBeforeGodot):
                room.main(["flight", "--binary", sys.executable, "--out", output])

    def test_capture_is_generated_and_reanalysis_is_offline(self):
        def fake_flight(options, work, raw, scan, *, deck_probe):
            self.assertTrue(deck_probe and options.deck and options.free)
            self.assertFalse(scan or options.section or options.inspect)
            record = model()
            record.update(fps_cap=0, adapter="sensitive", commit="sensitive", diagnostic="sensitive")
            record["drop_tail"]["diagnostic"] = "sensitive"
            record["phases"]["outdoor"]["admission_samples"][0]["diagnostic"] = "sensitive"
            (raw / "flight.json").write_text(json.dumps(record))
            (raw / "godot.log").write_text("sensitive")
            return {"complete": True}

        with tempfile.TemporaryDirectory() as folder, patch.dict(os.environ, GS_ROOM_SCAN="sensitive"), \
                patch.object(room, "_fly", side_effect=fake_flight) as run, contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(deck.main(["--binary", sys.executable, "--out", folder, "--free"]), 0)
            self.assertEqual({p.name for p in Path(folder).iterdir()}, {"flight.json", "summary.json"})
            path = Path(folder) / "flight.json"
            self.assertNotIn("sensitive", path.read_text())
            self.assertEqual(deck.main(["--record", str(path)]), 0)
            replay = json.loads(path.read_bytes())
            del replay["phases"]["outdoor"]["admission_samples"][180]["refused"]
            path.write_text(json.dumps(replay))
            self.assertEqual(deck.main(["--record", str(path)]), 1)
            self.assertEqual(deck.main(["--record", str(path.parent / "sensitive")]), 1)
            self.assertNotIn("sensitive", out.getvalue())
            self.assertNotIn(str(path), out.getvalue())
            run.assert_called_once()


if __name__ == "__main__":
    unittest.main()
