#!/usr/bin/env python3
"""Contracts of scripts/media/ (make_media.py, compose_hlod_strip.py, plot_trace.py). No GPU, no engine.

Tool runs (the engine, ffmpeg) are replaced by a fake runner that records the command and writes the
file the command would write. Producer-format inputs are captures, not hand-written imitations
(tests/AGENTS.md):

- tests/ci/fixtures/painterly_capture_plates/pop_dolly.json: hlod_pop_capture.gd output, verbatim (see
  tests/ci/test_painterly_capture_plates.py for how it was captured). Defect cases are edits of it.
- tests/runtime/flythrough/fixtures/bv07/tsmoke.manifest.json: generate_world.py sidecar, verbatim (see
  that directory's README). The tests set world.file_sha256 to the digest of placeholder world bytes.
- tests/ci/fixtures/painterly_capture_plates/realscan_sidecar.json: an auto-tree sidecar
  (godotgs-auto-tree-manifest/1) written by tests/runtime/realscan/realscan_world.py over the repo's
  synthetic flower-field PLY. The tests set its input/output sha256 fields to placeholder digests.

World files and frames are placeholder bytes: the tools only hash them or hand them to the fake runner.
"""
from __future__ import annotations

import contextlib
import copy
import hashlib
import importlib.util
import io
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
MEDIA = ROOT / "scripts" / "media"
POP_DOLLY = ROOT / "tests" / "ci" / "fixtures" / "painterly_capture_plates" / "pop_dolly.json"
GENERATOR_MANIFEST = ROOT / "tests" / "runtime" / "flythrough" / "fixtures" / "bv07" / "tsmoke.manifest.json"
AUTO_TREE_SIDECAR = ROOT / "tests" / "ci" / "fixtures" / "painterly_capture_plates" / "realscan_sidecar.json"


