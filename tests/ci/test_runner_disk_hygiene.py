#!/usr/bin/env python3
"""Guard: every self-hosted Linux job cleans up after itself and refuses a full disk.

`tests/ci/runner_disk_hygiene.py` is the mechanism; this is the guard that makes
it reach the jobs and keeps its deletion rules honest. Two halves:

* **Workflow contract.** Derived, never listed: every job the runner-trust
  classification puts on a self-hosted runner with the ``linux`` label must run
  ``runner_disk_hygiene.py start`` (unconditionally, before any build or engine
  step) and end with ``runner_disk_hygiene.py finish`` under a step-level
  ``always()``. Every such job's ``timeout-minutes`` must stay below the sweep's
  staleness bound, because that bound is what makes deleting another job's
  leftovers safe. An empty derived set fails.
* **Deletion rules.** On real temporary directories: a stale entry of ours is
  removed; a fresh one, a foreign one, a non-matching one and one with a fresh
  file deep inside are kept; the newest world-cache key is never pruned however
  old it is; ``quarantine/`` is never touched; a held cache lock prunes nothing;
  the preflight fails one byte below its bound and when nothing was measured.

Run directly (``python tests/ci/test_runner_disk_hygiene.py``) or via
``python tests/ci/run_module_tests.py --guard-only``.
"""

from __future__ import annotations

import os
import re
import sys
import tempfile
import time
import unittest
from pathlib import Path
from typing import Dict, List, Tuple
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(ROOT / "tests" / "runtime" / "flythrough"))

import runner_disk_hygiene as hygiene  # noqa: E402
import test_preflight_runner_gpu_environment as gpu_guard  # noqa: E402
import test_release_builds_runner_trust as trust  # noqa: E402
import world_cache  # noqa: E402

SCRIPT = "tests/ci/runner_disk_hygiene.py"
_START = re.compile(rf"^{gpu_guard._PYTHON_COMMAND}\s+{re.escape(SCRIPT)}\s+start[ \t]*$")
_FINISH = re.compile(rf"^{gpu_guard._PYTHON_COMMAND}\s+{re.escape(SCRIPT)}\s+finish[ \t]*$")

#: A step whose run text contains one of these builds, installs or launches
#: something that writes to disk; the start step must come before all of them.
_WORK_MARKERS = ("scons", "install-binary", "bin/godot", "dispatch_lane.py", "run_export_smoke.py",
                 "gs_game_1_lane.py", "run_gpu_harness.py", "run_module_tests.py")


def self_hosted_linux_jobs() -> Dict[Tuple[str, str], Tuple[List[str], Dict[str, object]]]:
    policy = trust.runner_label_policy()
    found: Dict[Tuple[str, str], Tuple[List[str], Dict[str, object]]] = {}
    for path in gpu_guard.workflow_paths():
        lines = path.read_text(encoding="utf-8").splitlines()
        jobs = trust.parse_jobs(lines)
        spans = gpu_guard.job_spans(lines)
        for name, data in jobs.items():
            if trust.classify_runner(data["runs_on"], name, policy) != "self-hosted":
                continue
            labels = {str(label).lower() for label in data["runs_on"]}
            if "linux" not in labels:
                continue
            if name not in spans:
                raise gpu_guard.WorkflowContractError(f"{path.name}: job {name!r} block not located")
            start, end = spans[name]
            found[(path.name, name)] = (lines[start:end], data)
    return found


