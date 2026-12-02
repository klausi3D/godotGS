#!/usr/bin/env python3
"""Contracts of scripts/tools/painterly_reference/capture_plates.py (CLN-PT05-0). No GPU, no engine.

The tool runs are replaced by a fake runner that writes what the real tool writes (file names and keys
read from gs_combined_1_harness.gd, gs_combined_1_plate_variant.gd, hlod_pop_capture.gd and
gs_game_1_harness.gd). These are constructed interface inputs, not captured producer output; the
GPU runs that produce the real files are local evidence in the PR, not this suite.

GS_CAPTURE_PLATES_UNDER_TEST (test-only) points the suite at another copy of the tool, so a mutated
copy can be shown to turn it red without editing the tool in place.
"""
from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
TOOL = Path(os.environ.get("GS_CAPTURE_PLATES_UNDER_TEST")
            or ROOT / "scripts" / "tools" / "painterly_reference" / "capture_plates.py")
SET_V1 = ROOT / "scripts" / "tools" / "painterly_reference" / "set_v1.json"
SPEC = importlib.util.spec_from_file_location("capture_plates_under_test", TOOL)
cp = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(cp)

PNG = b"\x89PNG\r\n\x1a\nfake"


def plan_with(*shots, scene="P3"):
    return {"schema": cp.PLAN_SCHEMA, "set_version": 1,
            "scenes": [{"id": scene, "purpose": "test", "shots": list(shots)}]}


def combined(shot_id="P3-repo", frames=(0, 199), **extra):
    return dict({"id": shot_id, "fassung": "repo", "tool": "combined_1", "route": "A", "frames": list(frames)}, **extra)


def pop(shot_id="P3-local", world="w/world.gsplatworld", **extra):
    return dict({"id": shot_id, "fassung": "local", "tool": "pop_capture", "scan": {"world": world},
                 "dolly": {"from": [0, 5, 5], "to": [0, 1, 1], "look_at": [0, 0, 0], "steps": 1}}, **extra)


