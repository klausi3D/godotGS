#!/usr/bin/env python3
"""Contracts of scripts/tools/painterly_reference/capture_plates.py (CLN-PT05-0). No GPU, no engine.

The tool runs are replaced by a fake spawner that writes producer output. Where the producer was run
locally, that output is a capture, not a hand-written imitation (tests/AGENTS.md, producer-format fixtures):

- fixtures/painterly_capture_plates/combined_1_plate_record.json: record.json written by
  tests/runtime/gs_combined_1_plate_variant.gd (route A, gate sun) on an optimized build at 44b35ed8367,
  RTX 3090. Its 600 per-frame records are cut to the first; every other key is verbatim.
- fixtures/painterly_capture_plates/pop_{meta,dolly,static}.json: hlod_pop_capture.gd output, verbatim, on
  the synthetic GS-COMBINED-1 route-B world (repo content from SEED 1306; no real scan), with a `lights`
  plan, 64x36, dolly steps 1, static 2 frames.

- fixtures/painterly_capture_plates/realscan_{summary,sidecar}.json: summary.json and <name>.manifest.json
  written by tests/runtime/realscan/realscan_world.py (this branch, with job_sha256) for a job over the
  repo's synthetic_flower_field.ply (no real scan), optimized build at 0169ca9b1e1. The only edits: the
  run's paths are replaced by the tokens <out_dir>, <job> and <binary> (with '/' separators), and the JSON
  is re-indented; the tests put their temp paths back.

The defect cases (missing frame, late warm-up, image error, no rows, ...) are constructed edits of those
captures. Images are placeholder bytes: the tool only hashes them. So is the baked world: the tests set
the sidecar's output_file_sha256 to the placeholder's digest, a field the sidecar's tree key does not cover.

GS-GAME-1's png_index.json is CONSTRUCTED and unverified against its producer: the GS-GAME-1 lane needs
flock (world_cache.cache_lock) and cannot run on the Windows machine this was written on. Its keys follow
_save_plate_png in tests/runtime/gs_game_1_harness.gd.

GS_CAPTURE_PLATES_UNDER_TEST (test-only) points the suite at another copy of the tool, so a mutated
copy can be shown to turn it red without editing the tool in place.
"""
from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
TOOL = Path(os.environ.get("GS_CAPTURE_PLATES_UNDER_TEST")
            or ROOT / "scripts" / "tools" / "painterly_reference" / "capture_plates.py")
SET_V1 = ROOT / "scripts" / "tools" / "painterly_reference" / "set_v1.json"
FIXTURES = Path(__file__).resolve().parent / "fixtures" / "painterly_capture_plates"
SPEC = importlib.util.spec_from_file_location("capture_plates_under_test", TOOL)
cp = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(cp)

PNG = b"\x89PNG\r\n\x1a\nplaceholder"


def fixture(name):
    return json.loads((FIXTURES / name).read_text(encoding="utf-8"))


def plan_with(*shots, scene="P3"):
    return {"schema": cp.PLAN_SCHEMA, "set_version": 1,
            "scenes": [{"id": scene, "purpose": "test", "shots": list(shots)}]}


def combined(shot_id="P3-repo", frames=(0, 199), **extra):
    return dict({"id": shot_id, "fassung": "repo", "tool": "combined_1", "route": "A", "frames": list(frames)}, **extra)


def pop(shot_id="P3-local", world="w/world.gsplatworld", **extra):
    # The dolly matches the captured run (pop_dolly.json); the fake replays the capture.
    return dict({"id": shot_id, "fassung": "local", "tool": "pop_capture", "scan": {"world": world},
                 "dolly": {"from": [0.0, 1.8, 2.0], "to": [0.0, 1.8, 1.0], "look_at": [0.0, 1.4, -10.0],
                           "steps": 1}}, **extra)


def realscan_shot(shot_id="P3-local-real", name="flower", **extra):
    shot = {k: v for k, v in pop(shot_id).items() if k != "scan"}
    return dict(shot, realscan=name, **extra)


