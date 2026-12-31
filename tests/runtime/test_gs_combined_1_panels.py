#!/usr/bin/env python3
"""Synthetic PNG tests for the V1 window check and its CLI. Run with NumPy and Pillow."""

from __future__ import annotations

import contextlib
import copy
import hashlib
import importlib.util
import io
import json
import re
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import numpy as np
from PIL import Image

import run_runtime_validation as runner
from test_gs_combined_1_verdict import CLEAN_LOG, EXPECTATIONS_PATH, _with_split, passing_record

HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location("gs_combined_1_panels", HERE / "gs_combined_1_panels.py")
P = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(P)


def _fixture(folder):
    """Patterned images and constructed timestamps for the oracle, independent of GPU output."""
    record = _with_split({"variant": "A", "scenario": "GS-COMBINED-1 Variant A",
                          "schema": P.verdict.SCHEMA, "frames_requested": 600,
                          "frames": [{"stats": {"object_drawn_splats": []}}] * 600})
    del record["frames"]
    split = record["split_screen"]
    for view in split["views"]:
        view["frames"] = [f if f["frame"] in P.SAMPLES else None for f in view["frames"]]
    write_panels(record, folder)
    return record


def write_panels(record, folder):
    folder.mkdir()
    split = record["split_screen"]
    left, right = split["views"]
    for capture in (split, left, right):
        capture["screenshots"] = {}
    source = f"C:/sample/gs_combined_1/{record['variant']}/"
    for i in P.SAMPLES:
        window = Image.new("RGB", (1280, 720))
        for side, view in enumerate((left, right)):
            step = 240 if i == 300 else i
            rgb = (30 + side * 120, step % 255, 75)
            eye = Image.new("RGBA", (1280, 720), (*rgb, 255))
            eye.paste((50, 20, 90, 255), (0, 0, 80, 120))
            view["frames"][i]["frame_digest"] = hashlib.sha256(eye.tobytes()).hexdigest()
            name = f"split_{view['viewport_id']}_{i:03}.png"
            view["screenshots"][str(i)] = source + name
            eye.save(folder / name, compress_level=1)
            x = 640 * side
            window.paste(rgb, (x, 180, x + 640, 540))
            window.paste((50, 20, 90), (x, 180, x + 40, 240))
        name = f"split_root_{i:03}.png"
        split["screenshots"][str(i)] = source.replace("/", "\\") + name
        window.save(folder / name, compress_level=1)


class PanelGateTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.folder = Path(scratch.name) / "B"
        self.record = _with_split(passing_record("B"))
        write_panels(self.record, self.folder)
        self.path = self.folder / "record.json"
        self.path.write_text(json.dumps(self.record), encoding="utf-8")

    def test_runtime_classifier_requires_the_actual_window(self):
        output = self.folder.parent / "output"
        module = runner._load_gs_combined_1_verdict_module()

        # Isolate the classifier from the unrelated controls and host monitoring.
        def classify(expected):
            result = runner.TestResult(self.record["scenario"], [], 0.0, 0, runner.METRICS_MARKER, "",
                                       status="passed", metrics={"record_path": str(self.path)})
            with mock.patch.object(runner, "GS_COMBINED_1_OUTPUT", output), \
                    mock.patch.object(runner, "_gs_combined_1_machine_state", return_value=""), \
                    mock.patch.object(runner, "_load_gs_combined_1_verdict_module", return_value=module), \
                    mock.patch.object(module, "run_controls", return_value={}):
                runner._classify_gs_combined_1(result)
            self.assertEqual(result.status, expected, result.reasons)
            verdict = json.loads((output / "B" / "verdict.json").read_text(encoding="utf-8"))
            self.assertEqual(verdict["regressions"], [] if expected == "passed" else ["V1"])
            self.assertEqual(verdict["gate_met"], expected == "passed")
            return verdict["assertions"]["V1"]

        classify("passed")
        # Replay the copied record too. A previous run populated all three images.
        artifact = output / "B"
        log = output / "run.log"
        log.write_text(CLEAN_LOG, encoding="utf-8")
        unrelated = artifact / "unrelated.png"
        unrelated.write_bytes(b"keep")
        args = ["--record", str(artifact / "record.json"), "--log", str(log),
                "--expectations", str(EXPECTATIONS_PATH)]
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(P.verdict._main(args), 0)
        for label in ("root", "101", "102"):
            path = self.folder / f"split_{label}_000.png"
            original = path.read_bytes()
            path.unlink()
            row = classify("failed")
            self.assertEqual(row["codes"], ["invalid:split_panels"])
            self.assertIn(path.name, row["detail"]["panel_error"])
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(P.verdict._main(args), 1)
            self.assertFalse((artifact / path.name).exists())
            self.assertEqual(unrelated.read_bytes(), b"keep")
            path.write_bytes(original)

        with mock.patch.object(runner, "GS_COMBINED_1_OUTPUT", output):
            aborted = runner.TestResult(self.record["scenario"], [], 0.0, 1, "", "")
            self.assertEqual(runner._classify_gs_combined_1(aborted).status, "failed")
            for name in ("record.json", "verdict.json", "verdict.md"):
                self.assertFalse((artifact / name).exists())
            self.assertEqual(unrelated.read_bytes(), b"keep")

    def test_verdict_cli_rejects_each_bad_half(self):
        log, out = self.folder / "run.log", self.folder / "verdict.json"
        log.write_text(CLEAN_LOG, encoding="utf-8")
        args = ["--record", str(self.path), "--log", str(log), "--expectations", str(EXPECTATIONS_PATH),
                "--out", str(out)]
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(P.verdict._main(args), 0)
        for i, side in ((100, 0), (599, 1)):
            path = self.folder / f"split_root_{i:03}.png"
            original = path.read_bytes()
            with Image.open(path) as image:
                if side == 0:
                    left = image.crop((0, 180, 640, 540))
                    image.paste(image.crop((640, 180, 1280, 540)), (0, 180))
                    image.paste(left, (640, 180))
                else:
                    image.paste((0, 0, 0), (640, 180, 1280, 540))
                image.save(path)
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(P.verdict._main(args), 1)
            verdict, = json.loads(out.read_text(encoding="utf-8"))
            self.assertFalse(verdict["gate_met"])
            self.assertEqual(verdict["regressions"], ["V1"])
            row = verdict["assertions"]["V1"]
            self.assertEqual(row["codes"], ["value:split_panels"])
            self.assertEqual(row["failing_frames"], 1)
            failed = [(p["frame"], p["side"]) for p in row["detail"]["panels"] if not p["match"]]
            self.assertEqual(failed, [(100, 0), (100, 1)] if side == 0 else [(599, 1)])
            path.write_bytes(original)


class PanelTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        scratch = tempfile.TemporaryDirectory()
        cls.addClassCleanup(scratch.cleanup)
        cls.folder = Path(scratch.name) / "A"
        cls.original = _fixture(cls.folder)

    def setUp(self):
        self.record = copy.deepcopy(self.original)
        self.split = self.record["split_screen"]
        self.left, self.right = self.split["views"]

    def run_cli(self, status, code):
        path = self.folder / "record.json"
        path.write_text(json.dumps(self.record), encoding="utf-8")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            actual = P.main([str(path)])
        result = json.loads(out.getvalue())
        self.assertEqual(actual, code, result)
        self.assertEqual(result["status"], status)
        return result

    def test_sample_policy_matches_harness(self):
        source = (HERE / "gs_combined_1_harness.gd").read_text(encoding="utf-8")
        declaration = re.search(r"^const SCREENSHOT_FRAMES := (\[.*\])$", source, re.MULTILINE)
        self.assertEqual(list(P.SAMPLES), json.loads(declaration[1]))

    def test_all_panels_including_fixed_input(self):
        result = self.run_cli("MATCH", 0)
        self.assertEqual([(p["frame"], p["side"]) for p in result["panels"]],
                         [(i, s) for i in P.SAMPLES for s in (0, 1)])

    def test_cli_rejects_swapped_and_duplicate_and_empty_panels(self):
        for i, mode in zip(P.SAMPLES[:3], ("swap", "duplicate", "empty")):
            path = self.folder / f"split_root_{i:03}.png"
            self.addCleanup(path.write_bytes, path.read_bytes())
            with Image.open(path) as image:
                left = image.crop((0, 180, 640, 540))
                right = image.crop((640, 180, 1280, 540))
                if mode == "swap":
                    image.paste(right, (0, 180))
                if mode == "empty":
                    image.paste((0, 0, 0), (640, 180, 1280, 540))
                else:
                    image.paste(left, (640, 180))
                image.save(path)
        panels = self.run_cli("MISMATCH", 1)["panels"]
        self.assertEqual([(p["frame"], p["side"]) for p in panels if not p["match"]],
                         [(0, 0), (0, 1), (100, 1), (199, 1)])

    def test_digest_includes_alpha(self):
        path = self.folder / "split_101_000.png"
        self.addCleanup(path.write_bytes, path.read_bytes())
        with Image.open(path) as eye:
            eye.putpixel((0, 0), (50, 20, 90, 254))
            eye.save(path)
        self.assertIn("digest", self.run_cli("INVALID", 2)["error"])

    def test_missing_local_root(self):
        path = self.folder / "split_root_000.png"
        self.addCleanup(path.write_bytes, path.read_bytes())
        path.unlink()
        self.assertIn("missing", self.run_cli("INVALID", 2)["error"])

    def test_duplicate_draw_outside_frozen_segment(self):
        path = self.folder / "split_root_100.png"
        self.addCleanup(path.write_bytes, path.read_bytes())
        path.write_bytes((self.folder / "split_root_000.png").read_bytes())
        self.assertIn("duplicate", self.run_cli("INVALID", 2)["error"])

    def test_no_incomplete_or_remapped_sources(self):
        paths = self.left["screenshots"]
        old = paths.pop("0")
        self.assertIn("incomplete", self.run_cli("INVALID", 2)["error"])
        for bad in (self.right["screenshots"]["0"], paths["100"], old.replace("/A/", "/B/"),
                    old.replace("sample", "foreign"), old.replace("/A/", "/A/../A/")):
            paths["0"] = bad
            self.assertIn("source", self.run_cli("INVALID", 2)["error"])

    def test_wrong_camera_and_clock(self):
        self.split["views"].reverse()
        self.assertIn("camera", self.run_cli("INVALID", 2)["error"])
        self.split["views"].reverse()
        self.left["frames"][0]["engine_frame"] += 1
        self.assertIn("stale", self.run_cli("INVALID", 2)["error"])

    def test_uniform_images_cannot_validate_each_other(self):
        eyes = [np.full((8, 8, 4), c, dtype=np.uint8) for c in (15, 99)]
        window = np.zeros_like(eyes[0])
        window[2:6, :4], window[2:6, 4:] = 15, 99
        for image in [window, *eyes]:
            image[:, :, 3] = 255
        self.assertEqual([p["match"] for p in P._measure(window, eyes, 0)], [False, False])

    def test_one_opaque_pixel_does_not_make_a_panel_visible(self):
        eyes = [np.full((8, 8, 4), c, dtype=np.uint8) for c in (15, 99)]
        for eye in eyes:
            eye[:2, :2] = 27
            eye[:, :, 3] = 255
        window = np.zeros_like(eyes[0])
        window[2:6] = np.concatenate([eye[::2, ::2] for eye in eyes], axis=1)
        self.assertEqual([p["match"] for p in P._measure(window, eyes, 0)], [True, True])
        window[2:6, :4, 3] = 0
        window[2, 0, 3] = 255
        eyes[1][:, :, 3] = 0
        eyes[1][0, 0, 3] = 255
        self.assertEqual([p["match"] for p in P._measure(window, eyes, 0)], [False, False])

    def test_empty_png_and_duplicate_mapping_are_invalid(self):
        path = self.folder / "split_root_000.png"
        self.addCleanup(path.write_bytes, path.read_bytes())
        path.write_bytes(b"")
        self.run_cli("INVALID", 2)
        record = self.folder / "record.json"
        record.write_text('{"0":"one","0":"two"}', encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "duplicate"):
            P.check(record)


if __name__ == "__main__":
    unittest.main()
