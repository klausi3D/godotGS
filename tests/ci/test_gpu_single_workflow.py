#!/usr/bin/env python3
"""Contract of `.github/workflows/gpu_single.yml` and its helper `tests/ci/gpu_single.py`.

Every rule of the workflow also runs against a changed copy that breaks it. No runner, no binary: the test process is a
small Python child. Run directly or through `run_module_tests.py --guard-only`.
"""

from __future__ import annotations

import hashlib
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import yaml

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "tests" / "ci"), str(ROOT / "tests" / "runtime")]

import cpu_batch  # noqa: E402
import gpu_single  # noqa: E402
import run_runtime_validation as runtime  # noqa: E402
from test_cpu_batch_workflow import FakeGit, expressions_in_run  # noqa: E402

WORKFLOW = (ROOT / ".github" / "workflows" / "gpu_single.yml").read_text(encoding="utf-8")
FIXTURES = ROOT / "tests" / "ci" / "fixtures"
REF, BASE = "a" * 40, "b" * 40
# The line is from ResourceFormatLoaderGDScript::load (gdscript.cpp); main.cpp then ends with exit code 1.
PARSE_ERROR = "import sys; sys.exit('ERROR: Failed to load script \"x.gd\" with error \"Parse error\".')"


def violations(text: str) -> set[str]:
    data = yaml.safe_load(text)
    jobs, trigger = data["jobs"], data[True]  # YAML reads the key `on` as True
    steps = [(name, step) for name, job in jobs.items() for step in job["steps"]]
    uploads = [step["with"] for _, step in steps if "upload-artifact@" in step.get("uses", "")]
    env = jobs["gpu-single"]["env"]
    rules = {
        "dispatch only": set(trigger) == {"workflow_dispatch"},
        "kinds": trigger["workflow_dispatch"]["inputs"]["kind"].get("options") == list(gpu_single.NAMES),
        "expression in run": not expressions_in_run(text),
        "permissions": data["permissions"] == {"contents": "read"} and not any("permissions" in job for job in jobs.values()),
        "runners": [job["runs-on"] for job in jobs.values()] == [
            "ubuntu-latest", ["self-hosted", "Linux", "X64", "cpu"], ["self-hosted", "Linux", "X64", "gpu", "rtx3080"]],
        "credentials": all(step["with"].get("persist-credentials") is False for name, step in steps
                           if "checkout@" in step.get("uses", "") and name != "resolve"),
        "scans": all(env.get(name) == "" for name in gpu_single.HIDDEN),
        "cache": "--cache-readonly cache_path=" in text and "cache_limit" not in text,
        "queue": data["concurrency"] == {"group": "gpu-single-${{ inputs.ref }}", "cancel-in-progress": False},
        "built first": jobs["gpu-single"]["needs"] == ["resolve", "build"] and "SCons" not in str(jobs["gpu-single"]),
        "time": 2 * gpu_single.MAX_MINUTES + 25 <= jobs["gpu-single"]["timeout-minutes"] <= 90,
        "retention": len(uploads) == 2 and all(1 <= upload["retention-days"] <= 7 for upload in uploads),
    }
    return {name for name, kept in rules.items() if not kept}


class Workflow(unittest.TestCase):
    def test_the_workflow_keeps_every_rule(self) -> None:
        self.assertEqual(violations(WORKFLOW), set())

    def test_each_broken_rule_is_seen(self) -> None:
        for rule, old, new in (
            ("dispatch only", "on:\n", "on:\n  push:\n"),
            ("kinds", "          - script\n", ""),
            ("expression in run", "gpu_single.py resolve\n", "gpu_single.py resolve ${{ inputs.ref }}\n"),
            ("permissions", "  contents: read\n", "  contents: write\n"),
            ("runners", "X64, cpu]", "X64]"),
            ("credentials", "persist-credentials: false", "persist-credentials: true"),
            ("scans", "      GS_ROOM_SCAN: ''\n", ""),
            ("cache", "--cache-readonly ", ""),
            ("queue", "cancel-in-progress: false", "cancel-in-progress: true"),
            ("built first", "needs: [resolve, build]", "needs: [resolve]"),
            ("time", "timeout-minutes: 90", "timeout-minutes: 60"),
            ("retention", "retention-days: 7", "retention-days: 30"),
        ):
            with self.subTest(rule):
                self.assertIn(old, WORKFLOW)
                self.assertEqual(violations(WORKFLOW.replace(old, new, 1)), {rule})


