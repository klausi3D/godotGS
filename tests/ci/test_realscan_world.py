#!/usr/bin/env python3
"""Contracts of the local real-scan world tool (tests/runtime/realscan/realscan_world.py).

The tool writes into, and deletes under, the job's out_dir, while real scans are
read-only. These tests pin the two properties that keep a scan safe:

* out_dir and a scan's directory must not overlap in EITHER direction, compared
  after resolving links (symlink, or a junction on Windows), and a refused job
  touches nothing;
* the bake deletes only the fresh work directory the run created itself, never a
  pre-existing path in out_dir.

Compose, bake and load are mocked: no Godot binary and no scan are needed.
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tests" / "runtime" / "realscan" / "realscan_world.py"

_spec = importlib.util.spec_from_file_location("realscan_world_under_test", TOOL)
realscan_world = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(realscan_world)

SCAN_BYTES = b"ply\nformat binary_little_endian 1.0\nelement vertex 0\nend_header\n"


def _make_link(link: Path, target: Path) -> None:
    """A directory alias: a junction on Windows (no privilege needed), else a symlink."""
    if os.name == "nt":
        import _winapi

        _winapi.CreateJunction(str(target), str(link))
    else:
        os.symlink(target, link, target_is_directory=True)


class RealScanWorldToolTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="gs_realscan_tool_test_")
        self.tmp = Path(self._tmp.name).resolve()
        self.addCleanup(self._tmp.cleanup)

    def _scan(self, directory: Path) -> Path:
        directory.mkdir(parents=True, exist_ok=True)
        scan = directory / "scan.ply"
        scan.write_bytes(SCAN_BYTES)
        return scan

    def _job(self, out_dir: Path, scan: Path) -> Path:
        job = self.tmp / "job.json"
        job.write_text(json.dumps({"schema": realscan_world.SCHEMA, "out_dir": str(out_dir), "name": "w",
                                   "sources": [{"ply": str(scan)}]}), encoding="utf-8")
        return job

    def _main_must_refuse(self, out_dir: Path, scan: Path) -> None:
        job = self._job(out_dir, scan)
        forbidden = mock.Mock(side_effect=AssertionError("a refused job must not run a step"))
        with mock.patch.object(realscan_world, "run_doctest", forbidden), \
                mock.patch.object(realscan_world.subprocess, "run", forbidden), \
                mock.patch.object(realscan_world.shutil, "rmtree", forbidden):
            code = realscan_world.main(["--godot-binary", sys.executable, "--job", str(job), "--repo", str(ROOT)])
        self.assertEqual(code, 2)
        forbidden.assert_not_called()
        self.assertEqual(scan.read_bytes(), SCAN_BYTES)

    def test_scan_inside_out_dir_is_refused_and_kept(self) -> None:
        out_dir = self.tmp / "out"
        scan = self._scan(out_dir / "bake_scratch")
        self._main_must_refuse(out_dir, scan)

    def test_out_dir_inside_scan_directory_is_refused(self) -> None:
        scan = self._scan(self.tmp / "scans")
        self._main_must_refuse(scan.parent / "out", scan)

    def test_overlap_through_a_link_is_refused(self) -> None:
        scan = self._scan(self.tmp / "scans")
        alias = self.tmp / "alias"
        _make_link(alias, scan.parent)
        self.addCleanup(os.rmdir if os.name == "nt" else os.unlink, alias)
        # Lexically out_dir is outside the scan directory; resolved, it is inside.
        self._main_must_refuse(alias / "out", scan)
        # And the reverse: a scan reached through the link lies inside out_dir.
        self._main_must_refuse(self.tmp, alias / "scan.ply")

    def test_bake_deletes_only_its_own_work_directory(self) -> None:
        scan = self._scan(self.tmp / "scans")
        out_dir = self.tmp / "out"
        keep = out_dir / "bake_scratch" / "keep.bin"
        keep.parent.mkdir(parents=True)
        keep.write_bytes(b"not the tool's")
        bake_dirs = []

        def fake_doctest(binary, case, env, log):
            log.write_text("mocked", encoding="utf-8")
            if case == realscan_world.COMPOSE_CASE:
                compose = json.loads(Path(env["GS_REALSCAN_JOB"]).read_text(encoding="utf-8"))
                plain = Path(compose["out"])
                plain.write_bytes(b"plain")
                (plain.parent / (plain.stem + ".tool_report.json")).write_text(
                    json.dumps({"input_splats": 2, "splat_count": 1}), encoding="utf-8")
            else:
                Path(env["GS_REALSCAN_NODES_OUT"]).write_text(
                    json.dumps({"node_count": 3, "leaf_count": 2, "max_depth": 1}), encoding="utf-8")
            return True, 0.0, 0, "test cases: 1 | 1 passed | 0 failed"

        def fake_bake(command, **kwargs):
            arg = dict(zip(command[command.index("--") + 1::2], command[command.index("--") + 2::2]))
            scratch = Path(arg["--scratch"])
            self.assertTrue(scratch.is_dir())
            bake_dirs.append(scratch.parent)
            Path(arg["--output"]).write_bytes(b"baked")
            Path(arg["--report"]).write_text(json.dumps({"error": 0, "node_count": 3}), encoding="utf-8")
            return subprocess.CompletedProcess(command, 0)

        job = self._job(out_dir, scan)
        with mock.patch.object(realscan_world, "run_doctest", fake_doctest), \
                mock.patch.object(realscan_world.subprocess, "run", fake_bake), \
                mock.patch.object(realscan_world.world_cache, "source_fingerprint", return_value="0" * 64):
            code = realscan_world.main(["--godot-binary", sys.executable, "--job", str(job), "--repo", str(ROOT)])
        self.assertEqual(code, 0)
        self.assertEqual(len(bake_dirs), 1)
        work = bake_dirs[0]
        self.assertEqual(work.parent, out_dir)
        self.assertTrue(work.name.startswith("realscan_bake_"))
        self.assertFalse(work.exists(), "the run's own work directory is removed after a successful bake")
        self.assertEqual(keep.read_bytes(), b"not the tool's")
        self.assertEqual(scan.read_bytes(), SCAN_BYTES)
        # The plate capture binds a world to its job by this digest (capture_plates.py, L5).
        summary = json.loads((out_dir / "summary.json").read_text(encoding="utf-8"))
        self.assertEqual(summary["job_sha256"], hashlib.sha256(job.read_bytes()).hexdigest())

    # ---- tiled mode: compose per source, then the streaming merge (#1549, #1471) ----

    def _tiled_job(self, out_dir: Path, scans, copies=None, tiled=True) -> Path:
        sources = [{"ply": str(s)} for s in scans]
        if copies is not None:
            sources[-1]["copies"] = copies
        body = {"schema": realscan_world.SCHEMA, "out_dir": str(out_dir), "name": "w", "sources": sources}
        if tiled is not None:
            body["tiled"] = tiled
        job = self.tmp / "job.json"
        job.write_text(json.dumps(body), encoding="utf-8")
        return job

    def _run_tiled(self, job: Path, merge_report):
        """Runs main() with mocked steps. Each compose keeps 10 splats; merge_report(expected) -> report dict."""
        seen = {"compose": [], "merge": None}

        def fake_doctest(binary, case, env, log):
            log.write_text("mocked", encoding="utf-8")
            if case == realscan_world.COMPOSE_CASE:
                compose = json.loads(Path(env["GS_REALSCAN_JOB"]).read_text(encoding="utf-8"))
                seen["compose"].append(compose)
                out = Path(compose["out"])
                out.write_bytes(b"tile")
                (out.parent / (out.stem + ".tool_report.json")).write_text(
                    json.dumps({"input_splats": 12, "splat_count": 10, "sh_degree": 3}), encoding="utf-8")
            elif case == realscan_world.MERGE_CASE:
                merge = json.loads(Path(env["GS_REALSCAN_MERGE_JOB"]).read_text(encoding="utf-8"))
                seen["merge"] = merge
                out = Path(merge["out"])
                out.write_bytes(b"plain")
                expected = sum(10 * len(i["copies"]) for i in merge["inputs"])
                (out.parent / (out.stem + ".merge_report.json")).write_text(json.dumps(merge_report(expected)), encoding="utf-8")
            else:
                Path(env["GS_REALSCAN_NODES_OUT"]).write_text(
                    json.dumps({"node_count": 3, "leaf_count": 2, "max_depth": 1}), encoding="utf-8")
            return True, 0.0, 0, "test cases: 1 | 1 passed | 0 failed"

        def fake_bake(command, **kwargs):
            arg = dict(zip(command[command.index("--") + 1::2], command[command.index("--") + 2::2]))
            Path(arg["--output"]).write_bytes(b"baked")
            Path(arg["--report"]).write_text(json.dumps({"error": 0, "node_count": 3}), encoding="utf-8")
            return subprocess.CompletedProcess(command, 0)

        with mock.patch.object(realscan_world, "run_doctest", fake_doctest), \
                mock.patch.object(realscan_world.subprocess, "run", fake_bake), \
                mock.patch.object(realscan_world.world_cache, "source_fingerprint", return_value="0" * 64):
            code = realscan_world.main(["--godot-binary", sys.executable, "--job", str(job), "--repo", str(ROOT)])
        return code, seen

    @staticmethod
    def _verified(expected):
        return {"splat_count": expected, "verify_status": "within_tolerance", "verify_paired": expected,
                "verify_unpaired": 0, "verify_outside_tolerance": 0, "sh_degree": 3}

    def test_copies_need_tiled(self) -> None:
        scan = self._scan(self.tmp / "scans")
        job = self._tiled_job(self.tmp / "out", [scan], copies=[{"yaw_deg": 90}], tiled=None)
        code, seen = self._run_tiled(job, self._verified)
        self.assertEqual(code, 2)
        self.assertEqual(seen["compose"], [])

    def test_bad_copy_is_refused(self) -> None:
        scan = self._scan(self.tmp / "scans")
        for copies in ([], [{"yaw_deg": "90"}], [{"offset": [0, 1]}], [{"scale": 2}]):
            with self.subTest(copies=copies):
                job = self._tiled_job(self.tmp / "out", [scan], copies=copies)
                code, seen = self._run_tiled(job, self._verified)
                self.assertEqual(code, 2)
                self.assertEqual(seen["compose"], [])

    def test_tiled_job_composes_each_source_then_merges_with_copies(self) -> None:
        scans = [self._scan(self.tmp / f"scans{i}") for i in range(3)]
        out_dir = self.tmp / "out"
        copies = [{}, {"yaw_deg": 90, "offset": [0, 0, 8]}]
        code, seen = self._run_tiled(self._tiled_job(out_dir, scans, copies=copies), self._verified)
        self.assertEqual(code, 0)
        # One compose run per source, each with exactly that source and without its copies.
        self.assertEqual([c["sources"] for c in seen["compose"]], [[{"ply": str(s)}] for s in scans])
        merge = seen["merge"]
        self.assertEqual([Path(i["world"]).name for i in merge["inputs"]],
                         ["tile_000.gsplatworld", "tile_001.gsplatworld", "tile_002.gsplatworld"])
        self.assertEqual([i["copies"] for i in merge["inputs"]], [[{}], [{}], copies])
        summary = json.loads((out_dir / "summary.json").read_text(encoding="utf-8"))
        self.assertEqual(summary["status"], "complete")
        self.assertEqual(summary["merge"]["expected_splats"], 40)
        self.assertEqual(summary["compose"]["kept_splats"], 30)
        for scan in scans:
            self.assertEqual(scan.read_bytes(), SCAN_BYTES)

    def test_merge_without_a_within_tolerance_verdict_fails(self) -> None:
        scans = [self._scan(self.tmp / f"scans{i}") for i in range(2)]
        reports = {
            "mismatch": lambda n: dict(self._verified(n), verify_status="mismatch", verify_outside_tolerance=1),
            "verify not run": lambda n: {"splat_count": n, "verify_status": "not_run"},
            "no verdict": lambda n: {"splat_count": n},
            "lost splats": lambda n: dict(self._verified(n), splat_count=n - 1),
            "unpaired": lambda n: dict(self._verified(n), verify_paired=n - 1),
        }
        for label, report in reports.items():
            with self.subTest(label):
                out_dir = self.tmp / ("out_" + label.replace(" ", "_"))
                code, _ = self._run_tiled(self._tiled_job(out_dir, scans), report)
                self.assertEqual(code, 1)
                summary = json.loads((out_dir / "summary.json").read_text(encoding="utf-8"))
                self.assertEqual(summary["failed_step"], "merge")
                self.assertFalse((out_dir / "w.gsplatworld").exists(), "no bake after a failed merge")

    def _world_tile(self, directory: Path) -> Path:
        directory.mkdir(parents=True, exist_ok=True)
        tile = directory / "tile.gsplatworld"
        tile.write_bytes(b"ready tile")
        return tile

    def test_ready_tile_is_merged_without_compose(self) -> None:
        scan = self._scan(self.tmp / "scans")
        tile = self._world_tile(self.tmp / "tiles")
        out_dir = self.tmp / "out"
        copies = [{}, {"yaw_deg": 180}]
        job = self.tmp / "job.json"
        job.write_text(json.dumps({"schema": realscan_world.SCHEMA, "out_dir": str(out_dir), "name": "w", "tiled": True,
                                   "sources": [{"ply": str(scan)}, {"world": str(tile), "copies": copies}]}), encoding="utf-8")
        code, seen = self._run_tiled(job, self._verified)
        self.assertEqual(code, 0)
        self.assertEqual(len(seen["compose"]), 1, "only the PLY source is composed")
        self.assertEqual(seen["merge"]["inputs"][1], {"world": str(tile), "copies": copies})
        self.assertEqual(tile.read_bytes(), b"ready tile")
        # Without a lost-splat check from a compose report, the merge's own count still decides.
        code, _ = self._run_tiled(job, lambda n: dict(self._verified(n), verify_paired=n - 1))
        self.assertEqual(code, 1)

    def test_ready_tile_rules(self) -> None:
        tile = self._world_tile(self.tmp / "tiles")
        cases = {
            "not tiled": ({"world": str(tile)}, False, self.tmp / "out"),
            "placement keys": ({"world": str(tile), "offset": [0, 0, 0]}, True, self.tmp / "out"),
            "tile inside out_dir": ({"world": str(tile)}, True, self.tmp),
            "missing file": ({"world": str(self.tmp / "none.gsplatworld")}, True, self.tmp / "out"),
        }
        for label, (source, tiled, out_dir) in cases.items():
            with self.subTest(label):
                job = self.tmp / "job.json"
                job.write_text(json.dumps({"schema": realscan_world.SCHEMA, "out_dir": str(out_dir), "tiled": tiled,
                                           "sources": [source]}), encoding="utf-8")
                code, seen = self._run_tiled(job, self._verified)
                self.assertEqual(code, 2)
                self.assertIsNone(seen["merge"])
        self.assertEqual(tile.read_bytes(), b"ready tile")


if __name__ == "__main__":
    unittest.main()