class FakeTools:
    """Replays captured producer output. `mode` selects one constructed defect."""

    def __init__(self, mode=""):
        self.mode = mode
        self.calls = []

    def __call__(self, cmd, **kwargs):
        """The quick-command runner (git, nvidia-smi, --version)."""
        cmd = [str(c) for c in cmd]
        self.calls.append(cmd)
        out = {"git": "abc\n", "nvidia-smi": "NVIDIA GeForce RTX 3080, 999.99\n"}.get(cmd[0], "4.5.rc.custom_build.44b35ed83\n")
        return subprocess.CompletedProcess(cmd, 0, stdout=out if cmd[1:2] != ["status"] else "", stderr="")

    def spawn(self, cmd, log, timeout, env):
        """The long-tool spawner (cp.run_tree in production)."""
        cmd = [str(c) for c in cmd]
        self.calls.append(cmd)
        log.parent.mkdir(parents=True, exist_ok=True)
        log.write_text("fake\n", encoding="utf-8")
        if self.mode in ("timeout", "timeout_survivor"):
            raise cp.ToolTimeout(timeout, self.mode == "timeout", "fake")
        if "--script" in cmd:
            return self._combined(cmd)
        if cmd[1].endswith("run_pop_capture.py"):
            return self._pop(cmd)
        if cmd[1].endswith("gs_game_1_lane.py"):
            return self._game(cmd)
        raise AssertionError(f"unexpected command {cmd}")

    def _combined(self, cmd):
        out = Path(cmd[cmd.index("--out-dir") + 1])
        record = fixture("combined_1_plate_record.json")
        for f in record["plate"]["frames"]:
            (out / f"frame_{int(f):03d}.png").write_bytes(PNG + f.encode())
        if self.mode == "missing_frame":
            del record["plate"]["frames"]["199"]
            (out / "frame_199.png").unlink()
        if self.mode == "late_warmup":
            record["warmup"]["msec"] = record["warmup"]["timeout_msec"] + 1
        if self.mode == "no_plate_block":
            record.pop("plate")
        (out / "record.json").write_text(json.dumps(record), encoding="utf-8")
        return 1 if self.mode == "combined_exit" else 0

    def _pop(self, cmd):
        plan = json.loads(Path(cmd[cmd.index("--plan") + 1]).read_text(encoding="utf-8"))
        out = Path(plan["out_dir"])
        meta, dolly, static = (fixture(f"pop_{n}.json") for n in ("meta", "dolly", "static"))
        (out / "frames").mkdir(parents=True)
        (out / "static").mkdir()
        if self.mode == "no_rows":
            dolly["rows"] = []
        if self.mode == "unsettled":
            dolly["rows"][1]["settle"]["settled"] = False
        if self.mode == "shot_error":
            for row in dolly["rows"]:
                row["shot_error"] = "save failed"
        for row in dolly["rows"] + static["rows"]:
            (out / row["shot"]).write_bytes(PNG)
        for name, value in (("meta", meta), ("dolly", dolly), ("static", static)):
            if name != "static" or "static" in plan:
                (out / f"{name}.json").write_text(json.dumps(value), encoding="utf-8")
        return 0

    def _game(self, cmd):
        lane = Path(cmd[cmd.index("--out") + 1])
        lane.mkdir(parents=True)
        if self.mode == "game_not_run":
            (lane / "raw.json").write_text(json.dumps({"reason": "NOT_RUN: GS-GAME-1 T0 cache absent/stale"}), encoding="utf-8")
            return 3
        png = Path(cmd[cmd.index("--png-dir") + 1])
        png.mkdir(parents=True)
        index = []
        if self.mode != "game_no_images":
            # CONSTRUCTED, unverified against the producer (see the module docstring).
            (png / "image_000.png").write_bytes(PNG)
            index.append({"file": "image_000.png", "saved": True, "frame": 7, "raw_sha256": "f" * 64,
                          "camera_transform": [1] * 12, "fov_deg": 75.0, "near_m": 0.05, "far_m": 4000.0,
                          "control": "none", "dynamics": True, "source_image_format": 10})
        (png / "png_index.json").write_text(json.dumps(index), encoding="utf-8")
        (lane / "raw.json").write_text(json.dumps({"subject": {"adapter": "NVIDIA GeForce RTX 3080"}}), encoding="utf-8")
        return 0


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
            code = cp.main(argv, runner=tools, spawn=tools.spawn)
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
                # L5 is closed: a local shot runs on a realscan_world.py world named by its job, or stays
                # blocked for a reason other than the missing bake path.
                if shot["tool"] == "pop_capture":
                    self.assertNotIn("scan", shot, shot["id"])
                    self.assertRegex(shot["realscan"], r"^[A-Za-z0-9_.-]{1,64}$", shot["id"])
                else:
                    self.assertEqual(shot["tool"], "blocked", shot["id"])
                    self.assertFalse(shot["reason"].startswith("L5"), shot["id"])
        self.assertGreaterEqual(sum(1 for s in shots.values() if "realscan" in s), 6)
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
            plan_with(dict(pop(), realscan="flower")),
            plan_with({k: v for k, v in pop().items() if k != "scan"}),
            plan_with(realscan_shot(name="../flower")),
            plan_with(realscan_shot(name="Z:/painterly-reference/flower")),
            plan_with(realscan_shot(name="")),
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
        meta = fixture("pop_meta.json")
        lights = meta["lights"]  # the lights the captured run was given and echoed back
        shot = pop(lights=lights, static={"step": 1, "frames": 2}, resolution=[64, 36])
        shot["scan"]["ply"] = ["a.ply"]
        code, manifest, tools = self.capture(plan_with(shot), FakeTools("unsettled"), ("--scan-dir", str(self.scans)))
        self.assertEqual(code, cp.EXIT_OK)
        result = self.shots(manifest)["P3-local"]
        self.assertEqual(result["status"], "ok")
        self.assertEqual([i["scan"] for i in result["inputs"]], ["w/world.gsplatworld", "a.ply"])
        self.assertTrue(all(len(i["sha256"]) == 64 for i in result["inputs"]))
        # Step 1 is the constructed unsettled edit; everything else is as captured (all settled).
        self.assertEqual([(f["kind"], f["settled"]) for f in result["frames"]],
                         [("dolly", True), ("dolly", False), ("static", True), ("static", True)])
        self.assertEqual(result["render_settings"]["lights"], lights)
        self.assertEqual(result["render_settings"]["resolution"], meta["resolution"])
        plan = json.loads((self.last_out / "P3-local" / "plan.json").read_text(encoding="utf-8"))
        self.assertEqual(plan["lights"], lights)
        row = fixture("pop_dolly.json")["rows"][0]
        transform = result["frames"][0]["camera"]["transform"]
        # looking_at: basis z is the unit vector from look_at to the captured camera position.
        z = [p - t for p, t in zip(row["cam_pos"], row["look_at"])]
        n = sum(c * c for c in z) ** 0.5
        for got, want in zip(transform[6:9], (c / n for c in z)):
            self.assertAlmostEqual(got, want)
        self.assertEqual(transform[9:], [float(c) for c in row["cam_pos"]])
        self.assertEqual(result["frames"][0]["camera"]["fov_deg"], meta["camera"]["fov_deg"])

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