class FakeTools:
    """Plays the tools' file contracts. `mode` selects a defect for one tool."""

    def __init__(self, mode=""):
        self.mode = mode
        self.calls = []

    def __call__(self, cmd, **kwargs):
        cmd = [str(c) for c in cmd]
        self.calls.append(cmd)
        if self.mode == "timeout" and "--script" in cmd:
            raise subprocess.TimeoutExpired(cmd, 5)
        if cmd[0] == "git" or cmd[0] == "nvidia-smi" or cmd[-1] == "--version":
            out = {"git": "abc\n", "nvidia-smi": "NVIDIA GeForce RTX 3080, 999.99\n"}.get(cmd[0], "4.5.rc.custom_build.44b35ed83\n")
            return subprocess.CompletedProcess(cmd, 0, stdout=out if cmd[1] != "status" else "", stderr="")
        if "--script" in cmd:
            return self._combined(cmd)
        if cmd[1].endswith("run_pop_capture.py"):
            return self._pop(cmd)
        if cmd[1].endswith("gs_game_1_lane.py"):
            return self._game(cmd)
        raise AssertionError(f"unexpected command {cmd}")

    def _combined(self, cmd):
        out = Path(cmd[cmd.index("--out-dir") + 1])
        route = cmd[cmd.index("--route") + 1]
        frames, shots = {}, {}
        for f in (0, 100, 199, 240, 300, 399, 450, 599):
            if self.mode == "missing_frame" and f == 199:
                continue
            path = out / f"frame_{f:03d}.png"
            path.write_bytes(PNG + bytes([f % 256]))
            shots[str(f)] = str(path)
            frames[str(f)] = {"path": str(path), "camera_transform": [1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 1.8, 2.0],
                              "fov_deg": 75.0, "near_m": 0.1, "far_m": 1500.0,
                              "sun_transform": [1] * 12, "sun_energy": 1.0}
        warm = {"ready": True, "frames": 40, "msec": 900, "timeout_msec": 240000}
        if self.mode == "late_warmup":
            warm["msec"] = 250000
        record = {"schema": "gs-combined-1/record/v1", "variant": route, "gpu_adapter": "NVIDIA GeForce RTX 3080",
                  "warmup": warm, "screenshots": shots, "taa_enabled": False, "pinned_settings": {},
                  "plate": {"route": route, "sun_direction": [0, -0.94, -0.34], "sun_is_gate_default": True,
                            "view_size": [1280, 720], "frames": frames}}
        if self.mode == "no_plate_block":
            record.pop("plate")
        (out / "record.json").write_text(json.dumps(record), encoding="utf-8")
        return subprocess.CompletedProcess(cmd, 1 if self.mode == "combined_exit" else 0)

    def _pop(self, cmd):
        plan = json.loads(Path(cmd[cmd.index("--plan") + 1]).read_text(encoding="utf-8"))
        out = Path(plan["out_dir"])
        (out / "frames").mkdir(parents=True)
        rows = []
        for i in range(0 if self.mode == "no_rows" else plan["dolly"]["steps"] + 1):
            name = f"frames/{i:04d}.png"
            (out / name).write_bytes(PNG)
            settled = not (self.mode == "unsettled" and i == 1)
            rows.append({"step": i, "frame": 10 + i, "cam_pos": [0, 5 - i, 5 - i], "look_at": [0, 0, 0],
                         "settle": {"settled": settled, "frames": 4, "wall_s": 0.1}, "shot": name,
                         "shot_error": "save failed" if self.mode == "shot_error" else ""})
        (out / "meta.json").write_text(json.dumps({"adapter": "NVIDIA GeForce RTX 3080", "camera": {},
                                                    "settings_readback": {}, "lights": plan.get("lights")}), encoding="utf-8")
        (out / "dolly.json").write_text(json.dumps({"first_settle": {}, "rows": rows}), encoding="utf-8")
        if "static" in plan:
            (out / "static").mkdir()
            srows = []
            for i in range(plan["static"]["frames"]):
                (out / f"static/{i:03d}.png").write_bytes(PNG)
                srows.append({"frame": 20 + i, "shot": f"static/{i:03d}.png", "shot_error": ""})
            (out / "static.json").write_text(json.dumps({"step": plan["static"]["step"],
                                                          "settle": {"settled": True}, "rows": srows}), encoding="utf-8")
        return subprocess.CompletedProcess(cmd, 0)

    def _game(self, cmd):
        lane = Path(cmd[cmd.index("--out") + 1])
        lane.mkdir(parents=True)
        if self.mode == "game_not_run":
            (lane / "raw.json").write_text(json.dumps({"reason": "NOT_RUN: GS-GAME-1 T0 cache absent/stale"}), encoding="utf-8")
            return subprocess.CompletedProcess(cmd, 3)
        png = Path(cmd[cmd.index("--png-dir") + 1])
        png.mkdir(parents=True)
        index = []
        if self.mode != "game_no_images":
            (png / "image_000.png").write_bytes(PNG)
            index.append({"file": "image_000.png", "saved": True, "frame": 7, "raw_sha256": "f" * 64,
                          "camera_transform": [1] * 12, "fov_deg": 75.0, "near_m": 0.05, "far_m": 4000.0,
                          "control": "none", "dynamics": True, "source_image_format": 10})
        (png / "png_index.json").write_text(json.dumps(index), encoding="utf-8")
        (lane / "raw.json").write_text(json.dumps({"subject": {"adapter": "NVIDIA GeForce RTX 3080"}}), encoding="utf-8")
        return subprocess.CompletedProcess(cmd, 0)


