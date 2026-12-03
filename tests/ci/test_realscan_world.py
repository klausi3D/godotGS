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


if __name__ == "__main__":
    unittest.main()