class RealscanWorldTests(Harness):
    """L5 -> plates: a realscan shot runs only on the world its job's realscan_world.py run baked (#1605 PR)."""

    def bake(self, legacy=False):
        """Lay out a finished realscan_world.py run from the captured summary and sidecar (see the docstring)."""
        out_dir = self.base / "bake_flower"
        out_dir.mkdir(exist_ok=True)
        job = {"schema": cp.REALSCAN_JOB_SCHEMA, "out_dir": str(out_dir), "name": "flower",
               "sources": [{"ply": str(self.scans / "a.ply"), "half_extent": 6}]}
        self.job_path = self.base / "flower.job.json"
        self.job_path.write_text(json.dumps(job), encoding="utf-8")
        self.world = out_dir / "flower.gsplatworld"
        self.world.write_bytes(b"baked world placeholder")

        def fill(name):
            text = (FIXTURES / name).read_text(encoding="utf-8")
            return json.loads(text.replace("<out_dir>", out_dir.as_posix()).replace("<job>", self.job_path.as_posix()))

        self.summary, self.sidecar = fill("realscan_summary.json"), fill("realscan_sidecar.json")
        self.sidecar["output_file_sha256"] = hashlib.sha256(self.world.read_bytes()).hexdigest()
        self.summary["job_sha256"] = hashlib.sha256(self.job_path.read_bytes()).hexdigest()
        if legacy:
            del self.summary["job_sha256"]
            (out_dir / "compose_job.json").write_text(json.dumps(
                {"out": (out_dir / "flower.plain.gsplatworld").as_posix(), "sources": job["sources"]}), encoding="utf-8")
        self.out_dir = out_dir
        self.write()

    def write(self):
        (self.out_dir / "summary.json").write_text(json.dumps(self.summary), encoding="utf-8")
        (self.out_dir / "flower.manifest.json").write_text(json.dumps(self.sidecar), encoding="utf-8")

    def run_real(self, tools=None, jobs=None):
        jobs = [self.job_path] if jobs is None else jobs
        extra = [a for job in jobs for a in ("--realscan-job", str(job))]
        return self.capture(plan_with(realscan_shot()), tools or FakeTools(), extra)

    def assert_failed(self, reason_part):
        code, manifest, tools = self.run_real()
        shot = self.shots(manifest)["P3-local-real"]
        self.assertEqual((code, shot["status"]), (cp.EXIT_FAILED, "failed"), shot["reason"])
        self.assertIn(reason_part, shot["reason"])
        # The reason names the command that bakes the world, and nothing was captured.
        self.assertIn("realscan_world.py --godot-binary", shot["reason"])
        self.assertIn(str(self.job_path), shot["reason"])
        self.assertFalse(any(c[1].endswith("run_pop_capture.py") for c in tools.calls if len(c) > 1))
        self.assertEqual(shot["frames"], [])
        return shot

    def test_captured_fixtures_are_consistent(self):
        """Discrimination: the untouched capture passes the tree-key recomputation the tool relies on."""
        self.bake()
        verifier = cp._manifest_verifier()
        self.assertEqual(verifier.compute_tree_sha(self.sidecar), self.sidecar["tree_sha"])
        self.assertEqual(self.summary["bake"]["tree_sha"], self.sidecar["tree_sha"])
        self.assertEqual(self.summary["status"], "complete")

    def test_a_verified_world_runs_and_the_manifest_names_job_and_world_digests(self):
        self.bake()
        code, manifest, tools = self.run_real()
        self.assertEqual(code, cp.EXIT_OK)
        shot = self.shots(manifest)["P3-local-real"]
        self.assertEqual(shot["status"], "ok", shot["reason"])
        real = shot["realscan"]
        self.assertEqual(real["job_sha256"], hashlib.sha256(self.job_path.read_bytes()).hexdigest())
        self.assertEqual(real["job_binding"], "job_sha256 recorded by the bake")
        self.assertEqual(real["world_sha256"], hashlib.sha256(self.world.read_bytes()).hexdigest())
        self.assertEqual(real["tree_sha"], self.sidecar["tree_sha"])
        self.assertEqual(Path(real["world"]), self.world)
        self.assertEqual([i.get("realscan") for i in shot["inputs"]], ["flower", None])
        self.assertEqual(Path(shot["inputs"][1]["scan"]), self.scans / "a.ply")
        self.assertEqual(shot["inputs"][1]["sha256"], hashlib.sha256(b"ply").hexdigest())
        plan = json.loads((self.last_out / "P3-local-real" / "plan.json").read_text(encoding="utf-8"))
        self.assertEqual(Path(plan["world"]), self.world)
        self.assertEqual(manifest["environment"]["realscan_jobs"], {"flower": str(self.job_path)})

    def test_a_summary_without_job_sha256_binds_by_job_path_and_composed_sources(self):
        self.bake(legacy=True)
        code, manifest, _ = self.run_real()
        shot = self.shots(manifest)["P3-local-real"]
        self.assertEqual((code, shot["status"]), (cp.EXIT_OK, "ok"), shot["reason"])
        self.assertIn("composed sources", shot["realscan"]["job_binding"])
        compose = json.loads((self.out_dir / "compose_job.json").read_text(encoding="utf-8"))
        compose["sources"][0]["half_extent"] = 7
        (self.out_dir / "compose_job.json").write_text(json.dumps(compose), encoding="utf-8")
        self.assert_failed("sources changed after the bake")

    def test_no_job_for_the_name_is_blocked_not_run_never_ok(self):
        code, manifest, tools = self.run_real(jobs=[])
        shot = self.shots(manifest)["P3-local-real"]
        self.assertEqual((code, shot["status"]), (cp.EXIT_OK, "blocked"))
        self.assertTrue(shot["reason"].startswith("not run:"), shot["reason"])
        self.assertEqual(manifest["summary"], {"ok": 0, "blocked": 1, "failed": 0})
        self.assertFalse(any(c[1].endswith("run_pop_capture.py") for c in tools.calls if len(c) > 1))

    def test_an_unbaked_world_fails_with_the_bake_command(self):
        self.bake()
        (self.out_dir / "summary.json").unlink()
        self.assert_failed("summary.json")
        self.write()
        self.world.unlink()
        self.assert_failed("is absent")

    def test_an_incomplete_run_fails(self):
        self.bake()
        self.summary.update(status="failed", failed_step="bake")
        self.write()
        self.assert_failed("did not complete")

    def test_a_world_whose_digest_does_not_match_fails(self):
        self.bake()
        self.world.write_bytes(b"another world")
        self.assert_failed("world digest mismatch")

    def test_a_tree_sha_that_does_not_match_the_bake_fails(self):
        self.bake()
        self.summary["bake"]["tree_sha"] = "0" * 64
        self.write()
        self.assert_failed("tree_sha mismatch")
        self.bake()
        self.sidecar["build_params"]["leaf_max"] += 1  # the sidecar no longer recomputes to its own key
        self.write()
        self.assert_failed("tree_sha mismatch")

    def test_a_job_edited_after_the_bake_fails(self):
        self.bake()
        job = json.loads(self.job_path.read_text(encoding="utf-8"))
        job["sources"][0]["half_extent"] = 7
        self.job_path.write_text(json.dumps(job), encoding="utf-8")
        self.assert_failed("job file changed after the bake")

    def test_a_summary_for_another_world_fails(self):
        self.bake()
        self.summary["baked_world"] = (self.out_dir / "other.gsplatworld").as_posix()
        self.write()
        self.assert_failed("names the world")

    def test_bad_or_duplicate_job_files_are_refused_before_any_run(self):
        self.bake()
        twin = self.base / "twin.json"
        twin.write_text(self.job_path.read_text(encoding="utf-8"), encoding="utf-8")
        other = self.base / "other.json"
        other.write_text(json.dumps({"schema": "something-else"}), encoding="utf-8")
        for jobs in ([self.job_path, twin], [other], [self.base / "absent.json"]):
            with self.subTest(jobs=[j.name for j in jobs]):
                tools = FakeTools()
                code, manifest, _ = self.run_real(tools, jobs)
                self.assertEqual(code, cp.EXIT_REFUSED)
                self.assertIsNone(manifest)
                self.assertEqual(tools.calls, [])


