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
  a superseded key whose lease a lane holds is kept (and GS-GAME-1 holds that
  lease, taken under the cache lock, until its last runtime arm); the preflight fails one byte below its bound and when nothing was measured.

Run directly (``python tests/ci/test_runner_disk_hygiene.py``) or via
``python tests/ci/run_module_tests.py --guard-only``.
"""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import re
import subprocess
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
        self.assertEqual(hygiene.CACHE_LEASE_PREFIX, world_cache.LEASE_PREFIX)
        key = Path("cache") / "gs-game-1-T0-v4-raw" / "abc123"
        self.assertEqual(hygiene._lease_path(key), world_cache.lease_path(key))

    def test_gs_game_1_holds_the_key_lease_through_every_runtime_arm(self) -> None:
        # PR #1655 review: prepare_world released `.lock` on return and the arms
        # then loaded the key unprotected. The lease must be taken under `.lock`
        # and stay held until the last arm has ended.
        sys.path.insert(0, str(ROOT / "tests" / "runtime"))
        try:
            import gs_game_1_lane as lane  # noqa: E402
        finally:
            sys.path.remove(str(ROOT / "tests" / "runtime"))
        events: List[str] = []

        @contextlib.contextmanager
        def cache_lock(root, exclusive):
            events.append("lock")
            try:
                yield
            finally:
                events.append("unlock")

        @contextlib.contextmanager
        def key_lease(key):
            events.append("lease:" + key.parent.name)
            try:
                yield
            finally:
                events.append("unlease")

        def run_arm(binary, project, plan, output, name):
            events.append("arm:" + name)
            return {}

        with tempfile.TemporaryDirectory() as temporary:
            scratch = Path(temporary)
            binary = scratch / "godot"
            binary.write_bytes(b"")
            cache_root = scratch / "cache"
            # A complete marker the lane cannot parse: the real prepare_world finds
            # the key, takes its lease and then stops before any digest or reopen.
            key = hashlib.sha256(("fp" + world_cache.world_id("T0", lane.dispatch.ENCODING_GSQ)
                                  + json.dumps(lane.semantic_job(), sort_keys=True)).encode()).hexdigest()
            marker = cache_root / "gs-game-1-T0-v4-raw" / key[:12] / world_cache.COMPLETE_FILE
            marker.parent.mkdir(parents=True)
            marker.write_text("{", encoding="utf-8")
            original = lane.prepare_world

            def prepare(binary_path, root, out, prime, leases):
                with self.assertRaises(ValueError):
                    original(binary_path, root, out, prime, leases)
                events.append("prepared")
                return scratch / "world.gsplatworld", {}, {}

            args = mock.Mock(out=scratch / "out", job_id="1-1", godot_binary=binary, cache_root=cache_root,
                             prime_world_cache=False, png_dir=None, route_vram_budget_mb=0)
            with mock.patch.object(lane.cache, "cache_lock", cache_lock), \
                    mock.patch.object(lane.cache, "key_lease", key_lease), \
                    mock.patch.object(lane.cache, "ensure_format"), \
                    mock.patch.object(lane.cache, "source_fingerprint", return_value="fp"), \
                    mock.patch.object(lane, "prepare_world", prepare), \
                    mock.patch.object(lane, "run_arm", run_arm), \
                    mock.patch.object(lane.shared_layers, "tree_page_count", return_value=1), \
                    mock.patch.object(lane.verdict, "write_report", return_value={"state": "NOT_RUN"}):
                lane.execute(args)
        arms = [i for i, e in enumerate(events) if e.startswith("arm:")]
        self.assertTrue(arms, events)
        self.assertIn("lease:gs-game-1-T0-v4-raw", events, "the lane never leases its key")
        lease = events.index("lease:gs-game-1-T0-v4-raw")
        self.assertLess(events.index("lock"), lease)
        self.assertLess(lease, events.index("unlock"), "lease not taken under .lock")
        self.assertEqual([events[i] for i in arms],
                         ["arm:" + name for name, _ in lane.verdict.P2_RUNS]
                         + ["arm:control-" + row for row in lane.verdict.CONTROLLED])
        self.assertGreater(events.index("unlease"), arms[-1], "lease released before the last arm ended")


#: Longest time an upload step may hold a runner. 134 successful uploads on the GPU runner
#: took at most 45 s (up to 2026-12-23). A producer's binary on a runner without `gpu` once took 511 s.
UPLOAD_MINUTES = {"gpu": 3, "other": 10}
#: The same for a download. The -O2 binary took at most 82 s, the -g3 developer binary 367 s.
DOWNLOAD_MINUTES = 10


def _runs_whatever_an_upload_did(condition: str, upload_ids: List[str]) -> bool:
    """True if a failed upload before the step cannot change whether the step runs."""
    text = re.sub(r"\s+", "", condition)
    if re.search(r"steps\[", text) or any(re.search(rf"steps\.{re.escape(i)}\b", text) for i in upload_ids):
        return False
    if re.search(r"(?<!!)\bcancelled\(\)|\b(?:success|failure)\(\)", text):
        return False
    return "always()" in text or "!cancelled()" in text


def artifact_violations(workflow: str, job: str, data: Dict[str, object]) -> List[str]:
    """How an artifact transfer of a self-hosted job could hold the runner or hide a verdict."""
    problems: List[str] = []
    labels = [str(label).lower() for label in data["runs-on"]]
    bound = UPLOAD_MINUTES["gpu" if "gpu" in labels else "other"]
    uploaded = False
    upload_ids = [str(step["id"]) for step in data["steps"]
                  if "id" in step and str(step.get("uses", "")).startswith("actions/upload-artifact@")]
    for step in data["steps"]:
        name = f"{workflow}:{job}:{step.get('name')}"
        if uploaded and not _runs_whatever_an_upload_did(str(step.get("if", "")), upload_ids):
            problems.append(f"{name} can be skipped because of an upload before it")
        if str(step.get("uses", "")).startswith("actions/download-artifact@"):
            minutes = step.get("timeout-minutes")
            if not isinstance(minutes, int) or not 0 < minutes <= DOWNLOAD_MINUTES:
                problems.append(f"{name} needs timeout-minutes of at most {DOWNLOAD_MINUTES}, got {minutes!r}")
            if "continue-on-error" in step:
                problems.append(f"{name} would hide a failed download")
        if str(step.get("uses", "")).startswith("actions/upload-artifact@"):
            uploaded = True
            minutes = step.get("timeout-minutes")
            if not isinstance(minutes, int) or not 0 < minutes <= bound:
                problems.append(f"{name} needs timeout-minutes of at most {bound}, got {minutes!r}")
            if "continue-on-error" in step:
                problems.append(f"{name} would hide a failed upload")
    return problems


class ArtifactContract(unittest.TestCase):
    """A hanging upload held the GPU runner for 17 minutes and a failed one skipped the
    readiness enforcement (run 51308356638, 2026-12-23)."""

    def setUp(self) -> None:
        import yaml

        self.jobs = {}
        for workflow, job in self_hosted_linux_jobs():
            text = (ROOT / ".github" / "workflows" / workflow).read_text(encoding="utf-8")
            self.jobs[(workflow, job)] = yaml.safe_load(text)["jobs"][job]

    def test_transfers_are_bounded_and_never_decide_a_check(self) -> None:
        uses = [str(step.get("uses")) for data in self.jobs.values() for step in data["steps"]]
        self.assertGreater(sum("upload-artifact@" in use for use in uses), 20, "the scan is stale")
        self.assertGreater(sum("download-artifact@" in use for use in uses), 8, "the scan is stale")
        for (workflow, job), data in sorted(self.jobs.items()):
            with self.subTest(workflow=workflow, job=job):
                self.assertEqual(artifact_violations(workflow, job, data), [])

    def test_each_violation_is_seen(self) -> None:
        upload = {"name": "up", "id": "upload_x", "uses": "actions/upload-artifact@v4", "timeout-minutes": 3}
        download = {"name": "down", "uses": "actions/download-artifact@v4", "timeout-minutes": 10}
        later = {"name": "check", "if": "${{ !cancelled() }}", "run": "x"}
        gpu = ["self-hosted", "gpu"]
        steps = [download, {"run": "x"}, upload, later, dict(later, **{"if": "always()"})]
        self.assertEqual(artifact_violations("w", "j", {"runs-on": gpu, "steps": steps}), [])
        for label, steps in {
            "no bound": [{key: value for key, value in upload.items() if key != "timeout-minutes"}],
            "bound too long": [dict(upload, **{"timeout-minutes": 4})],
            "failure hidden": [dict(upload, **{"continue-on-error": True})],
            "check without a condition": [upload, {"name": "check", "run": "x"}],
            "check with an implicit success()": [upload, dict(later, **{"if": "steps.a.outcome == 'success'"})],
            "check with an explicit success()": [upload, dict(later, **{"if": "${{ success() }}"})],
            "check only when cancelled": [upload, dict(later, **{"if": "${{ cancelled() }}"})],
            "check only after a failure": [upload, dict(later, **{"if": "${{ failure() }}"})],
            "check bound to the upload": [
                upload, dict(later, **{"if": "${{ !cancelled() && steps.upload_x.outcome == 'success' }}"})],
            "check bound to the upload by index": [
                upload, dict(later, **{"if": "${{ always() && steps['upload_x'].conclusion == 'success' }}"})],
            "download without a bound": [{key: value for key, value in download.items() if key != "timeout-minutes"}],
            "download bound too long": [dict(download, **{"timeout-minutes": 11})],
            "download failure hidden": [dict(download, **{"continue-on-error": True})],
        }.items():
            with self.subTest(label):
                self.assertEqual(len(artifact_violations("w", "j", {"runs-on": gpu, "steps": steps})), 1)

    def test_the_pr_jobs_name_a_failed_upload(self) -> None:
        for key in (("baseline_qa.yml", "gpu-tests"), ("gs_combined_1.yml", "gs-combined-1-gpu")):
            with self.subTest(job=key):
                steps = self.jobs[key]["steps"]
                ids = [step.get("id") for step in steps]
                uploads = [i for i, step in enumerate(steps) if "upload-artifact@" in str(step.get("uses"))]
                for index in uploads:
                    self.assertTrue(str(ids[index]).startswith("upload_"), steps[index]["name"])
                found = [i for i, step in enumerate(steps) if "ci_reports.py upload-summary" in str(step.get("run"))]
                self.assertEqual(len(found), 1)
                self.assertGreater(found[0], max(uploads))
                self.assertEqual(steps[found[0]]["if"], "always()")
                self.assertEqual(steps[found[0]]["env"], {"STEPS_JSON": "${{ toJSON(steps) }}"})
                checks = steps[found[0]]["run"].split("--checks ")[1].split(",")
                self.assertEqual([check for check in checks if check not in ids], [])

    def test_the_summary_separates_uploads_from_checks(self) -> None:
        import ci_reports

        def run(steps: object) -> Tuple[int, str, str]:
            raw = steps if isinstance(steps, str) else json.dumps(
                {name: {"outputs": {}, "outcome": outcome, "conclusion": outcome} for name, outcome in steps.items()})
            with tempfile.TemporaryDirectory() as tmp:
                summary = Path(tmp) / "summary"
                stream = io.StringIO()
                with mock.patch.dict(os.environ, {"STEPS_JSON": raw, "GITHUB_STEP_SUMMARY": str(summary)}), \
                        contextlib.redirect_stdout(stream):
                    code = ci_reports.main(["upload-summary", "--checks", "qa,harness,streaming"])
                return code, stream.getvalue(), summary.read_text(encoding="utf-8") if summary.exists() else ""

        code, out, summary = run({"qa": "success", "harness": "failure", "upload_a": "failure", "upload_b": "success"})
        self.assertEqual(code, 0)
        self.assertIn("::error title=Artifact upload failed::Upload failed: upload_a. This is not a test result.", out)
        for text in (out, summary):
            self.assertIn("passed: qa; failed: harness; not run: streaming", text)
        _, out, summary = run({"qa": "failure", "upload_a": "success", "upload_b": "skipped"})
        self.assertNotIn("::error", out)
        self.assertEqual(summary, "")
        _, out, _ = run("not json")
        self.assertIn("::warning::upload-summary: could not read STEPS_JSON", out)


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

    def prune(self, lock=lambda root: _Held(), lease=lambda key: _Held()):
        return hygiene.prune_world_cache(self.root, self.RETAIN, self.STALE, now=self.now, lock=lock, lease=lease)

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

    def test_leased_superseded_key_is_kept_and_reported(self) -> None:
        # PR #1655 review: a lane loads its key after leaving `.lock`; while it
        # holds the key's lease the key must survive even past retention.
        world = "gs-game-1-T0-v4-raw"
        leased = self.key(world, "aaa", 30 * 86400)
        free = self.key(world, "bbb", 20 * 86400)
        newest = self.key(world, "ccc", 60)
        lease_file = hygiene._lease_path(free)
        lease_file.write_text("", encoding="utf-8")
        asked: List[str] = []

        def lease(key: Path):
            asked.append(key.name)
            return None if key.name == "aaa" else _Held()

        result = self.prune(lease=lease)
        self.assertEqual(result.state, "pruned")
        self.assertEqual(asked, ["aaa", "bbb"], "only deletion candidates ask for the lease")
        self.assertEqual(result.leased, [os.path.join(world, "aaa")])
        self.assertTrue(leased.is_dir(), "a leased key was deleted under a running lane")
        self.assertIn(os.path.join(world, "aaa"), [name for name, _ in result.kept])
        self.assertEqual([name for name, _ in result.removed], [os.path.join(world, "bbb")])
        self.assertFalse(free.exists())
        self.assertFalse(lease_file.exists(), "the lease file outlived its key")
        self.assertTrue(newest.is_dir())
        self.assertTrue(any("running lane holds its lease" in line for line in hygiene._prune_lines(result)))
        # Once the lease is released the same key goes.
        again = self.prune()
        self.assertEqual([name for name, _ in again.removed], [os.path.join(world, "aaa")])
        self.assertEqual(again.leased, [])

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

    @unittest.skipUnless(hygiene.fcntl is not None, "flock is Linux-only")
    def test_real_key_lease_held_by_a_lane_keeps_the_key(self) -> None:
        old = self.key("gs-game-1-T0-v4-raw", "aaa", 30 * 86400)
        self.key("gs-game-1-T0-v4-raw", "bbb", 60)
        with world_cache.cache_lock(self.root, exclusive=True):
            lease = world_cache.key_lease(old)
            lease.__enter__()  # taken under .lock, as gs_game_1_lane.prepare_world does
        try:
            result = hygiene.prune_world_cache(self.root, self.RETAIN, self.STALE, now=self.now)
            self.assertEqual(result.state, "pruned")
            self.assertEqual(result.removed, [])
            self.assertEqual(result.leased, [os.path.join("gs-game-1-T0-v4-raw", "aaa")])
            self.assertTrue(old.is_dir())
        finally:
            lease.__exit__(None, None, None)
        result = hygiene.prune_world_cache(self.root, self.RETAIN, self.STALE, now=self.now)
        self.assertEqual(len(result.removed), 1)
        self.assertFalse(old.exists())
        self.assertFalse(world_cache.lease_path(old).exists())


class ObjectCachePruning(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.root = self.base / hygiene.OBJECT_CACHE_NAME

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def add(self, name: str, used_s_ago: float, size: int = 10) -> Path:
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"x" * size)
        now = time.time()
        os.utime(path, (now - used_s_ago, now))  # Written now, used then: only the use may count.
        return path

    def prune(self, limit: int, users=lambda _root: []):
        return hygiene.prune_object_cache(self.root, limit, users)

    def test_least_recently_used_objects_go_until_the_limit(self) -> None:
        old, middle, new = self.add("A0/a0", 300), self.add("0B/0b", 200), self.add("A0/a1", 100)
        config, other = self.add("config", 900), self.add("notes/a", 900)
        beside = self.add("../godotgs-scons-cache-opt/A0/a0", 900)
        result = self.prune(20)
        self.assertEqual((result.state, result.before_bytes, result.removed, result.removed_bytes), ("measured", 30, 1, 10))
        self.assertFalse(old.exists())
        for path in (middle, new, config, other, beside):
            self.assertTrue(path.exists(), path)
        self.assertEqual(self.prune(20).removed, 0, "within the limit nothing may go")

    def test_a_cache_that_may_be_in_use_is_left_alone(self) -> None:
        old = self.add("A0/a0", 300)
        for users, state in (([4711], "busy"), (None, "unknown")):
            result = self.prune(0, lambda _root, users=users: users)
            self.assertEqual((result.state, result.removed), (state, 0))
            self.assertIn("NOT PRUNED", hygiene._object_cache_lines(result, 35)[0])
        self.assertTrue(old.exists())

    def test_an_object_that_cannot_be_deleted_stops_nothing(self) -> None:
        self.add("A0/a0", 300), self.add("A0/a1", 200)
        with mock.patch.object(hygiene.os, "unlink", side_effect=PermissionError(13, "denied")):
            result = self.prune(0)
        self.assertEqual((result.removed, len(result.errors)), (0, 2))
        self.assertIn("2 errors", hygiene._object_cache_lines(result, 35)[1])

    def test_absent_cache_is_reported(self) -> None:
        self.assertIn("absent", hygiene._object_cache_lines(self.prune(0), 35)[0])

    def test_a_build_is_found_by_its_command_line(self) -> None:
        proc = self.base / "proc"
        cache = Path("/opt/actions-runner/godotgs-scons-cache")

        def process(pid: int, *arguments: str) -> None:
            (proc / str(pid)).mkdir(parents=True)
            (proc / str(pid) / "cmdline").write_bytes("\0".join(arguments).encode() + b"\0")

        self.assertIsNone(hygiene.processes_naming(cache, proc), "no process list is not an empty one")
        process(1, "python", "-m", "SCons", f"cache_path={cache.as_posix()}-opt", "-j16")
        self.assertEqual(hygiene.processes_naming(cache, proc), [])
        process(2, "python", "-m", "SCons", f"cache_path={cache.as_posix()}", "-j16")
        process(3, "bash", "-c", f"scons cache_path={cache.as_posix()} cache_limit=35")
        self.assertEqual(sorted(hygiene.processes_naming(cache, proc) or []), [2, 3])

    @unittest.skipUnless(sys.platform.startswith("linux"), "reads the real /proc")
    def test_the_real_process_list_is_read(self) -> None:
        self.assertEqual(hygiene.processes_naming(self.root), [])
        child = subprocess.Popen([sys.executable, "-c", "input()", f"cache_path={self.root}"], stdin=subprocess.PIPE)
        try:
            self.assertEqual(hygiene.processes_naming(self.root), [child.pid])
        finally:
            child.communicate(b"\n")

    def test_the_limit_is_the_one_scons_gets(self) -> None:
        found = []
        for path in gpu_guard.workflow_paths():
            text = path.read_text(encoding="utf-8")
            uses = re.findall(r"cache_path=/opt/actions-runner/godotgs-scons-cache(?![\w-])", text)
            limits = re.findall(r"cache_path=/opt/actions-runner/godotgs-scons-cache cache_limit=(\d+)", text)
            self.assertEqual(len(uses), len(limits), f"{path.name}: a build without a limit")
            found += limits
        self.assertGreater(len(found), 0, "no workflow uses the cache; the guard has no signal")
        self.assertEqual(set(found), {str(hygiene.OBJECT_CACHE_LIMIT_GIB)})


class FolderSizes(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        for name in ("cache/a/file", "_work/godotGS/godotGS/bin/obj", "_work/_temp/x/log", "top_file"):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"x" * 8192)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_folders_and_two_levels_of_work_are_listed_by_name(self) -> None:
        text = "\n".join(hygiene.folder_sizes(self.root, 60.0))
        self.assertEqual(re.findall(r"`([^`]+)`", text), ["cache", "_work", "_temp", "x", "godotGS", "godotGS"])
        self.assertNotIn("not measured", text)

    def test_sizes_are_those_of_everything_below(self) -> None:
        with mock.patch.object(hygiene, "GIB", 4096):
            self.assertIn("- `cache`: 2.0 GiB", hygiene.folder_sizes(self.root, 60.0))

    def test_time_limit_says_not_measured(self) -> None:
        ticks = iter(range(1000))
        lines = hygiene.folder_sizes(self.root, 4.0, clock=lambda: float(next(ticks)))
        self.assertIn("- `cache`: 0.0 GiB", lines)
        self.assertTrue(lines[-1].endswith("not measured (stopped after 4 s)"), lines)

    @unittest.skipUnless(sys.platform.startswith("linux"), "needs symbolic links")
    def test_symbolic_links_are_neither_listed_nor_followed(self) -> None:
        with tempfile.TemporaryDirectory() as outside:
            (self.root / "link").symlink_to(outside)
            (self.root / "cache" / "link").symlink_to(outside)
            Path(outside, "private").write_bytes(b"x" * (1 << 22))
            with mock.patch.object(hygiene, "GIB", 1 << 20):
                lines = hygiene.folder_sizes(self.root, 60.0)
        self.assertNotIn("link", "\n".join(lines))
        self.assertIn("- `cache`: 0.0 GiB", lines)


class UserDataSizes(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.local = Path(self._tmp.name) / ".local"
        for name in ("share/godot/app_userdata/Known/world", "share/godot/app_userdata/Secret/world",
                     "share/godot/export_templates/x/file", "share/private/file", "lib/file"):
            path = self.local / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"x" * 8192)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_only_names_of_this_repository_are_shown(self) -> None:
        with mock.patch.object(hygiene, "GIB", 4096):
            lines = hygiene.user_data_sizes(self.local, {"Known"}, 60.0)
        self.assertEqual(lines, ["- `Known`: 2.00 GiB", "- 1 folders with other names: 2.00 GiB",
                                 "- other folders of `~/.local`: 6.00 GiB"])

    def test_no_signal_is_said(self) -> None:
        ticks = iter(range(1000))
        lines = hygiene.user_data_sizes(self.local, {"Known"}, 0.0, clock=lambda: float(next(ticks)))
        self.assertTrue(lines and all("not measured (stopped after 0 s)" in line for line in lines), lines)
        self.assertIn("absent", hygiene.user_data_sizes(self.local / "none", set(), 60.0)[0])

    def test_names_come_from_the_projects_of_the_repository(self) -> None:
        self.assertLessEqual({"GodotGS GS-COMBINED-1", "GodotGS Resident HLOD Main View", "GaussianSplattingTest"},
                             hygiene.repository_project_names(ROOT))


class JobUserData(unittest.TestCase):
    def test_only_the_flight_keeps_its_user_data(self) -> None:
        ref = "owner/repo/.github/workflows/%s@refs/heads/master"
        for workflow in {workflow for workflow, _job in self_hosted_linux_jobs()}:
            with mock.patch.dict(os.environ, {"GITHUB_WORKFLOW_REF": ref % workflow}):
                self.assertEqual(hygiene._keeps_home_user_data(), workflow == "beyond_vram_flythrough.yml", workflow)

    def test_a_folder_that_is_not_the_jobs_own_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as work:
            for bad in ("relative", str(Path(work) / ".." / "other")):
                with mock.patch.dict(os.environ, {"RUNNER_TEMP": bad}), self.assertRaises(RuntimeError):
                    hygiene._job_tmp()

    @unittest.skipUnless(sys.platform.startswith("linux"), "needs symbolic links")
    def test_finish_follows_no_link(self) -> None:
        with tempfile.TemporaryDirectory() as work, tempfile.TemporaryDirectory() as outside:
            kept = Path(outside, "kept")
            kept.write_bytes(b"x")
            job_tmp = Path(work, hygiene.JOB_TMP_NAME)
            args = ["finish", "--tmp", str(Path(work, "tmp"))]
            with mock.patch.dict(os.environ, {"RUNNER_TEMP": work}):
                job_tmp.symlink_to(outside)
                self.assertEqual(hygiene.main(args), hygiene.EXIT_FAIL)
                job_tmp.unlink()
                job_tmp.mkdir()
                (job_tmp / hygiene.USER_DATA_NAME).symlink_to(outside)
                self.assertEqual(hygiene.main(args), hygiene.EXIT_OK)
            self.assertFalse(job_tmp.exists())
            self.assertTrue(kept.exists())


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
                   "GITHUB_WORKSPACE": str(work_path), "HOME": str(work_path / "home")}
            old = work_path / "home" / ".local" / "share" / "godot" / "app_userdata" / "GodotGS GS-COMBINED-1" / "world"
            old.parent.mkdir(parents=True)
            old.write_bytes(b"x")
            (work_path / "runner_temp").mkdir()
            args = ["--tmp", str(work_path / "tmp"), "--runner-root", str(work_path / "runner"),
                    "--world-cache", str(work_path / "runner" / "cache")]
            unused = work_path / "runner" / hygiene.OBJECT_CACHE_NAME / "A0" / "a0"
            unused.parent.mkdir(parents=True)
            unused.write_bytes(b"x")
            with mock.patch.dict(os.environ, env):
                free = lambda _path: (2, 1, 0) if unused.exists() else (2 * hygiene.GIB * 50,) * 3
                out = io.StringIO()
                with mock.patch.object(hygiene.shutil, "disk_usage", side_effect=free), \
                        mock.patch.object(hygiene, "OBJECT_CACHE_LIMIT_GIB", 0), contextlib.redirect_stdout(out):
                    self.assertEqual(hygiene.main(["start", *args]), hygiene.EXIT_OK, "the cache is cut before the check")
                self.assertNotIn("Folders in", out.getvalue())
                with mock.patch.object(hygiene.shutil, "disk_usage", return_value=(1, 1, 0)), \
                        contextlib.redirect_stdout(out):
                    self.assertEqual(hygiene.main(["start", *args]), hygiene.EXIT_FAIL)
                self.assertIn(f"- `{hygiene.OBJECT_CACHE_NAME}`: 0.0 GiB", out.getvalue())
                self.assertIn(f"TMPDIR={work_path / 'runner_temp' / hygiene.JOB_TMP_NAME}",
                              env_file.read_text(encoding="utf-8"))
                user_data = work_path / "runner_temp" / hygiene.JOB_TMP_NAME / hygiene.USER_DATA_NAME
                self.assertIn(f"XDG_DATA_HOME={user_data}\n", env_file.read_text(encoding="utf-8"))
                self.assertTrue(user_data.is_dir())
                self.assertIn("- `GodotGS GS-COMBINED-1`: 0.00 GiB", out.getvalue())
                big = hygiene.MIN_FREE_GIB * hygiene.GIB
                with mock.patch.object(hygiene.shutil, "disk_usage", return_value=(2 * big, big, big)):
                    self.assertEqual(hygiene.main(["start", *args]), hygiene.EXIT_OK)
                self.assertEqual(hygiene.main(["finish", *args]), hygiene.EXIT_OK)
                self.assertFalse((work_path / "runner_temp" / hygiene.JOB_TMP_NAME).exists())
                self.assertTrue(old.exists(), "nothing under HOME is deleted")


if __name__ == "__main__":
    unittest.main()
