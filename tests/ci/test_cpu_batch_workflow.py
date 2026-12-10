#!/usr/bin/env python3
"""Contract of `.github/workflows/cpu_batch.yml` and its helper `tests/ci/cpu_batch.py`.

Dispatch-only, CPU-runner-only, inputs only through env, an allow-listed job, a ref
that a branch of this repository reaches, and a red status when nothing ran. Each
workflow check also runs against a mutated copy, so a check that cannot fail is
caught. Run directly or through `run_module_tests.py --guard-only`.
"""

from __future__ import annotations

import json
import re
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import cpu_batch  # noqa: E402
import test_preflight_runner_gpu_environment as steps_parser  # noqa: E402
import test_release_builds_runner_trust as trust  # noqa: E402

WORKFLOW = HERE.parents[1] / ".github" / "workflows" / "cpu_batch.yml"
CPU_LABELS = {"self-hosted", "linux", "x64", "cpu"}


def triggers(text: str) -> set[str]:
    block = re.search(r"(?ms)^on:\n(.*?)^\S", text)
    return set(re.findall(r"(?m)^  ([A-Za-z_]+):", block.group(1))) if block else set()


def job_options(text: str) -> list[str]:
    block = re.search(r"(?ms)^      job:\n(.*?)^      \S", text)
    return re.findall(r"(?m)^          - (\S+)$", block.group(1)) if block else []


def expressions_in_run(text: str) -> list[str]:
    lines = text.splitlines()
    found = []
    for name, (start, end) in steps_parser.job_spans(lines).items():
        for step in steps_parser.workflow_steps(lines[start:end]):
            if "${{" in step.run:
                found.append(f"{name}: {step.name}")
    return found


def runner_violations(text: str) -> list[str]:
    bad = []
    for name, data in trust.parse_jobs(text.splitlines()).items():
        labels = {str(label).lower() for label in data["runs_on"]}
        if trust.classify_runner(data["runs_on"], name) == "self-hosted" and labels != CPU_LABELS:
            bad.append(name)
    return bad


class WorkflowContract(unittest.TestCase):
    def setUp(self) -> None:
        self.text = WORKFLOW.read_text(encoding="utf-8")

    def test_dispatch_only(self) -> None:
        self.assertEqual(triggers(self.text), {"workflow_dispatch"})
        self.assertEqual(triggers(self.text.replace("on:\n", "on:\n  push:\n", 1)), {"push", "workflow_dispatch"})

    def test_job_input_is_the_allow_list(self) -> None:
        self.assertIn("        type: choice\n", self.text)
        self.assertEqual(job_options(self.text), list(cpu_batch.ALLOWED_JOBS))

    def test_no_expression_inside_run(self) -> None:
        self.assertEqual(expressions_in_run(self.text), [])
        mutated = self.text.replace('--ref "$CPU_BATCH_REF"', "--ref ${{ inputs.ref }}", 1)
        self.assertNotEqual(mutated, self.text)
        self.assertEqual(len(expressions_in_run(mutated)), 1)

    def test_self_hosted_job_only_on_the_cpu_runner(self) -> None:
        self.assertEqual(runner_violations(self.text), [])
        self.assertIn("cpu-batch", trust.parse_jobs(self.text.splitlines()))
        mutated = self.text.replace("[self-hosted, Linux, X64, cpu]", "[self-hosted, Linux, X64, gpu]")
        self.assertEqual(runner_violations(mutated), ["cpu-batch"])

    def test_own_concurrency_group_never_cancels(self) -> None:
        self.assertIn("  group: cpu-batch-${{ inputs.job }}-${{ inputs.ref }}\n  cancel-in-progress: false\n", self.text)
        for other in WORKFLOW.parent.glob("*.yml"):
            if other != WORKFLOW:
                self.assertNotIn("group: cpu-batch", other.read_text(encoding="utf-8"), other.name)

    def test_every_job_has_a_timeout_and_short_retention(self) -> None:
        lines = self.text.splitlines()
        for name, (start, end) in steps_parser.job_spans(lines).items():
            with self.subTest(job=name):
                self.assertTrue(steps_parser.job_timeout_minutes(lines[start:end])[1])
        self.assertTrue(all(int(days) <= 7 for days in re.findall(r"retention-days: (\d+)", self.text)))

    def test_skipped_or_failed_batch_reports_red(self) -> None:
        report = trust.parse_jobs(self.text.splitlines())["report"]
        self.assertEqual(report["runs_on"], ["ubuntu-latest"])
        self.assertIn("always()", str(report["if"]))
        self.assertIn('[ "$BATCH_RESULT" != "success" ]', self.text)
        self.assertIn("exit 1", self.text.split("  report:", 1)[1])