def _make_dir_link(link: Path, target: Path) -> None:
    """A directory alias: a junction on Windows (no privilege needed), else a symlink."""
    if os.name == "nt":
        import _winapi

        _winapi.CreateJunction(str(target), str(link))
    else:
        os.symlink(target, link, target_is_directory=True)


class OutConfinementTests(Harness):
    """--out and the repository root are compared after resolving links (#1605, point 2)."""

    def link(self, name, target):
        link = self.base / name
        _make_dir_link(link, target)
        self.links = getattr(self, "links", []) + [link]
        return link

    def tearDown(self):
        # Remove the links before the temp tree, so its removal never walks through one.
        for link in getattr(self, "links", []):
            (os.rmdir if os.name == "nt" else os.unlink)(link)
        super().tearDown()

    def test_out_through_a_link_into_the_repository_is_refused(self):
        repo = self.base / "repo"
        (repo / "tests").mkdir(parents=True)
        alias = self.link("alias", repo / "tests")
        with mock.patch.object(cp, "_on_drive_c", return_value=False):
            # Lexically outside the repository; resolved, inside it.
            with self.assertRaisesRegex(cp.PlanError, "inside the repository"):
                cp.check_out_dir(alias / "plates", repo=repo)
            # The discriminating twin: the same layout without the link is accepted.
            self.assertEqual(cp.check_out_dir(self.base / "plates", repo=repo), self.base / "plates")

    def test_a_repository_root_reached_through_a_link_still_confines_out(self):
        repo = self.base / "repo"
        repo.mkdir()
        alias = self.link("repo_alias", repo)
        with mock.patch.object(cp, "_on_drive_c", return_value=False):
            with self.assertRaisesRegex(cp.PlanError, "inside the repository"):
                cp.check_out_dir(repo / "plates", repo=alias)

    def test_out_through_a_link_onto_drive_c_is_refused(self):
        drive_c = self.base / "drive_c"
        drive_c.mkdir()
        alias = self.link("to_c", drive_c)
        fake_c = drive_c.resolve()

        def on_c(path):
            path = Path(path)
            return path == fake_c or fake_c in path.parents

        with mock.patch.object(cp, "_on_drive_c", side_effect=on_c):
            with self.assertRaisesRegex(cp.PlanError, "drive C:"):
                cp.check_out_dir(alias / "plates", repo=self.base / "repo")
            self.assertEqual(cp.check_out_dir(self.base / "plates", repo=self.base / "repo"), self.base / "plates")