class WorkflowContract(unittest.TestCase):
    def setUp(self) -> None:
        self.jobs = self_hosted_linux_jobs()

    def test_derived_set_is_not_empty(self) -> None:
        self.assertGreater(len(self.jobs), 0, "no self-hosted Linux job was derived; the guard has no signal")

    def test_every_job_starts_with_the_hygiene_step(self) -> None:
        for (workflow, job), (lines, _data) in sorted(self.jobs.items()):
            with self.subTest(workflow=workflow, job=job):
                steps = gpu_guard.workflow_steps(lines)
                starts = gpu_guard.command_steps(steps, _START, SCRIPT + " start")
                self.assertEqual(len(starts), 1, "exactly one runner_disk_hygiene.py start step is required")
                start = starts[0]
                self.assertIsNone(start.condition, "the start step (the disk preflight) must not be conditional")
                self.assertIsNone(start.continue_on_error, "a failed disk preflight must fail the job")
                for step in steps:
                    if step.index == start.index:
                        continue
                    text = step.run.lower()
                    if any(marker in text for marker in _WORK_MARKERS):
                        self.assertLess(start.index, step.index,
                                        f"step {step.name!r} writes before the disk preflight ran")

    def test_every_job_ends_with_the_always_finish_step(self) -> None:
        for (workflow, job), (lines, data) in sorted(self.jobs.items()):
            with self.subTest(workflow=workflow, job=job):
                steps = gpu_guard.workflow_steps(lines)
                finishes = gpu_guard.command_steps(steps, _FINISH, SCRIPT + " finish")
                self.assertEqual(len(finishes), 1, "exactly one runner_disk_hygiene.py finish step is required")
                finish = finishes[0]
                self.assertEqual(finish.index, max(step.index for step in steps), "finish must be the last step")
                self.assertEqual((finish.condition or "").strip(), "always()",
                                 "finish must run on failure too (step-level always())")
                self.assertIsNone(finish.continue_on_error)
                job_if = str(data.get("if") or "")
                self.assertNotIn("always()", job_if, "always() belongs on the cleanup step, never on the job")

    def test_job_timeouts_stay_below_the_staleness_bound(self) -> None:
        for (workflow, job), (lines, _data) in sorted(self.jobs.items()):
            with self.subTest(workflow=workflow, job=job):
                minutes, _declared = gpu_guard.job_timeout_minutes(lines)
                self.assertLess(minutes, hygiene.STALE_AFTER_MINUTES,
                                "a live job could own an entry the sweep treats as stale")

    def test_cache_layout_constants_match_world_cache(self) -> None:
        self.assertEqual(hygiene.CACHE_LOCK_FILE, world_cache.LOCK_FILE)
        self.assertEqual(hygiene.CACHE_COMPLETE_FILE, world_cache.COMPLETE_FILE)
        self.assertEqual(hygiene.CACHE_QUARANTINE_DIR, world_cache.QUARANTINE_DIR)
        self.assertEqual(hygiene.DEFAULT_WORLD_CACHE, world_cache.DEFAULT_CACHE_ROOT)


def _touch(path: Path, age_s: float, now: float, data: bytes = b"x") -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    os.utime(path, (now - age_s, now - age_s))
    return path


def _age_dir(path: Path, age_s: float, now: float) -> None:
    os.utime(path, (now - age_s, now - age_s))


class SweepRules(unittest.TestCase):
    STALE = 3600.0

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.now = time.time()
        self.uid = os.lstat(self.root).st_uid

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def sweep(self, uid=None):
        return hygiene.sweep_stale(self.root, hygiene.TMP_SWEEP_PATTERN, self.STALE, now=self.now,
                                   uid=self.uid if uid is None else uid)

    def test_stale_matching_entries_are_removed(self) -> None:
        _touch(self.root / "godotgs_v4_gpu_1.gsplatworld", 2 * self.STALE, self.now, b"abc")
        old_dir = self.root / "gs_page_store_x"
        _touch(old_dir / "a.bin", 2 * self.STALE, self.now)
        _age_dir(old_dir, 2 * self.STALE, self.now)
        result = self.sweep()
        self.assertEqual(sorted(name for name, _ in result.removed), ["godotgs_v4_gpu_1.gsplatworld", "gs_page_store_x"])
        self.assertEqual(list(self.root.iterdir()), [])
        self.assertEqual(result.removed_bytes, 4)

    def test_fresh_foreign_and_unmatched_entries_are_kept(self) -> None:
        _touch(self.root / "godotgs_fresh.gsplatworld", 10, self.now)
        _touch(self.root / "config.ini", 2 * self.STALE, self.now)
        _touch(self.root / "gsettings-old", 2 * self.STALE, self.now)  # neither gs_ nor gs-
        live = self.root / "gs-export-smoke-1"
        _touch(live / "deep" / "inner.pck", 5, self.now)  # a live job's fresh file deep inside
        _age_dir(live / "deep", 2 * self.STALE, self.now)
        _age_dir(live, 2 * self.STALE, self.now)
        result = self.sweep()
        self.assertEqual(result.removed, [])
        self.assertEqual(result.kept_fresh, 2)
        foreign = self.sweep(uid=self.uid + 1)
        self.assertEqual(foreign.removed, [])
        self.assertEqual(foreign.kept_foreign, 2)
        self.assertEqual(len(list(self.root.iterdir())), 4)

    @unittest.skipUnless(hasattr(os, "symlink") and os.name == "posix", "symlinks on POSIX")
    def test_symlinks_are_not_followed(self) -> None:
        with tempfile.TemporaryDirectory() as outside:
            target = _touch(Path(outside) / "keep.bin", 2 * self.STALE, self.now)
            link = self.root / "godot_link"
            os.symlink(outside, link)
            os.utime(link, (self.now - 2 * self.STALE,) * 2, follow_symlinks=False)
            result = self.sweep()
            self.assertEqual([name for name, _ in result.removed], ["godot_link"])
            self.assertTrue(target.is_file(), "the sweep followed a symlink out of the swept directory")

    def test_absent_directory_is_reported_not_passed(self) -> None:
        result = hygiene.sweep_stale(self.root / "missing", hygiene.TMP_SWEEP_PATTERN, self.STALE, now=self.now)
        self.assertTrue(result.absent)


