#!/usr/bin/env python3
"""The hosted build cache is written from master only, and its hit rate is visible.

Pull requests used to write 1.0-1.4 GB per push and pushed the entry of master out of the
10 GB limit, so four of ten runs compiled everything (2026-12-23). These checks hold the
shape that prevents it. They cannot see GitHub's eviction itself; the hit rate in the job
summary is what shows a cache that stopped working.
"""

from __future__ import annotations

import contextlib
import importlib.util
import io
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import yaml

ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github" / "workflows"
SCRIPT = ROOT / "tests" / "ci" / "hosted_build_cache.py"
spec = importlib.util.spec_from_file_location("hosted_build_cache", SCRIPT)
cache = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = cache
spec.loader.exec_module(cache)


def load(name: str) -> dict:
    return yaml.safe_load((WORKFLOWS / name).read_text(encoding="utf-8"))


def pull_request_writers(workflows: dict) -> list:
    """(workflow, job) of every step that writes an Actions cache where a pull request can start it.

    Any cache, not only this one: all entries share one 10 GB limit. The nightly release
    jobs keep caches of their own and are not affected.
    """
    found = []
    for name, workflow in workflows.items():
        if not {"pull_request", "pull_request_target", "merge_group"} & set(workflow.get("on", workflow.get(True))):
            continue
        for job, data in workflow["jobs"].items():
            for step in data.get("steps", []):
                uses = str(step.get("uses", ""))
                # setup-* actions save a cache of their own when `with: cache` is set.
                if uses.startswith(("actions/cache@", "actions/cache/save@")) or (
                        uses.startswith("actions/setup-") and "cache" in step.get("with", {})):
                    found.append((name, job))
    return found