class Harness(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.base = Path(self.tmp.name)
        self.binary = self.base / "godot.windows.editor.x86_64.exe"
        self.binary.write_bytes(b"binary")
        self.scans = self.base / "scans"
        (self.scans / "w").mkdir(parents=True)
        (self.scans / "w" / "world.gsplatworld").write_bytes(b"world")
        (self.scans / "a.ply").write_bytes(b"ply")

    def tearDown(self):
        self.tmp.cleanup()

    def capture(self, plan, tools=None, extra=()):
        plan_path = self.base / "plan.json"
        plan_path.write_text(json.dumps(plan), encoding="utf-8")
        self.runs = getattr(self, "runs", 0) + 1
        out = self.base / f"out{self.runs}"
        self.last_out = out
        tools = tools or FakeTools()
        argv = ["--godot-binary", str(self.binary), "--build-flavor", "optimize=speed_trace dev_build=no",
                "--set-plan", str(plan_path), "--out", str(out), *extra]
        # The OS temp directory is on C: on Windows; the C: refusal has its own test below.
        with mock.patch.object(cp, "_on_drive_c", return_value=False), contextlib.redirect_stdout(io.StringIO()):
            code = cp.main(argv, runner=tools)
        manifest_path = out / "manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8")) if manifest_path.is_file() else None
        return code, manifest, tools

    def shots(self, manifest):
        return {s["id"]: s for scene in manifest["scenes"] for s in scene["shots"]}


class SetPlanTests(Harness):
    def test_set_v1_covers_all_eight_scenes_and_marks_l4_and_l5(self):
        plan = cp.load_plan(SET_V1)
        ids = [scene["id"] for scene in plan["scenes"]]
        self.assertEqual(ids, [f"P{i}" for i in range(1, 9)])
        shots = {s["id"]: s for scene in plan["scenes"] for s in scene["shots"]}
        self.assertEqual(shots["P8-repo"]["tool"], "blocked")
        self.assertTrue(shots["P8-repo"]["reason"].startswith("L4"))
        for shot in shots.values():
            if shot["fassung"] == "local":
                # No local scene has a baked world on origin/master (L5); none may pretend to run.
                self.assertEqual(shot["tool"], "blocked", shot["id"])
                self.assertTrue(shot["reason"].startswith("L5"), shot["id"])
        runnable = [s for s in shots.values() if s["tool"] != "blocked"]
        self.assertTrue(any(s["tool"] == "combined_1" and "sun" in s for s in runnable), "P4 needs the L1 sun variant")
        self.assertTrue(any(s["tool"] == "game_1" for s in runnable), "P5/P7 need the L3 PNG option")

    def test_set_v1_carries_no_real_scan_path(self):
        text = SET_V1.read_text(encoding="utf-8")
        for needle in ("Z:/", "Z:\\\\", "/srv/", "GS-Aufnahmen", "realdata"):
            self.assertNotIn(needle, text)

    def test_malformed_plans_are_refused(self):
        bad = [
            dict(plan_with(combined()), schema="other"),
            plan_with(combined(note="x", colour="red")),
            plan_with(combined(frames=[1])),
            plan_with(combined(frames=[])),
            plan_with(combined(frames=[0, 0])),
            plan_with(combined(route="C")),
            plan_with(combined(sun=[0, 1, 0])),
            plan_with(combined(sun=[0, -1])),
            plan_with({"id": "P3-x", "fassung": "repo", "tool": "blocked", "reason": "  "}),
            plan_with({"id": "P3-x", "fassung": "repo", "tool": "magic"}),
            plan_with(combined(), combined()),
            plan_with(combined(shot_id="P4-repo")),
            plan_with(pop(world="../escape.gsplatworld")),
            plan_with(pop(world="C:/abs.gsplatworld")),
            plan_with(dict(pop(), scan={"ply": ["a.ply"]})),
            plan_with(dict(pop(), dolly={"from": [0, 0, 0], "to": [0, 0, 1], "look_at": [0, 0, 0], "steps": 0})),
            {"schema": cp.PLAN_SCHEMA, "set_version": 1, "scenes": [{"id": "P9", "purpose": "", "shots": [combined()]}]},
        ]
        for plan in bad:
            with self.subTest(plan=json.dumps(plan)[:120]):
                with self.assertRaises(cp.PlanError):
                    cp.validate_plan(plan)