def _load(name: str):
    spec = importlib.util.spec_from_file_location(f"gs_media_{name}", MEDIA / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


make_media = _load("make_media")
compose = _load("compose_hlod_strip")
plot = _load("plot_trace")
prov = make_media.prov


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class FakeRunner:
    """Records commands; writes the output file of each ffmpeg call; answers git and nvidia-smi."""

    def __init__(self, fail_on: str = ""):
        self.calls = []
        self.fail_on = fail_on

    def __call__(self, cmd, **kwargs):
        cmd = [str(c) for c in cmd]
        self.calls.append((cmd, kwargs.get("cwd")))
        if self.fail_on and any(self.fail_on in c for c in cmd):
            return subprocess.CompletedProcess(cmd, 1, "", "fake failure")
        if cmd[0] == "git":
            return subprocess.CompletedProcess(cmd, 0, "0123456789abcdef0123456789abcdef01234567\n" if "rev-parse" in cmd else "", "")
        if cmd[0] == "nvidia-smi":
            return subprocess.CompletedProcess(cmd, 0, "Test GPU, 1.0\n", "")
        if "ffmpeg" in Path(cmd[0]).name:
            target = Path(cmd[-1])
            if not target.is_absolute():
                target = Path(kwargs["cwd"]) / target
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(b"\x00media" + bytes(80 * 1024))
        return subprocess.CompletedProcess(cmd, 0, "", "")


class Temp(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory(prefix="gs_media_pipeline_")
        self.tmp = Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def synthetic_world(self) -> Path:
        """A generate_world.py output: placeholder world bytes plus the captured generator manifest."""
        out = self.tmp / "gen"
        out.mkdir()
        data = b"GSWORLD-placeholder-generated"
        (out / "world.gsplatworld").write_bytes(data)
        manifest = json.loads(GENERATOR_MANIFEST.read_text(encoding="utf-8"))
        manifest["world"]["file_sha256"] = sha(data)
        (out / "world.manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
        return out

    def auto_tree_world(self, source_dir: Path, input_sha: str | None = None) -> Path:
        out = self.tmp / "tree"
        out.mkdir()
        data = b"GSWORLD-placeholder-v4"
        world = out / "world_v4.gsplatworld"
        world.write_bytes(data)
        sidecar = json.loads(AUTO_TREE_SIDECAR.read_text(encoding="utf-8"))
        sidecar["output_file_sha256"] = sha(data)
        sidecar["input_file_sha256"] = input_sha or sha((source_dir / "world.gsplatworld").read_bytes())
        world.with_suffix(".manifest.json").write_text(json.dumps(sidecar), encoding="utf-8")
        return world


class Plan(Temp):
    def test_repository_plan_is_valid_and_has_a_ready_item(self):
        plan = make_media.load_plan(make_media.DEFAULT_PLAN)
        ready = [i["id"] for i in plan["items"] if i["status"] == "ready"]
        self.assertIn("M2a", ready)
        for item in plan["items"]:
            self.assertEqual(item["source"]["class"], "synthetic", item["id"])

    def test_planned_item_is_refused_with_its_reason(self):
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            code = make_media.main(["--item", "M1", "--out", str(self.tmp / "o")])
        self.assertEqual(code, 2)
        self.assertIn("planned, not ready", err.getvalue())

    def test_plan_defects_are_refused(self):
        good = json.loads(make_media.DEFAULT_PLAN.read_text(encoding="utf-8"))
        defects = []
        p = copy.deepcopy(good); p["schema"] = "other"; defects.append(p)
        p = copy.deepcopy(good); p["items"].append(copy.deepcopy(p["items"][0])); defects.append(p)
        p = copy.deepcopy(good); p["items"][0]["planned_reason"] = ""; defects.append(p)
        p = copy.deepcopy(good); p["items"][1]["kind"] = "screen_recording"; defects.append(p)
        p = copy.deepcopy(good); p["items"][1]["source"]["class"] = "public"; defects.append(p)
        p = copy.deepcopy(good); p["items"][1]["outputs"][0]["formats"] = ["avi"]; defects.append(p)
        p = copy.deepcopy(good); del p["items"][1]["caption"]; defects.append(p)
        for index, plan in enumerate(defects):
            with self.subTest(defect=index):
                with self.assertRaises(make_media.Refused):
                    make_media.validate_plan(plan)


class Provenance(Temp):
    def item(self, **overrides):
        plan = make_media.load_plan(make_media.DEFAULT_PLAN)
        item = copy.deepcopy(make_media.find_item(plan, "M2a"))
        item.update(overrides)
        return item

    def test_real_scan_world_is_refused(self):
        for path in ("Z:/GS-Aufnahmen/garden/world.gsplatworld", "z:\\realdata\\x.gsplatworld",
                     "/srv/gs-testdaten/scan/world.gsplatworld"):
            with self.subTest(path=path):
                with self.assertRaisesRegex(make_media.Refused, "real-scan root"):
                    make_media.check_provenance(self.item(), [Path(path)], Path(path), None)

    def test_private_without_approval_is_refused(self):
        item = self.item(source={"class": "private"})
        with self.assertRaisesRegex(make_media.Refused, "owner_approval is missing"):
            make_media.check_provenance(item, [], self.tmp / "w.gsplatworld", None)

    def test_cc_by_without_approval_is_refused(self):
        item = self.item(source={"class": "cc_by_public", "license": {"name": "CC BY 4.0",
                         "url": "https://creativecommons.org/licenses/by/4.0/", "credit": "x"}})
        with self.assertRaisesRegex(make_media.Refused, "owner_approval is missing"):
            make_media.check_provenance(item, [], self.tmp / "w.gsplatworld", None)

    def test_private_real_scan_with_approval_is_admitted(self):
        world = self.tmp / "w.gsplatworld"
        world.write_bytes(b"x")
        item = self.item(source={"class": "private"}, owner_approval={"date": "2026-12-05", "item": "M2a", "by": "owner"})
        evidence = make_media.check_provenance(item, [Path("Z:/GS-Aufnahmen/a.ply")], world, None)
        self.assertEqual(evidence, {"world_sha256": sha(b"x")})

    def test_synthetic_world_without_evidence_is_refused(self):
        world = self.tmp / "loose.gsplatworld"
        world.write_bytes(b"x")
        with self.assertRaisesRegex(make_media.Refused, "origin not established"):
            make_media.check_provenance(self.item(), [world], world, None)

    def test_generated_world_is_admitted(self):
        gen = self.synthetic_world()
        evidence = make_media.check_provenance(self.item(), [gen / "world.gsplatworld"], gen / "world.gsplatworld", None)
        self.assertEqual(evidence["generator"], make_media.GENERATOR_ID)
        self.assertEqual(evidence["tier"], "T-smoke")

    def test_generated_world_with_wrong_digest_is_refused(self):
        gen = self.synthetic_world()
        (gen / "world.gsplatworld").write_bytes(b"edited")
        with self.assertRaisesRegex(make_media.Refused, "does not match the generator manifest"):
            make_media.check_provenance(self.item(), [], gen / "world.gsplatworld", None)

    def test_auto_tree_world_of_generated_world_is_admitted(self):
        gen = self.synthetic_world()
        world = self.auto_tree_world(gen)
        evidence = make_media.check_provenance(self.item(), [world, gen], world, gen)
        self.assertEqual(evidence["auto_tree_schema"], make_media.AUTO_TREE_SCHEMA)
        self.assertEqual(evidence["world_sha256"], sha(world.read_bytes()))

    def test_auto_tree_world_of_another_input_is_refused(self):
        gen = self.synthetic_world()
        world = self.auto_tree_world(gen, input_sha="0" * 64)
        with self.assertRaisesRegex(make_media.Refused, "not the generated world"):
            make_media.check_provenance(self.item(), [world, gen], world, gen)

    def test_auto_tree_world_without_source_is_refused(self):
        gen = self.synthetic_world()
        world = self.auto_tree_world(gen)
        with self.assertRaisesRegex(make_media.Refused, "needs --world-source"):
            make_media.check_provenance(self.item(), [world], world, None)


class Environment(Temp):
    def test_out_on_drive_c_is_refused(self):
        with self.assertRaisesRegex(make_media.Refused, "drive C:"):
            make_media.check_out_dir(Path("C:/media-work/x"))

    def test_out_inside_repository_is_refused(self):
        with self.assertRaisesRegex(make_media.Refused, "inside the repository"):
            make_media.check_out_dir(ROOT / "docs" / "assets" / "media" / "x", repo=ROOT)

    def test_non_empty_out_is_refused(self):
        (self.tmp / "file").write_text("x")
        # The temp dir may be on C: (Windows); the drive rule has its own case above.
        with mock.patch.object(make_media.prov, "windows_drive", lambda _p: ""), \
                self.assertRaisesRegex(make_media.Refused, "not empty"):
            make_media.check_out_dir(self.tmp, repo=ROOT)

    def test_dev_binary_is_refused(self):
        binary = self.tmp / "godot.windows.editor.dev.x86_64.exe"
        binary.write_bytes(b"x")
        with self.assertRaisesRegex(make_media.Refused, "dev"):
            make_media.check_binary(binary, "target=editor")
        release = self.tmp / "godot.windows.editor.x86_64.exe"
        release.write_bytes(b"x")
        with self.assertRaisesRegex(make_media.Refused, "dev"):
            make_media.check_binary(release, "target=editor dev_build=yes")
        with self.assertRaisesRegex(make_media.Refused, "--build-flavor"):
            make_media.check_binary(release, " ")


class FullRun(Temp):
    def test_m2a_run_writes_valid_manifests_without_local_paths(self):
        gen = self.synthetic_world()
        world = self.auto_tree_world(gen)
        binary = self.tmp / "godot.windows.editor.x86_64.exe"
        binary.write_bytes(b"binary")
        out = self.tmp / "out"
        runner = FakeRunner()
        argv = ["--item", "M2a", "--out", str(out), "--godot-binary", str(binary),
                "--build-flavor", "target=editor optimize=speed_trace dev_build=no",
                "--world", str(world), "--world-source", str(gen)]
        with mock.patch.object(make_media, "check_out_dir", lambda o, repo=ROOT: Path(o)), \
                contextlib.redirect_stdout(io.StringIO()):
            code = make_media.main(argv, runner=runner)
        self.assertEqual(code, 0)
        plan = json.loads((out / "pop_plan.json").read_text(encoding="utf-8"))
        self.assertEqual(plan["world"], str(world))
        self.assertFalse(plan["dolly"]["settle_each_step"])
        tools = [Path(c[0][1]).name if len(c[0]) > 1 else "" for c in runner.calls]
        self.assertIn("run_pop_capture.py", tools)
        self.assertIn("compose_hlod_strip.py", tools)
        published = sorted(p.name for p in (out / "publish").iterdir() if not p.name.endswith(prov.MANIFEST_SUFFIX))
        self.assertEqual(published, ["hlod-blocks-load-poster.webp", "hlod-blocks-load.gif",
                                     "hlod-blocks-load.mp4", "hlod-blocks-load.webm"])
        for name in published:
            path = out / "publish" / name
            manifest = json.loads(path.with_name(name + prov.MANIFEST_SUFFIX).read_text(encoding="utf-8"))
            self.assertEqual(prov.validate_manifest(manifest, name, prov.content_identity(path), name), [])
            self.assertEqual(manifest["item"], "M2a")
            self.assertEqual(manifest["source_class"], "synthetic")
            self.assertEqual(manifest["capture"]["world"]["tree_sha"], json.loads(
                world.with_suffix(".manifest.json").read_text(encoding="utf-8"))["tree_sha"])
            text = json.dumps(manifest)
            for local in (str(self.tmp), str(self.tmp).replace("\\", "/"), str(ROOT).replace("\\", "/")):
                self.assertNotIn(local, text)
            self.assertIn("<out>", text)

    def test_approved_private_item_writes_valid_manifests(self):
        # The approval names the plan item (M2a); every output manifest must still validate (Codex, PR #1625).
        gen = self.synthetic_world()
        binary = self.tmp / "godot.x86_64"
        binary.write_bytes(b"binary")
        plan = json.loads(make_media.DEFAULT_PLAN.read_text(encoding="utf-8"))
        item = next(i for i in plan["items"] if i["id"] == "M2a")
        item["source"] = {"class": "private"}
        item["owner_approval"] = {"date": "2026-12-05", "item": "M2a", "by": "owner"}
        plan_path = self.tmp / "plan.json"
        plan_path.write_text(json.dumps(plan), encoding="utf-8")
        out = self.tmp / "out"
        argv = ["--plan", str(plan_path), "--item", "M2a", "--out", str(out), "--godot-binary", str(binary),
                "--build-flavor", "target=editor optimize=speed_trace", "--world", str(gen / "world.gsplatworld")]
        with mock.patch.object(make_media, "check_out_dir", lambda o, repo=ROOT: Path(o)),                 contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(make_media.main(argv, runner=FakeRunner()), 0)
        manifests = sorted((out / "publish").glob("*" + prov.MANIFEST_SUFFIX))
        self.assertEqual(len(manifests), 4)
        for path in manifests:
            manifest = json.loads(path.read_text(encoding="utf-8"))
            self.assertEqual(manifest["owner_approval"]["item"], "M2a")

    def test_failed_step_fails_the_run(self):
        gen = self.synthetic_world()
        binary = self.tmp / "godot.x86_64"
        binary.write_bytes(b"binary")
        argv = ["--item", "M2a", "--out", str(self.tmp / "out"), "--godot-binary", str(binary),
                "--build-flavor", "target=editor optimize=speed_trace", "--world", str(gen / "world.gsplatworld")]
        with mock.patch.object(make_media, "check_out_dir", lambda o, repo=ROOT: Path(o)), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            code = make_media.main(argv, runner=FakeRunner(fail_on="run_pop_capture.py"))
        self.assertEqual(code, 1)

    def test_dry_run_runs_nothing(self):
        gen = self.synthetic_world()
        binary = self.tmp / "godot.x86_64"
        binary.write_bytes(b"binary")
        runner = FakeRunner()
        argv = ["--item", "M2a", "--out", str(self.tmp / "out"), "--godot-binary", str(binary),
                "--build-flavor", "target=editor optimize=speed_trace", "--world", str(gen / "world.gsplatworld"),
                "--dry-run"]
        with mock.patch.object(make_media, "check_out_dir", lambda o, repo=ROOT: Path(o)), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(make_media.main(argv, runner=runner), 0)
        self.assertEqual(runner.calls, [])
        self.assertFalse((self.tmp / "out").exists())


class Compose(Temp):
    def capture(self, dolly: dict) -> Path:
        cap = self.tmp / "cap"
        (cap / "frames").mkdir(parents=True)
        for row in dolly["rows"]:
            (cap / row["shot"]).write_bytes(b"\x89PNG placeholder")
        (cap / "dolly.json").write_text(json.dumps(dolly), encoding="utf-8")
        return cap

    def test_captured_dolly_composes(self):
        dolly = json.loads(POP_DOLLY.read_text(encoding="utf-8"))
        cap = self.capture(dolly)
        runner = FakeRunner()
        with contextlib.redirect_stdout(io.StringIO()):
            code = compose.main(["--capture", str(cap), "--out", str(self.tmp / "out")], runner=runner)
        self.assertEqual(code, 0)
        self.assertEqual(len(runner.calls), len(dolly["rows"]))
        raw = (self.tmp / "out" / "text" / "0000.txt").read_bytes()
        # drawtext draws nothing at all for a textfile with CR LF line ends (seen with ffmpeg on Windows).
        self.assertNotIn(b"\r", raw)
        text = raw.decode("utf-8")
        self.assertIn(f"nodes drawn {len(dolly['rows'][0]['drawn_node_ids'])}", text)
        self.assertIn("settled", text)
        for cmd, cwd in runner.calls:
            self.assertEqual(Path(cwd), self.tmp / "out")
            filtergraph = cmd[cmd.index("-vf") + 1]
            self.assertNotRegex(filtergraph, r"[A-Za-z]:[\\/]", "a drive path inside the filtergraph needs escaping")

    def test_unsettled_step_is_labelled(self):
        dolly = json.loads(POP_DOLLY.read_text(encoding="utf-8"))
        dolly["rows"][1]["settle"] = {}
        dolly["rows"][0]["settle"] = {"settled": False, "frames": 600, "wall_s": 10.0}
        panels = compose.panel_rows(dolly)
        self.assertIn("not settled: settle deadline expired", panels[0]["lines"])
        self.assertIn("not settled: streaming in progress", panels[1]["lines"])
        self.assertFalse(panels[0]["settled"] or panels[1]["settled"])

    def test_failed_screenshot_is_refused(self):
        dolly = json.loads(POP_DOLLY.read_text(encoding="utf-8"))
        dolly["rows"][1]["shot_error"] = "save failed"
        cap = self.capture(dolly)
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(compose.main(["--capture", str(cap), "--out", str(self.tmp / "o")], runner=FakeRunner()), 2)

    def test_missing_frame_is_refused(self):
        dolly = json.loads(POP_DOLLY.read_text(encoding="utf-8"))
        cap = self.capture(dolly)
        (cap / dolly["rows"][0]["shot"]).unlink()
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(compose.main(["--capture", str(cap), "--out", str(self.tmp / "o")], runner=FakeRunner()), 2)

    def test_no_rows_is_refused(self):
        cap = self.capture({"first_settle": {}, "rows": []})
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(compose.main(["--capture", str(cap), "--out", str(self.tmp / "o")], runner=FakeRunner()), 2)

    def test_ffmpeg_failure_fails(self):
        dolly = json.loads(POP_DOLLY.read_text(encoding="utf-8"))
        cap = self.capture(dolly)
        with contextlib.redirect_stderr(io.StringIO()):
            code = compose.main(["--capture", str(cap), "--out", str(self.tmp / "o")], runner=FakeRunner(fail_on="ffmpeg"))
        self.assertEqual(code, 1)


class Plot(Temp):
    def test_captured_dolly_plots(self):
        out = self.tmp / "chart.svg"
        with contextlib.redirect_stdout(io.StringIO()):
            code = plot.main(["--input", str(POP_DOLLY), "--x", "distance_m", "--y", "rendered_splat_count",
                              "--y", "hlod_selected_splats", "--out", str(out)])
        self.assertEqual(code, 0)
        svg = out.read_text(encoding="utf-8")
        rows = json.loads(POP_DOLLY.read_text(encoding="utf-8"))["rows"]
        self.assertEqual(svg.count("<polyline"), 2)
        first = svg.split('points="', 1)[1].split('"', 1)[0]
        self.assertEqual(len(first.split()), len(rows))
        self.assertIn("Source: pop_dolly.json", svg)

    def test_series_without_points_is_refused(self):
        with contextlib.redirect_stderr(io.StringIO()):
            code = plot.main(["--input", str(POP_DOLLY), "--x", "distance_m", "--y", "no_such_key",
                              "--out", str(self.tmp / "c.svg")])
        self.assertEqual(code, 2)
        self.assertFalse((self.tmp / "c.svg").exists())

    def test_skipped_rows_are_reported(self):
        data = json.loads(POP_DOLLY.read_text(encoding="utf-8"))
        data["rows"][0]["rendered_splat_count"] = None
        points, skipped = plot.series(data, "rows", "distance_m", ["rendered_splat_count"])
        self.assertEqual(skipped, [1])
        svg = plot.render_svg(points, ["rendered_splat_count"], "distance_m", "t", "d.json", skipped=skipped)
        self.assertIn("Rows without a value skipped: rendered_splat_count 1.", svg)


if __name__ == "__main__":
    unittest.main()