# The child stops by itself once its heartbeat directory is gone: open() in append mode never creates
# a directory, so the next write raises and the loop ends. The test owns and removes that directory in a
# finally block, so even a red run (a tree kill that missed the child) leaves no process behind.
CHILD = """import sys, time
while True:
    try:
        with open(sys.argv[1], 'a') as handle:
            handle.write('x')
    except OSError:
        raise SystemExit(0)
    time.sleep(0.05)
"""
PARENT = """import subprocess, sys, time
subprocess.Popen([sys.executable, '-c', sys.argv[1], sys.argv[2]])
time.sleep(300)
"""


class ProcessTreeTests(Harness):
    def test_timeout_kills_the_whole_tree_the_tool_started(self):
        """A wrapper whose child keeps running is the lane/pop-capture shape (python -> godot)."""
        beat_dir = self.base / "heartbeat"
        beat_dir.mkdir()
        beat = beat_dir / "heartbeat.txt"
        log = self.base / "tree.log"
        try:
            with self.assertRaises(cp.ToolTimeout) as caught:
                cp.run_tree([sys.executable, "-c", PARENT, CHILD, str(beat)], log, 3.0)
            self.assertTrue(caught.exception.tree_dead, str(caught.exception))
            self.assertTrue(beat.is_file() and beat.stat().st_size > 0, "the child never ran; the test proves nothing")
            size = beat.stat().st_size
            time.sleep(1.0)
            self.assertEqual(beat.stat().st_size, size, "the grandchild still writes after the tree kill")
        finally:
            # Remove the directory until it stays gone; a surviving child then exits on its next write.
            deadline = time.monotonic() + 10
            while beat_dir.exists() and time.monotonic() < deadline:
                shutil.rmtree(beat_dir, ignore_errors=True)
                time.sleep(0.2)
            time.sleep(0.3)
            if beat_dir.exists():
                shutil.rmtree(beat_dir, ignore_errors=True)
            self.assertFalse(beat_dir.exists(), "heartbeat directory could not be removed; a child may survive")

    def test_a_normal_exit_returns_its_code(self):
        self.assertEqual(cp.run_tree([sys.executable, "-c", "raise SystemExit(7)"], self.base / "x.log", 60.0), 7)

    def test_timeout_fails_the_shot_and_an_unconfirmed_tree_aborts_the_run(self):
        code, manifest, _ = self.capture(plan_with(combined(), combined(shot_id="P3-repo-2")), FakeTools("timeout"))
        shots = self.shots(manifest)
        self.assertEqual(code, cp.EXIT_FAILED)
        self.assertEqual(shots["P3-repo"]["process_tree"], "killed")
        self.assertIn("timed out", shots["P3-repo"]["reason"])
        self.assertIsNone(manifest["aborted"])
        self.assertIn("timed out", shots["P3-repo-2"]["reason"], "a confirmed kill lets later shots run")
        blocked = {"id": "P3-x", "fassung": "repo", "tool": "blocked", "reason": "L5: x"}
        code, manifest, tools = self.capture(plan_with(combined(), combined(shot_id="P3-repo-2"), blocked),
                                             FakeTools("timeout_survivor"))
        shots = self.shots(manifest)
        self.assertEqual(code, cp.EXIT_FAILED)
        self.assertEqual(shots["P3-repo"]["process_tree"], "survival_unconfirmed")
        self.assertEqual(shots["P3-repo-2"]["status"], "failed")
        self.assertTrue(shots["P3-repo-2"]["reason"].startswith("not run:"))
        self.assertEqual(shots["P3-x"]["status"], "blocked")
        self.assertIn("P3-repo", manifest["aborted"])
        self.assertEqual(sum(1 for c in tools.calls if "--script" in c), 1, "no tool may start after an unconfirmed kill")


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

    def test_only_the_plate_skips_the_split_capture(self):
        harness = self.read("tests/runtime/gs_combined_1_harness.gd")
        plate = self.read("tests/runtime/gs_combined_1_plate_variant.gd")
        self.assertIn("func _requires_split_screen() -> bool:\n\treturn true\n", harness)
        self.assertIn("func _requires_split_screen() -> bool:\n\treturn false\n", plate)
        self.assertIn('\n\tif _requires_split_screen():\n\t\t_record["split_screen"] = await _split_screen(renderer)\n', harness)
        for variant in ("a", "b"):
            self.assertNotIn("_requires_split_screen", self.read(f"tests/runtime/test_gs_combined_1_variant_{variant}.gd"))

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