class _Held:
    def close(self) -> None:
        pass


class WorldCachePruning(unittest.TestCase):
    RETAIN = 14 * 86400.0
    STALE = 3600.0

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name) / "cache"
        self.root.mkdir()
        self.now = time.time()

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def key(self, world: str, name: str, age_s: float, complete: bool = True) -> Path:
        key = self.root / world / name
        _touch(key / "world.gsplatworld", age_s, self.now, b"0123456789")
        if complete:
            _touch(key / hygiene.CACHE_COMPLETE_FILE, age_s, self.now, b"")
        _age_dir(key, age_s, self.now)
        return key

    def prune(self, lock=lambda root: _Held()):
        return hygiene.prune_world_cache(self.root, self.RETAIN, self.STALE, now=self.now, lock=lock)

    def test_newest_key_survives_however_old(self) -> None:
        only = self.key("A-plain_v3_gsq", "abc123", 400 * 86400)
        result = self.prune()
        self.assertEqual(result.removed, [])
        self.assertTrue(only.is_dir())

    def test_superseded_keys_older_than_retention_are_removed(self) -> None:
        world = "gs-game-1-T0-v4-raw"
        old = self.key(world, "aaa", 30 * 86400)
        recent = self.key(world, "bbb", 2 * 86400)
        newest = self.key(world, "ccc", 60)
        result = self.prune()
        self.assertEqual([name for name, _ in result.removed], [f"{world}/aaa".replace("/", os.sep)])
        self.assertFalse(old.exists())
        self.assertTrue(recent.is_dir() and newest.is_dir())
        self.assertEqual(result.removed_bytes, 10)

    def test_interrupted_writes_are_removed_only_when_stale(self) -> None:
        stale = self.key("T0-plain_v3_uncompressed", ".incoming-1-1", 2 * self.STALE, complete=False)
        live = self.key("T0-plain_v3_uncompressed", ".incoming-2-1", 10, complete=False)
        self.prune()
        self.assertFalse(stale.exists())
        self.assertTrue(live.is_dir())

    def test_quarantine_is_never_touched(self) -> None:
        quarantined = self.key(hygiene.CACHE_QUARANTINE_DIR, "A-x-1", 400 * 86400, complete=False)
        self.prune()
        self.assertTrue(quarantined.is_dir())

    def test_held_lock_prunes_nothing_and_says_so(self) -> None:
        old = self.key("gs-game-1-T0-v4-raw", "aaa", 30 * 86400)
        self.key("gs-game-1-T0-v4-raw", "bbb", 60)
        result = self.prune(lock=lambda root: None)
        self.assertEqual(result.state, "busy")
        self.assertEqual(result.removed, [])
        self.assertTrue(old.is_dir())

    def test_absent_cache_is_reported(self) -> None:
        result = hygiene.prune_world_cache(self.root / "missing", self.RETAIN, self.STALE, now=self.now)
        self.assertEqual(result.state, "absent")

    @unittest.skipUnless(hygiene.fcntl is not None, "flock is Linux-only")
    def test_real_flock_held_by_a_lane_is_busy(self) -> None:
        self.key("gs-game-1-T0-v4-raw", "aaa", 30 * 86400)
        self.key("gs-game-1-T0-v4-raw", "bbb", 60)
        with world_cache.cache_lock(self.root, exclusive=False):
            result = hygiene.prune_world_cache(self.root, self.RETAIN, self.STALE, now=self.now)
        self.assertEqual(result.state, "busy")
        result = hygiene.prune_world_cache(self.root, self.RETAIN, self.STALE, now=self.now)
        self.assertEqual(result.state, "pruned")
        self.assertEqual(len(result.removed), 1)