class Inputs(unittest.TestCase):
    def test_bad_input_is_refused_before_git_runs(self) -> None:
        good = ("gpu-test", "*[HazardRepro]*", "10", "lane", "")
        for index, bad in ((0, "shell"), (1, "***"), (1, "a`id`b"), (1, "$(id)"), (1, "abc\nx"), (1, ""), (2, "0"), (2, "31"),
                           (2, "-1"), (2, "1e1"), (3, "refs/pull/1/head"), (3, "")):
            git = FakeGit(heads=None)
            with self.subTest(bad=bad), self.assertRaises((gpu_single.Refused, cpu_batch.BatchError)):
                gpu_single.resolve(*good[:index], bad, *good[index + 1:], git=git)
            self.assertEqual(git.calls, [])
        for kind, name in (("script", "tests/runtime/a/../../ci/x.gd"), ("script", "modules/x.gd"), ("script", "tests/runtime/x.py"),
                           ("script", "/tests/runtime/x.gd"), ("runtime-scenario", "--gd-script")):
            with self.subTest(name=name), self.assertRaises(gpu_single.Refused):
                gpu_single.check_inputs(kind, name, "10")

    def test_commits(self) -> None:
        def resolve(ref: str, base: str, git: FakeGit) -> dict:
            return gpu_single.resolve("script", "tests/runtime/x.gd", "30", ref, base, git=git)

        both = resolve(REF, "lane", FakeGit(heads=None, contains=" origin/x\n"))
        self.assertEqual((both["ref_sha"], both["base_sha"]), (REF, BASE))
        self.assertEqual(json.loads(both["arms"]), [{"arm": "ref", "sha": REF}, {"arm": "base", "sha": BASE}])
        self.assertEqual(json.loads(resolve("lane", "", FakeGit(heads=None))["arms"]), [{"arm": "ref", "sha": BASE}])
        with self.assertRaises(gpu_single.Refused):
            resolve("lane", "lane", FakeGit(heads=None))
        with self.assertRaises(cpu_batch.BatchError):  # a commit that only a fork has
            resolve("lane", REF, FakeGit(heads=None))

    def test_commands(self) -> None:
        def command(kind: str, name: str) -> list[str]:
            return gpu_single.command(kind, name, Path("godot"), ROOT, Path("out"), 600)

        self.assertEqual(command("gpu-test", "*a, b*"), ["godot", "--gs-gpu-test", "--test-case=*a\\, b*"])
        config = json.loads((ROOT / "tests/runtime/runtime_scenarios.json").read_text(encoding="utf-8"))
        for name in {name for profile in config["profiles"].values() for name in profile["gd_tests"]}:
            gpu_single.check_inputs("runtime-scenario", name, "10")
        scenario = command("runtime-scenario", "World Streaming Gate")  # in three profiles, the first is release-ci
        self.assertEqual(scenario[scenario.index("--profile") + 1], "streaming-gpu-ci")
        self.assertIn("--allow-skips", scenario)
        script = command("script", "tests/runtime/test_flat_splat_projection.gd")
        self.assertTrue((Path(script[script.index("--path") + 1]) / "project.godot").is_file())
        for kind, name in (("runtime-scenario", "No Such Scenario"), ("script", "tests/runtime/no_such_script.gd")):
            with self.subTest(name=name), self.assertRaises(gpu_single.Refused):
                command(kind, name)


class States(unittest.TestCase):
    def test_gpu_test(self) -> None:
        """Both outputs were captured from a real binary (tests/ci/fixtures)."""
        mixed = (FIXTURES / "gpu_harness_zero_assert_sample.txt").read_text(encoding="utf-8")
        red = (FIXTURES / "gpu_harness_red_sample.txt").read_text(encoding="utf-8")
        nothing = mixed.replace("cases: 3 | 3 passed", "cases: 0 | 0 passed").replace("assertions: 5 | 5", "assertions: 0 | 0")
        empty = mixed.replace("assertions: 5 | 5", "assertions: 0 | 0")
        start = mixed.splitlines()[0]
        for text, code, expected in ((mixed, 0, ("PASS", 3, 5)), (red, 1, ("FAIL", 13, 158)), (red, 0, ("FAIL", 13, 158)),
                                     (mixed, 139, ("FAIL", 3, 5)), (nothing, 0, ("NOT_RUN", 0, 0)), (empty, 0, ("NOT_RUN", 3, 0)),
                                     (start, -11, ("FAIL", "-", "-")), (start, 0, ("NOT_RUN", "-", "-")), ("", 1, ("NOT_RUN", "-", "-"))):
            with self.subTest(expected=expected, code=code):
                self.assertEqual(gpu_single.judge("gpu-test", "x", code, text, Path())[:3], expected)
        self.assertIn("no test case matches", gpu_single.judge("gpu-test", "x", 0, nothing, Path())[3])

    def test_runtime_scenario(self) -> None:
        """The report comes from the real harness code, not from a copy of its format."""
        name = "Flat Splat Projection"
        done = '[RUNTIME_PASS] {"scenario": "%s", "assertions": 4}' % name
        for other, code, output, state in ((name, 0, done, "PASS"), (name, 1, done, "FAIL"), (name, 0, "", "FAIL"), (name, 124, "", "TIMEOUT"),
                                           (name, 127, "", "NOT_RUN"), (name, 0, "[RUNTIME_SKIP] no GPU", "NOT_RUN"),
                                           (name, 1, 'Failed to load script "x.gd"', "NOT_RUN"), ("Other", 0, done, "NOT_RUN")):
            with self.subTest(state=state, code=code), tempfile.TemporaryDirectory() as tmp:
                result = runtime._classify_result(runtime.TestResult(other, [], 1.0, code, output, ""), fail_on_skip=False,
                                                  allow_skip_tests=set(), require_completion=True)
                (Path(tmp) / "runtime_report.json").write_text(json.dumps(runtime.summarise([result])), encoding="utf-8")
                self.assertEqual(gpu_single.judge("runtime-scenario", name, 0, "", Path(tmp))[0], state)
        self.assertEqual(gpu_single.judge("runtime-scenario", name, 0, "", Path("nowhere"))[0], "NOT_RUN")

    def test_verdict(self) -> None:
        for ref, base, green in (("PASS", None, True), ("PASS", "FAIL", True), ("PASS", "PASS", True), ("PASS", "NOT_RUN", False),
                                 ("PASS", "TIMEOUT", False), ("FAIL", "PASS", False), ("NOT_RUN", None, False), ("TIMEOUT", None, False)):
            rows = {"ref": {"state": ref}, **({"base": {"state": base}} if base else {})}
            with self.subTest(ref=ref, base=base):
                self.assertEqual(gpu_single.verdict(rows)[0], green)