class RefusalTests(Harness):
    def test_out_on_drive_c_inside_repo_or_not_empty_is_refused_before_any_run(self):
        with self.assertRaises(cp.PlanError):
            cp.check_out_dir(Path("C:/painterly-reference/v1/plates"))
        with self.assertRaises(cp.PlanError):
            cp.check_out_dir(ROOT / "tests" / "output" / "plates")
        full = self.base / "full"
        full.mkdir()
        (full / "old.png").write_bytes(PNG)
        with self.assertRaises(cp.PlanError):
            cp.check_out_dir(full)
        with mock.patch.object(cp, "_on_drive_c", return_value=False):
            self.assertEqual(cp.check_out_dir(self.base / "fresh"), self.base / "fresh")

    def test_dev_binary_or_missing_flavor_is_refused(self):
        dev = self.base / "godot.windows.editor.dev.x86_64.exe"
        dev.write_bytes(b"x")
        for binary, flavor in ((dev, "dev_build=no"), (self.binary, "dev_build=yes"), (self.binary, " ")):
            with self.subTest(binary=binary.name, flavor=flavor):
                with self.assertRaises(cp.PlanError):
                    cp.check_binary(binary, flavor)

    def test_refusal_exits_2_and_runs_nothing(self):
        tools = FakeTools()
        code, manifest, _ = self.capture(plan_with(combined(frames=[5])), tools)
        self.assertEqual(code, cp.EXIT_REFUSED)
        self.assertIsNone(manifest)
        self.assertEqual(tools.calls, [])