class FakeGit:
    def __init__(self, heads: str = "", contains: str = "") -> None:
        self.heads, self.contains, self.calls = heads, contains, []

    def __call__(self, *args: str) -> str:
        self.calls.append(args)
        return {"ls-remote": self.heads, "branch": self.contains}.get(args[0], "")


class HelperContract(unittest.TestCase):
    SHA = "a" * 40

    def test_disallowed_job_is_refused_before_git_runs(self) -> None:
        for job in ("", "shell", "build; id", "module-tests --gpu", "BUILD"):
            git = FakeGit()
            with self.subTest(job=job), self.assertRaises(cpu_batch.BatchError):
                cpu_batch.resolve(job, "master", git=git)
            self.assertEqual(git.calls, [])
        self.assertEqual(cpu_batch.main(["resolve", "--job", "rm -rf /", "--ref", "master"]), 2)

    def test_bad_refs_are_refused(self) -> None:
        for ref in ("refs/pull/1/head", "-x", "a..b", "$(id)", "a b", "x.lock", "a" * 39, ""):
            with self.subTest(ref=ref), self.assertRaises(cpu_batch.BatchError):
                cpu_batch.resolve("build", ref, git=FakeGit())

    def test_branch_and_reachable_sha_resolve(self) -> None:
        git = FakeGit(heads=f"{self.SHA}\trefs/heads/lane-d\n")
        self.assertEqual(cpu_batch.resolve("build", "lane-d", git=git), self.SHA)
        with self.assertRaises(cpu_batch.BatchError):
            cpu_batch.resolve("build", "missing", git=FakeGit())
        self.assertEqual(cpu_batch.resolve("build", self.SHA, git=FakeGit(contains="  origin/x\n")), self.SHA)
        with self.assertRaises(cpu_batch.BatchError):  # a fork-only commit: no branch reaches it
            cpu_batch.resolve("build", self.SHA, git=FakeGit(contains=""))

    def test_ooc_bake_needs_a_repo_job_file(self) -> None:
        for job_file in ("", "/abs.json", "../x.json", "a/../../x.json", "job.txt"):
            with self.subTest(job_file=job_file), self.assertRaises(cpu_batch.BatchError):
                cpu_batch.resolve("ooc-bake", "master", job_file, git=FakeGit())

    def test_ooc_job_keeps_sources_in_repo_or_read_only_data(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo, out = Path(tmp) / "repo", Path(tmp) / "out"
            (repo / "jobs").mkdir(parents=True)
            job = repo / "jobs" / "j.json"
            job.write_text(json.dumps({"out_dir": "/elsewhere", "sources": [{"ply": "data/a.ply"}]}), encoding="utf-8")
            written = cpu_batch.ooc_job(repo, "jobs/j.json", out, Path(tmp) / "dest.json")
            self.assertEqual(written["out_dir"], out.as_posix())
            self.assertEqual(written["sources"][0]["ply"], (repo / "data" / "a.ply").resolve().as_posix())
            for ply in ("../outside.ply", str(Path(tmp) / "outside.ply")):
                job.write_text(json.dumps({"sources": [{"ply": ply}]}), encoding="utf-8")
                with self.subTest(ply=ply), self.assertRaises(cpu_batch.BatchError):
                    cpu_batch.ooc_job(repo, "jobs/j.json", out, Path(tmp) / "dest.json")

    def test_summary_never_reports_a_skip_as_passed(self) -> None:
        text = cpu_batch.summary("build", "lane", self.SHA, ["build=success", "run=skipped", "x="])
        self.assertIn("| build | PASS |", text)
        self.assertIn("| run | NOT_RUN | skipped |", text)
        self.assertIn("| x | NOT_RUN | absent |", text)


if __name__ == "__main__":
    unittest.main()
