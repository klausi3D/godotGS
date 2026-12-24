#!/usr/bin/env python3
"""Every cached SCons build in CI notices a change under thirdparty/.

SConstruct passes the third-party include directories as CPPEXTPATH, which SCons neither
scans nor signs. After a change of a header there, a build with a `cache_path` would reuse
the old object. The workflows therefore pass the git tree of thirdparty/ as an unused define,
`cppdefines="GS_THIRDPARTY_TREE=$tree"`, which is part of every compile command (checked
2026-12-24 with a dry run: 3033 of 3033 visible commands, C, C++ and thirdparty included).

Limit: this reads the workflows, it does not run SCons.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github" / "workflows"
DEFINE = 'cppdefines="GS_THIRDPARTY_TREE=$tree"'
BASH_TREE = 'tree="$(git rev-parse HEAD:thirdparty)"'
#: `scons` or `python -m SCons` as a command with arguments, not `apt-get install scons`.
_COMMAND = re.compile(r"^(?:scons|python -m SCons) +(?!--version)(\S.*)$")


#: The same in a step of its own before the build. The assignment comes first, so that a
#: failing git ends the step instead of exporting an empty value.
EXPORT_STEP = BASH_TREE + '\necho "tree=$tree" >> "$GITHUB_ENV"'


def builds(workflow: dict) -> list:
    """(job, step name, whole script, command) of every SCons build.

    A step that exports the tree for the job counts as the first lines of the later scripts.
    """
    found = []
    for job, data in workflow["jobs"].items():
        exported = ""
        for step in data.get("steps", []):
            script = str(step.get("run", ""))
            if script.strip() == EXPORT_STEP and "if" not in step and "continue-on-error" not in step:
                exported = EXPORT_STEP + "\n"
                continue
            joined = exported + re.sub(r" *\\\n\s*", " ", script)
            for line in joined.splitlines():
                if _COMMAND.match(line.strip()):
                    found.append((job, step.get("name"), joined, line.strip()))
    return found


def violation(script: str, command: str) -> str:
    """Why the build may reuse a stale object, or ''."""
    if "@args" in command:  # PowerShell passes an array
        listed = script.split("$args = @(", 1)[-1].split("\n)", 1)[0]
        if '"cppdefines=GS_THIRDPARTY_TREE=$tree"' not in listed:
            return "the argument list lacks the define"
        if not re.search(r"\$tree = git rev-parse HEAD:thirdparty\b[^\n]*\nif \(\$LASTEXITCODE -ne 0 -or -not \$tree\) \{ throw", script):
            return "the tree is not read, or a failure is not fatal"
        return ""
    if DEFINE not in command:
        return "the command lacks the define"
    before = script[: script.index(command)]
    # An assignment of its own: `bash -e` ends the step if git fails.
    if not re.search(rf"^{re.escape(BASH_TREE)}(?:\s|$)", before, re.MULTILINE):
        return "the tree is not read before the build"
    return ""


class CacheSignature(unittest.TestCase):
    def test_every_cached_build_passes_the_state_of_thirdparty(self) -> None:
        count = 0
        for path in sorted(WORKFLOWS.glob("*.yml")):
            text = path.read_text(encoding="utf-8")
            for job, step, script, command in builds(yaml.safe_load(text)):
                count += 1
                with self.subTest(workflow=path.name, job=job, step=step, command=command[:60]):
                    self.assertIn("cache_path=", text)
                    self.assertEqual(violation(script, command), "")
        self.assertGreaterEqual(count, 14, "the scan misses builds")
        cached = {path.name for path in WORKFLOWS.glob("*.yml") if "cache_path=" in "\n".join(
            line for line in path.read_text(encoding="utf-8").splitlines() if not line.strip().startswith("#"))}
        building = {path.name for path in WORKFLOWS.glob("*.yml") if builds(yaml.safe_load(path.read_text(encoding="utf-8")))}
        self.assertEqual(cached, building, "a workflow uses an object cache in a way this scan does not see")

    def test_each_violation_is_seen(self) -> None:
        good = f"{BASH_TREE}\nscons a=b {DEFINE} -j4\n"
        for script, expected in (
            (good, ""),
            ("scons a=b -j4\n", "the command lacks the define"),
            (f"scons a=b {DEFINE}\n", "the tree is not read before the build"),
            (f"scons a=b {DEFINE}\n{BASH_TREE}\n", "the tree is not read before the build"),
            (f"# {BASH_TREE}\nscons a=b {DEFINE}\n", "the tree is not read before the build"),
            ('$args = @(\n"a=b"\n)\npython -m SCons @args\n', "the argument list lacks the define"),
            ('$args = @(\n"cppdefines=GS_THIRDPARTY_TREE=$tree"\n)\npython -m SCons @args\n',
             "the tree is not read, or a failure is not fatal"),
        ):
            with self.subTest(script=script):
                found = builds({"jobs": {"j": {"steps": [{"run": script}]}}})
                self.assertEqual(len(found), 1)
                self.assertEqual(violation(found[0][2], found[0][3]), expected)

    def test_the_tree_may_come_from_an_earlier_step_that_always_runs(self) -> None:
        build = {"run": f"scons a=b {DEFINE}\n"}
        for steps, expected in (
            ([{"run": EXPORT_STEP + "\n"}, build], ""),
            ([build, {"run": EXPORT_STEP + "\n"}], "the tree is not read before the build"),
            ([{"run": EXPORT_STEP + "\n", "if": "always()"}, build], "the tree is not read before the build"),
            ([{"run": 'echo "tree=$(git rev-parse HEAD:thirdparty)" >> "$GITHUB_ENV"'}, build],
             "the tree is not read before the build"),
        ):
            with self.subTest(steps=steps):
                found = builds({"jobs": {"j": {"steps": steps}}})
                self.assertEqual([violation(item[2], item[3]) for item in found], [expected])

    def test_scons_still_takes_the_option(self) -> None:
        text = (ROOT / "SConstruct").read_text(encoding="utf-8")
        self.assertIn('opts.Add("cppdefines"', text)
        self.assertIn('env.Append(CPPDEFINES=env.get("cppdefines", "").split())', text)


if __name__ == "__main__":
    unittest.main()