class ManifestTests(Harness):
    def test_combined_1_shot_records_binary_plan_images_cameras_and_settle(self):
        code, manifest, tools = self.capture(plan_with(combined(sun=[0.0, -0.22, 0.975])))
        self.assertEqual(code, cp.EXIT_OK)
        self.assertEqual(manifest["schema"], cp.MANIFEST_SCHEMA)
        self.assertEqual(manifest["summary"], {"ok": 1, "blocked": 0, "failed": 0})
        self.assertEqual(manifest["binary"]["commit"], "44b35ed83")
        self.assertEqual(len(manifest["binary"]["sha256"]), 64)
        self.assertEqual(len(manifest["set_plan"]["sha256"]), 64)
        self.assertEqual(manifest["environment"]["gpu"]["devices"][0]["driver_version"], "999.99")
        self.assertIn("contended", manifest["environment"]["gpu"]["contention"])
        shot = self.shots(manifest)["P3-repo"]
        self.assertEqual(shot["status"], "ok")
        self.assertEqual([f["frame"] for f in shot["frames"]], [0, 199])
        for frame in shot["frames"]:
            self.assertEqual(len(frame["sha256"]), 64)
            self.assertEqual(len(frame["camera"]["transform"]), 12)
            self.assertIs(frame["settled"], True)
        run = next(c for c in tools.calls if "--script" in c)
        self.assertEqual(run[run.index("--sun") + 1], "0.0,-0.22,0.975")
        self.assertTrue(run[run.index("--script") + 1].endswith("gs_combined_1_plate_variant.gd"))

    def test_late_warmup_is_recorded_as_unsettled_not_settled(self):
        _, manifest, _ = self.capture(plan_with(combined()), FakeTools("late_warmup"))
        self.assertTrue(all(f["settled"] is False for f in self.shots(manifest)["P3-repo"]["frames"]))

    def test_combined_1_defects_fail_the_shot(self):
        for mode in ("missing_frame", "combined_exit", "no_plate_block", "timeout"):
            with self.subTest(mode=mode):
                code, manifest, _ = self.capture(plan_with(combined()), FakeTools(mode))
                self.assertEqual(code, cp.EXIT_FAILED)
                shot = self.shots(manifest)["P3-repo"]
                self.assertEqual(shot["status"], "failed")
                self.assertTrue(shot["reason"])
                self.assertEqual(manifest["scenes"][0]["status"], "failed")

    def test_blocked_shots_are_visible_with_reason_and_never_ok(self):
        blocked = {"id": "P8-repo", "fassung": "repo", "tool": "blocked", "reason": "L4: no path",
                   "scan": {"ply": ["a.ply", "missing.ply"]}}
        code, manifest, tools = self.capture(plan_with(blocked, scene="P8"), extra=("--scan-dir", str(self.scans)))
        self.assertEqual(code, cp.EXIT_OK)
        shot = self.shots(manifest)["P8-repo"]
        self.assertEqual((shot["status"], shot["reason"]), ("blocked", "L4: no path"))
        self.assertEqual(shot["frames"], [])
        self.assertEqual([(i["scan"], i["present"], i["used"]) for i in shot["inputs"]],
                         [("a.ply", True, False), ("missing.ply", False, False)])
        self.assertEqual(manifest["scenes"][0]["status"], "blocked")
        self.assertEqual(manifest["summary"], {"ok": 0, "blocked": 1, "failed": 0})
        self.assertFalse(any("--script" in c for c in tools.calls))

    def test_local_shot_without_scan_dir_or_input_is_blocked(self):
        _, manifest, _ = self.capture(plan_with(pop()))
        self.assertEqual(self.shots(manifest)["P3-local"]["status"], "blocked")
        _, manifest, _ = self.capture(plan_with(pop(world="w/none.gsplatworld")), extra=("--scan-dir", str(self.scans)))
        self.assertEqual(self.shots(manifest)["P3-local"]["status"], "blocked")

    def test_pop_capture_shot_hashes_inputs_and_keeps_unsettled_steps_visible(self):
        lights = [{"type": "directional", "direction": [0, -0.57, -0.82], "energy": 1.0}]
        shot = pop(lights=lights, static={"step": 1, "frames": 2}, resolution=[64, 36])
        shot["scan"]["ply"] = ["a.ply"]
        code, manifest, tools = self.capture(plan_with(shot), FakeTools("unsettled"), ("--scan-dir", str(self.scans)))
        self.assertEqual(code, cp.EXIT_OK)
        result = self.shots(manifest)["P3-local"]
        self.assertEqual(result["status"], "ok")
        self.assertEqual([i["scan"] for i in result["inputs"]], ["w/world.gsplatworld", "a.ply"])
        self.assertTrue(all(len(i["sha256"]) == 64 for i in result["inputs"]))
        self.assertEqual([(f["kind"], f["settled"]) for f in result["frames"]],
                         [("dolly", True), ("dolly", False), ("static", True), ("static", True)])
        self.assertEqual(result["render_settings"]["lights"], lights)
        plan = json.loads((self.last_out / "P3-local" / "plan.json").read_text(encoding="utf-8"))
        self.assertEqual(plan["lights"], lights)
        transform = result["frames"][0]["camera"]["transform"]
        # looking_at: the camera's -z axis points from (0, 5, 5) at the origin.
        self.assertAlmostEqual(transform[6], 0.0)
        self.assertAlmostEqual(transform[7], 5 / 50 ** 0.5)
        self.assertAlmostEqual(transform[8], 5 / 50 ** 0.5)
        self.assertEqual(transform[9:], [0.0, 5.0, 5.0])

    def test_pop_capture_image_error_or_no_image_fails_the_shot(self):
        for mode in ("shot_error", "no_rows"):
            with self.subTest(mode=mode):
                code, manifest, _ = self.capture(plan_with(pop()), FakeTools(mode), ("--scan-dir", str(self.scans)))
                self.assertEqual(code, cp.EXIT_FAILED)
                shot = self.shots(manifest)["P3-local"]
                self.assertEqual(shot["status"], "failed")
                self.assertTrue(shot["reason"])

    def test_game_1_needs_a_cache_root_runs_once_and_never_passes_without_images(self):
        p5 = {"id": "P5-repo", "fassung": "repo", "tool": "game_1"}
        p5b = {"id": "P5-repo-again", "fassung": "repo", "tool": "game_1"}
        _, manifest, _ = self.capture(plan_with(p5, scene="P5"))
        self.assertEqual(self.shots(manifest)["P5-repo"]["status"], "blocked")
        cache = ("--game-cache-root", str(self.base / "cache"))
        code, manifest, tools = self.capture(plan_with(p5, p5b, scene="P5"), extra=cache)
        self.assertEqual(code, cp.EXIT_OK)
        shots = self.shots(manifest)
        self.assertEqual([shots[i]["status"] for i in ("P5-repo", "P5-repo-again")], ["ok", "ok"])
        self.assertEqual(shots["P5-repo-again"]["reused_run_of"], "P5-repo")
        self.assertIsNone(shots["P5-repo"]["frames"][0]["settled"])
        self.assertEqual(sum(1 for c in tools.calls if c[1].endswith("gs_game_1_lane.py")), 1)
        lane = next(c for c in tools.calls if c[1].endswith("gs_game_1_lane.py"))
        self.assertIn("--png-dir", lane)
        for mode, status in (("game_not_run", "blocked"), ("game_no_images", "failed")):
            with self.subTest(mode=mode):
                _, manifest, _ = self.capture(plan_with(p5, scene="P5"), FakeTools(mode), cache)
                self.assertEqual(self.shots(manifest)["P5-repo"]["status"], status)

    def test_scene_status_prefers_failed_then_blocked(self):
        ok, bl, fa = ({"status": s} for s in ("ok", "blocked", "failed"))
        self.assertEqual(cp.scene_status([ok, ok]), "ok")
        self.assertEqual(cp.scene_status([ok, bl]), "blocked")
        self.assertEqual(cp.scene_status([bl, fa, ok]), "failed")