class WorkflowShape(unittest.TestCase):
    def setUp(self) -> None:
        self.fill = load("build_cache.yml")
        self.qa = load("baseline_qa.yml")
        self.fill_steps = self.fill["jobs"]["fill"]["steps"]
        self.qa_steps = self.qa["jobs"]["cpu-tests"]["steps"]

    @staticmethod
    def step(steps: list, name: str) -> dict:
        found = [step for step in steps if step.get("name") == name]
        assert len(found) == 1, f"{name}: {len(found)} steps"
        return found[0]

    def test_only_the_master_job_writes_the_cache(self) -> None:
        workflows = {path.name: yaml.safe_load(path.read_text(encoding="utf-8")) for path in WORKFLOWS.glob("*.yml")}
        self.assertEqual(pull_request_writers(workflows), [])
        prefix = "${{ steps.cache_key.outputs.prefix }}"
        savers = [
            (name, job) for name, workflow in workflows.items() for job, data in workflow["jobs"].items()
            for step in data.get("steps", [])
            if str(step.get("uses", "")).startswith(("actions/cache@", "actions/cache/save@"))
            and str(step["with"]["key"]).startswith(prefix)
        ]
        self.assertEqual(savers, [("build_cache.yml", "fill")])
        triggers = self.fill.get("on", self.fill.get(True))
        self.assertEqual(set(triggers), {"push", "schedule", "workflow_dispatch"})
        self.assertEqual(triggers["push"]["branches"], ["master"])
        job = self.fill["jobs"]["fill"]
        self.assertEqual(job["if"], "github.ref == 'refs/heads/master'")
        self.assertEqual(job["runs-on"], "ubuntu-latest")
        self.assertEqual(self.fill["permissions"], {"contents": "read"})
        # The scan sees the shape it replaced, and the two others that write.
        for step in ({"uses": "actions/cache@v4", "with": {"path": ".scons_cache"}},
                     {"uses": "actions/cache/save@v4", "with": {"path": "x"}},
                     {"uses": "actions/setup-python@v5", "with": {"cache": "pip"}}):
            old = {"w.yml": {"on": {"pull_request": None}, "jobs": {"j": {"steps": [step]}}}}
            self.assertEqual(pull_request_writers(old), [("w.yml", "j")])

    def test_both_builds_are_the_same_build(self) -> None:
        self.assertEqual(self.fill["env"]["HOSTED_SCONS_ARGS"], self.qa["env"]["HOSTED_SCONS_ARGS"])
        for name in ("Install build and runtime dependencies", "Restore SCons build cache",
                     "Discard a cache that was not restored completely", "Build module-enabled Godot editor"):
            with self.subTest(step=name):
                self.assertEqual(self.step(self.fill_steps, name), self.step(self.qa_steps, name))
        name = "Resolve build cache key"
        self.assertEqual(self.step(self.fill_steps, name)["run"], self.step(self.qa_steps, name)["run"])
        # A pull request goes on without a key; the writer must not save under an empty one.
        self.assertIs(self.step(self.qa_steps, name)["continue-on-error"], True)
        self.assertNotIn("continue-on-error", self.step(self.fill_steps, name))
        self.assertNotIn("if", self.step(self.fill_steps, name))
        arguments = self.fill["env"]["HOSTED_SCONS_ARGS"].split()
        for flag in ("dev_build=yes", "tests=yes", "ccflags=-march=x86-64", "cache_path=.scons_cache"):
            self.assertIn(flag, arguments)
        self.assertFalse([flag for flag in arguments if flag.startswith("optimize=")], "cpu-tests keeps testing -O0")

    def test_a_missing_cache_never_stops_the_build(self) -> None:
        for steps in (self.fill_steps, self.qa_steps):
            restore = self.step(steps, "Restore SCons build cache")
            self.assertEqual(restore["uses"], "actions/cache/restore@v4")
            self.assertIs(restore["continue-on-error"], True)
            self.assertLessEqual(restore["timeout-minutes"], 5)
            self.assertEqual(restore["with"]["key"], "${{ steps.cache_key.outputs.prefix }}${{ github.sha }}")
            self.assertEqual(restore["with"]["restore-keys"], "${{ steps.cache_key.outputs.prefix }}")
            build = self.step(steps, "Build module-enabled Godot editor")
            self.assertNotIn("if", build)
            self.assertNotIn("continue-on-error", build)
            # `| tee` would otherwise turn a failed build green.
            self.assertTrue(build["run"].startswith("set -o pipefail\n"))
        self.assertIs(self.step(self.qa_steps, "Report build cache hit rate")["continue-on-error"], True)

    def test_a_partly_unpacked_cache_is_discarded_before_the_build(self) -> None:
        for steps in (self.fill_steps, self.qa_steps):
            names = [step.get("name") for step in steps]
            discard = "Discard a cache that was not restored completely"
            self.assertEqual(names.index(discard), names.index("Restore SCons build cache") + 1)
            self.assertLess(names.index(discard), names.index("Build module-enabled Godot editor"))
            step = self.step(steps, discard)
            self.assertNotIn("if", step)
            self.assertEqual(step["env"], {"MATCHED_KEY": "${{ steps.cache.outputs.cache-matched-key }}"})
            self.assertEqual(step["run"].strip(), 'if [ -z "$MATCHED_KEY" ]; then rm -rf .scons_cache; fi')

    def test_the_cache_is_refilled_for_every_change_that_a_pull_request_builds(self) -> None:
        """`paths:` here and `isCode` in baseline_qa.yml are two spellings of one list."""
        script = self.step(self.qa["jobs"]["changes"]["steps"], "Decide which lanes this event must run")["with"]["script"]
        body = script.split("const isCode = (p) => {", 1)[1].split("};", 1)[0]
        self.assertIn('if (p.endsWith(".md")) return false;', body)
        self.assertIn('if (!p.includes("/")) return p === "SConstruct" || p.endsWith(".py");', body)
        prefixes = re.findall(r'"([^"]+)"', body.split("return [", 1)[1])
        self.assertGreater(len(prefixes), 5)
        expected = {prefix + "**" if prefix.endswith("/") else prefix for prefix in prefixes}
        expected |= {"SConstruct", "*.py", "!**/*.md", ".github/workflows/build_cache.yml"}
        paths = self.fill.get("on", self.fill.get(True))["push"]["paths"]
        self.assertEqual(sorted(paths), sorted(expected))
        self.assertEqual(paths[-1], "!**/*.md", "the exclusion only works after what it excludes")

    def test_the_hit_rate_is_reported_after_every_build(self) -> None:
        for steps in (self.fill_steps, self.qa_steps):
            names = [step.get("name") for step in steps]
            self.assertEqual(names.index("Report build cache hit rate"), names.index("Build module-enabled Godot editor") + 1)
            report = self.step(steps, "Report build cache hit rate")
            self.assertNotIn("if", report)
            self.assertIn("report --log build.log --matched-key", report["run"])
            self.assertIn("steps.cache.outputs.cache-matched-key", report["run"])