class Preflight(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.path = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def run_with_free(self, free: int):
        return hygiene.preflight([self.path], 100, disk_usage=lambda _p: (1000, 1000 - free, free))

    def test_bound_is_inclusive_and_one_byte_below_fails(self) -> None:
        self.assertTrue(self.run_with_free(100)[0])
        ok, lines = self.run_with_free(99)
        self.assertFalse(ok)
        self.assertIn("TOO LOW", lines[0])

    def test_unmeasurable_disk_fails(self) -> None:
        def broken(_p):
            raise OSError("statvfs failed")
        self.assertFalse(hygiene.preflight([self.path], 100, disk_usage=broken)[0])

    def test_nothing_measured_fails(self) -> None:
        ok, lines = hygiene.preflight([self.path / "absent"], 100, disk_usage=lambda _p: (1, 0, 1))
        self.assertFalse(ok)
        self.assertIn("no signal", lines[-1])

    def test_bound_covers_the_documented_budget(self) -> None:
        # 11 obj + 11 cache overshoot + 4 binaries + 4 outputs + 10 reserve.
        self.assertGreaterEqual(hygiene.MIN_FREE_GIB, 11 + 11 + 4 + 4 + 10)


class Commands(unittest.TestCase):
    def test_refuses_off_linux_instead_of_pretending(self) -> None:
        with mock.patch.object(hygiene.sys, "platform", "win32"):
            self.assertEqual(hygiene.main(["start"]), hygiene.EXIT_FAIL)
            self.assertEqual(hygiene.main(["finish"]), hygiene.EXIT_FAIL)

    @unittest.skipUnless(sys.platform.startswith("linux"), "the commands run on the Linux runner only")
    def test_start_exports_tmpdir_and_fails_red_on_a_full_disk(self) -> None:
        with tempfile.TemporaryDirectory() as work:
            work_path = Path(work)
            env_file = work_path / "github_env"
            env = {"RUNNER_TEMP": str(work_path / "runner_temp"), "GITHUB_ENV": str(env_file),
                   "GITHUB_WORKSPACE": str(work_path)}
            (work_path / "runner_temp").mkdir()
            args = ["--tmp", str(work_path / "tmp"), "--runner-root", str(work_path / "runner"),
                    "--world-cache", str(work_path / "runner" / "cache")]
            with mock.patch.dict(os.environ, env):
                with mock.patch.object(hygiene.shutil, "disk_usage", return_value=(1, 1, 0)):
                    self.assertEqual(hygiene.main(["start", *args]), hygiene.EXIT_FAIL)
                self.assertIn(f"TMPDIR={work_path / 'runner_temp' / hygiene.JOB_TMP_NAME}",
                              env_file.read_text(encoding="utf-8"))
                big = hygiene.MIN_FREE_GIB * hygiene.GIB
                with mock.patch.object(hygiene.shutil, "disk_usage", return_value=(2 * big, big, big)):
                    self.assertEqual(hygiene.main(["start", *args]), hygiene.EXIT_OK)
                self.assertEqual(hygiene.main(["finish", *args]), hygiene.EXIT_OK)
                self.assertFalse((work_path / "runner_temp" / hygiene.JOB_TMP_NAME).exists())


if __name__ == "__main__":
    unittest.main()