class HarnessWiringTests(unittest.TestCase):
    """The tool's GDScript ends: the hooks it relies on exist, and the gate's defaults stay put."""

    def read(self, rel):
        return (ROOT / rel).read_text(encoding="utf-8")

    def test_combined_1_hooks_default_to_the_gate_values(self):
        harness = self.read("tests/runtime/gs_combined_1_harness.gd")
        self.assertIn("func _sun_direction() -> Vector3:\n\treturn Content.SUN_DIRECTION\n", harness)
        self.assertIn('func _output_dir() -> String:\n\treturn ProjectSettings.globalize_path("user://gs_combined_1/%s" % _variant_id)\n', harness)
        self.assertIn("func _scenario_name() -> String:\n\treturn SCENARIOS[_variant_id]\n", harness)
        self.assertIn("func _record_extras() -> Dictionary:\n\treturn {}\n", harness)
        self.assertIn("_sun.look_at_from_position(Vector3.ZERO, _sun_direction(), Vector3.UP)", harness)
        for variant in ("a", "b"):
            text = self.read(f"tests/runtime/test_gs_combined_1_variant_{variant}.gd")
            self.assertNotIn("_sun_direction", text)
            self.assertNotIn("_output_dir", text)
        plate = self.read("tests/runtime/gs_combined_1_plate_variant.gd")
        for hook in ("func _sun_direction()", "func _output_dir()", "func _on_screenshot(", "func _record_extras()"):
            self.assertIn(hook, plate)
        self.assertNotIn("gs_combined_1_plate_variant", self.read("tests/runtime/run_runtime_validation.py"))

    def test_pop_capture_lights_and_game_1_png_are_opt_in(self):
        capture = self.read("tests/runtime/hlod_pop/hlod_pop_capture.gd")
        self.assertIn('if _plan.has("lights"):\n\t\tvar refused := _add_lights(', capture)
        game = self.read("tests/runtime/gs_game_1_harness.gd")
        self.assertIn('if not _plan.has("png_dir") or image == null:\n\t\treturn', game)
        lane = self.read("tests/runtime/gs_game_1_lane.py")
        self.assertIn('plates = {"png_dir": str(png_dir.resolve())} if png_dir else {}', lane)
        self.assertIn("plan | plates, out, \"subject\")", lane)


if __name__ == "__main__":
    unittest.main()