class Run(unittest.TestCase):
    """The whole `run` with a Python child in place of the engine."""

    def run_child(self, ref: str, base: str = "", seconds: float = 30, binary: bytes = b"godot", built: str = REF) -> tuple[int, dict, Path]:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        temp = Path(folder.name)
        for arm, sha in (("ref", built), ("base", BASE)):
            packed = temp / "gpu-single-binaries" / f"gpu-single-binary-{arm}"
            packed.mkdir(parents=True)
            (temp / arm).mkdir()
            (packed / "godot.x").write_bytes(binary)
            (packed / "build-provenance.txt").write_text(
                f"commit={sha}\nrun_id=7\nbinary=godot.x\nsha256={hashlib.sha256(b'godot').hexdigest()}\n", encoding="utf-8")
        env = {"GPU_SINGLE_KIND": "script", "GPU_SINGLE_NAME": "tests/runtime/x.gd", "GPU_SINGLE_MINUTES": "1", "GPU_SINGLE_REF_SHA": REF,
               "GPU_SINGLE_BASE_SHA": BASE if base else "", "RUNNER_TEMP": str(temp), "GITHUB_WORKSPACE": str(temp),
               "GITHUB_RUN_ID": "7", "GITHUB_STEP_SUMMARY": str(temp / "summary.md")}
        execute = gpu_single.execute
        with mock.patch.object(gpu_single, "command", lambda *args: [sys.executable, "-c", ref if args[4].name == "ref" else base]), \
                mock.patch.object(gpu_single, "execute", lambda *args: execute(*args[:4], seconds)), \
                mock.patch.object(gpu_single, "gpu_name", lambda: "RTX 3080, 1.0"), \
                mock.patch.dict(os.environ, dict.fromkeys(gpu_single.HIDDEN, "/private/scan")), mock.patch("builtins.print"):
            code = gpu_single.main(["run"], env)
        self.summary = (temp / "summary.md").read_text(encoding="utf-8")
        return code, json.loads((temp / "gpu-single" / "report.json").read_text(encoding="utf-8")), temp / "gpu-single"

    WRITE = "import os; open(os.environ['GODOTGS_OUTPUT_DIR'] + '/a.txt', 'w').write(repr([os.environ[n] for n in %r]))" % (gpu_single.HIDDEN,)

    def test_base_red_and_ref_green(self) -> None:
        code, report, out = self.run_child(self.WRITE, "print('SCRIPT ERROR: x')")
        self.assertEqual((code, report["ref"]["state"], report["base"]["state"]), (0, "PASS", "FAIL"))
        self.assertIn("base red, ref green", self.summary)
        self.assertIn(f"| ref | `{REF}` | PASS |", self.summary)
        self.assertIn(f"| base | `{BASE}` | FAIL |", self.summary)
        self.assertEqual((out / "ref" / "files" / "a.txt").read_text(encoding="utf-8"), "['', '', '']")

    def test_everything_else_is_not_green(self) -> None:
        for child, state in (("pass", "NOT_RUN"), ("import sys; sys.exit(3)", "FAIL"), (PARSE_ERROR, "NOT_RUN")):
            with self.subTest(child=child):
                code, report, _ = self.run_child(child)
                self.assertEqual((code, report["ref"]["state"]), (1, state))
        code, report, _ = self.run_child("import time; time.sleep(60)", seconds=1)
        self.assertEqual((code, report["ref"]["state"]), (1, "TIMEOUT"))
        with mock.patch.object(gpu_single, "LOG_BYTES_MAX", 10):
            _, report, _ = self.run_child("import time; print('x' * 99, flush=True); time.sleep(60)")
        self.assertEqual((report["ref"]["state"], report["ref"]["reason"]), ("TIMEOUT", "ended because of an endless log"))
        for wrong in ({"binary": b"another binary"}, {"built": BASE}):
            with self.subTest(wrong=wrong):
                code, report, _ = self.run_child(self.WRITE, **wrong)
                self.assertEqual((code, report["ref"]["state"]), (1, "NOT_RUN"))


if __name__ == "__main__":
    unittest.main()