class Report(unittest.TestCase):
    # Captured from the build log of run 51402584916 / 51403972041 (hosted cpu-tests).
    REUSED = "Retrieved `bin/obj/platform/linuxbsd/freedesktop_screensaver.linuxbsd.editor.dev.x86_64.o' from cache"
    COMPILED = "\x1b[34mCompiling \x1b[1mtests/test_main.cpp\x1b[22;23;24;29m ...\x1b[0m"
    OTHER = "\x1b[34mGenerating \x1b[1mservers/rendering/renderer_rd/shaders/blit.glsl.gen.h\x1b[22;23;24;29m ...\x1b[0m"

    def run_report(self, log: str, key: str) -> tuple:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "build.log"
            if log is not None:
                path.write_text(log, encoding="utf-8")
            summary, output = Path(tmp) / "summary", Path(tmp) / "output"
            stream = io.StringIO()
            with mock.patch.dict(os.environ, {"GITHUB_STEP_SUMMARY": str(summary), "GITHUB_OUTPUT": str(output)}), \
                    contextlib.redirect_stdout(stream):
                self.assertEqual(cache.main(["report", "--log", str(path), "--matched-key", key]), 0)
            return stream.getvalue(), summary.read_text(encoding="utf-8"), output.read_text(encoding="utf-8")

    def log(self, reused: int, compiled: int) -> str:
        return "\n".join([self.OTHER] + [self.REUSED] * reused + [self.COMPILED] * compiled) + "\n"

    def test_a_good_cache(self) -> None:
        out, summary, output = self.run_report(self.log(95, 5), "key-1")
        self.assertIn("Hit rate: **95%** (95 of 100 objects reused, 5 compiled)", summary)
        self.assertIn("`key-1`", summary)
        self.assertNotIn("::warning", out)
        self.assertEqual(output, "save=false\n")

    def test_an_ineffective_cache_warns(self) -> None:
        for label, log, key, text, save in (
            ("no entry", self.log(0, 100), "", "no entry found, 100 files compiled", "true"),
            ("entry that does not fit", self.log(10, 90), "key-1", "only 10% reused", "true"),
            ("no object in the log", self.OTHER, "key-1", "hit rate not measured", "false"),
            ("no log", None, "key-1", "hit rate not measured", "false"),
        ):
            with self.subTest(label):
                out, summary, output = self.run_report(log, key)
                self.assertIn(f"::warning title=Build cache::Build cache: {text}", out)
                self.assertEqual(output, f"save={save}\n")
                self.assertIn("### Build cache", summary)

    def test_the_key_follows_image_compiler_scons_flags_and_thirdparty(self) -> None:
        base = ("ubuntu26", "15.2.0", "4.8.1", "dev_build=yes tests=yes", "a" * 40)
        prefix = cache.key_prefix(*base)
        self.assertRegex(prefix, r"^gs-hosted-editor-ubuntu26-gcc15\.2\.0-scons4\.8\.1-[0-9a-f]{10}-$")
        for index, value in enumerate(("ubuntu28", "16.1.0", "4.9.0", "dev_build=yes tests=no", "b" * 40)):
            changed = list(base)
            changed[index] = value
            self.assertNotEqual(cache.key_prefix(*changed), prefix)
            self.assertFalse(cache.key_prefix(*changed).startswith(prefix))


    def test_the_key_command_reads_the_thirdparty_tree_of_the_checkout(self) -> None:
        """SCons does not see a change of a header under thirdparty/ (CPPEXTPATH)."""
        def prefix(tree: str) -> str:
            answers = {"g++": "15.2.0\n", "scons": "SCons by X\n\tSCons: v4.8.1.055b01, ...\n", "git": tree + "\n"}
            calls = []

            def run(command, **_kwargs):
                calls.append(command)
                return subprocess.CompletedProcess(command, 0, answers[command[0]], "")

            with tempfile.TemporaryDirectory() as tmp:
                output = Path(tmp) / "output"
                env = {"GITHUB_OUTPUT": str(output), "HOSTED_SCONS_ARGS": "tests=yes", "ImageOS": "ubuntu26"}
                with mock.patch.dict(os.environ, env), mock.patch.object(cache.subprocess, "run", run), \
                        contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(cache.main(["key"]), 0)
                self.assertIn(["git", "rev-parse", "HEAD:thirdparty"], calls)
                return output.read_text(encoding="utf-8")

        self.assertRegex(prefix("a" * 40), r"^prefix=gs-hosted-editor-ubuntu26-gcc15\.2\.0-scons4\.8\.1-[0-9a-f]{10}-\n$")
        self.assertNotEqual(prefix("a" * 40), prefix("b" * 40))
        with self.assertRaises(SystemExit):
            prefix("fatal: not a tree")

    def test_every_include_path_scons_does_not_sign_is_in_the_key(self) -> None:
        """A CPPEXTPATH outside thirdparty/ would bring stale objects back unnoticed."""
        known = {'env["pix_path"] + "/Include"', '"/usr/include/recastnavigation"'}  # Windows; a system header
        listed = subprocess.run(["git", "ls-files", "*SCsub", "SConstruct", "*detect.py"], cwd=ROOT,
                                capture_output=True, text=True, check=True).stdout.split()
        paths = []
        for name in listed:
            text = (ROOT / name).read_text(encoding="utf-8", errors="replace")
            paths += [" ".join(m.split()) for m in re.findall(r"CPPEXTPATH\s*=\s*\[(.*?)\]\s*[,)]", text, re.S)]
        self.assertGreater(len(paths), 50, "the scan is stale")
        self.assertEqual([path for path in paths if "thirdparty" not in path and path not in known], [])


class Prune(unittest.TestCase):
    def make(self, root: Path, names: list) -> list:
        paths = []
        for name in names:
            path = root / name[:2] / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(name)
            paths.append(path)
        (root / "config").write_text("{}")
        return paths

    def test_only_objects_the_build_did_not_touch_are_removed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            paths = self.make(root, ["aa01", "ab02", "ac03", "ad04"])
            self.assertEqual(cache.mark(root), 4)
            for path in paths[:3]:
                os.utime(path, None)  # what SCons does when it reuses an object
            new = self.make(root, ["ae05"])[0]
            self.assertEqual(cache.prune(root), (4, 1))
            self.assertFalse(paths[3].exists())
            self.assertTrue(all(path.exists() for path in paths[:3] + [new, root / "config"]))

    def test_nothing_is_removed_when_the_marks_are_implausible(self) -> None:
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()) as out:
            root = Path(tmp)
            paths = self.make(root, ["aa01", "ab02", "ac03"])
            cache.mark(root)
            self.assertEqual(cache.prune(root), (3, 0))
            self.assertTrue(all(path.exists() for path in paths))
        self.assertIn("::warning::", out.getvalue())


if __name__ == "__main__":
    unittest.main()
