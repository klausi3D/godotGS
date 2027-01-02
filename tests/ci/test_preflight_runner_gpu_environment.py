#!/usr/bin/env python3
"""Every GPU job disables the third-party Vulkan layers AND proves it (#875).

`tests/ci/preflight_runner_gpu_environment.py` is the preflight. This is the guard
that makes it reach the jobs that need it, and that keeps the two halves of the
fix from drifting apart.

Why a guard and not a checklist
-------------------------------
The fix has two halves and each is useless alone:

* the **disable** -- `VK_LOADER_LAYERS_DISABLE` / `VK_LOADER_LAYERS_ENABLE`
  exported by the job. On its own it is unfalsifiable: a value the loader does
  not understand is ignored in silence and the job stays green.
* the **preflight** -- which reads the layer chain the loader actually built and
  fails on anything that is not the GPU driver's own.

A job with the variables but no preflight has a fix nobody can check. A job with
the preflight but no variables goes red. Both halves, in every GPU job, or the
gate means nothing -- so this guard checks both, in a job set it **derives**.

Deriving the job set
--------------------
The GPU pool is `runs-on:` label routing, not a list written here: every
self-hosted job in `.github/workflows/` -- **both** the `*.yml` and `*.yaml`
suffixes GitHub reads -- carrying the `gpu` label. The suffix set and the
self-hosted classification are both reused wholesale from
`tests/ci/test_release_builds_runner_trust.py`, which already models label
routing properly (a job reaches the persistent runner through its custom labels
whether or not it spells out `self-hosted`) and fails closed on any `runs-on:`
form it cannot read. #825 is the precedent for why: the previous list of
self-hosted jobs was hand-written prose, and it was already stale by the time
anyone read it.

An empty derived set is a failure, not a pass. "The sweep found no GPU jobs" and
"there are no GPU jobs" must never produce the same result.

Ordering
--------
The preflight has to run **before** the build and before anything touching the
GPU; a preflight at the end of a job reports on an environment whose damage is
already in the artifacts. So the guard requires the preflight's invocation to
precede the job's first `SCons` invocation, and requires that a `SCons`
invocation exist -- an ordering assertion with nothing to order against would
pass for the wrong reason.

Run directly (``python tests/ci/test_preflight_runner_gpu_environment.py``) or via
``python tests/ci/run_module_tests.py --guard-only``.
"""

from __future__ import annotations

import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Dict, List, NamedTuple, Optional, Tuple
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW_DIR = ROOT / ".github" / "workflows"
README = WORKFLOW_DIR / "README.md"
FIXTURES = Path(__file__).resolve().parent / "fixtures"

sys.path.insert(0, str(Path(__file__).resolve().parent))

import preflight_runner_gpu_environment as preflight  # noqa: E402
import test_release_builds_runner_trust as trust  # noqa: E402

#: The label that marks the GPU pool inside the self-hosted runner inventory.
GPU_LABEL = "gpu"

#: Relative path of the preflight, as it appears in a workflow `run:`.
PREFLIGHT_SCRIPT = "tests/ci/preflight_runner_gpu_environment.py"

#: The build invocation the preflight must precede. Spelled with the `python -m`
#: prefix on purpose: a bare `SCons` also matches the words `SConstruct` and
#: `SCsub` in every one of these jobs' fork-guard comments, which put the
#: "build" at the top of the job and made the old substring assertion fail on
#: prose.
BUILD_MARKER = "python -m SCons"

# A GPU job's ORDERING ANCHOR: the first step that puts work on the GPU, which
# the preflight must precede.
#
# For a job that builds, that is its SCons invocation, and BUILD_MARKER finds it
# with no help. But the contract this guard enforces is stated more broadly than
# that -- "must precede the build and every GPU step" -- and a job can put work
# on the GPU without building: `export_smoke_windows` (#825) consumes artifacts
# from other jobs, then exports a project and RUNS the exported binary. Anchoring
# only on SCons made the guard NARROWER than the contract it claims to enforce,
# and it raised "no executed 'python -m SCons' step" on a job that is perfectly
# well-formed.
#
# Such a job DECLARES its anchor here. This is deliberately a declaration and not
# an inference: a workflow cannot tell you which arbitrary script or action
# touches Vulkan, so guessing would be the fail-OPEN half of the trade. A GPU job
# with neither a build nor an entry here is a FAILURE -- an ordering assertion
# with nothing to order against passes for the wrong reason, which is exactly the
# shape this guard exists to prevent.
GPU_WORK_ANCHORS: Dict[Tuple[str, str], str] = {
    ("gs_combined_1.yml", "gs-combined-1-gpu"): "tests/runtime/run_runtime_validation.py",
    ("gs_game_1.yml", "gs-game-1-gpu"): "tests/runtime/gs_game_1_lane.py",
    ("gs_room_1.yml", "gs-room-1-gpu"): "tests/runtime/gs_room_1.py",
    ("gpu_single.yml", "gpu-single"): "tests/ci/gpu_single.py",
    # Runs the exported binary (a live RenderingDevice and a window read-back).
    ("release_builds.yml", "export_smoke_windows"): "tests/runtime/run_export_smoke.py",
    ("release_builds.yml", "export_smoke_linux"): "tests/runtime/run_export_smoke.py",
    # The job below tests a binary its workflow's `build-linux-editor` job
    # compiled (a job WITHOUT the `gpu` label) and downloaded as an artifact, so
    # it has no SCons step. The anchor is the job's first step that launches
    # that binary. (baseline_qa.yml `gpu-tests` builds in-job since the CI diet,
    # 2026-11-07, so its SCons step is the anchor and it needs no entry here.)
    ("gaussian_production_gates.yml", "openworld-proof-evidence"): (
        "tests/runtime/prepare_synthetic_assets.py"
    ),
    ("release_ci_runtime.yml", "runtime-release-ci"): "tests/runtime/run_runtime_validation.py",
    # BV-06a: every measuring/generating/probing step is a subcommand of this
    # lane helper; the binary is launched only through it (build-info,
    # generate, probe) and vulkaninfo runs through it too. Its first invocation
    # is the disk preflight, which precedes all of them, so anchoring on it is
    # at least as strict as anchoring on the first binary launch.
    ("beyond_vram_flythrough.yml", "flythrough"): "tests/runtime/flythrough/dispatch_lane.py",
    # BV-06b: the prime job launches the binary only through the same helper
    # (build-info, then prime-cache, which runs the generator), after the preflight.
    ("beyond_vram_flythrough.yml", "prime-world-cache"): "tests/runtime/flythrough/dispatch_lane.py",
    # D2-5 uses the same producer handoff for T0 and the two Tier A tree builds.
    ("beyond_vram_flythrough.yml", "prime-auto-tree"): "tests/runtime/flythrough/dispatch_lane.py",
    ("beyond_vram_flythrough.yml", "shared-layers-t0"): "tests/runtime/flythrough/dispatch_lane.py",
    # Real-scan jobs need the GPU label because only that runner has GS_TESTDATA.
    ("beyond_vram_flythrough.yml", "real-scan-identity"): "tests/runtime/flythrough/dispatch_lane.py",
    ("beyond_vram_flythrough.yml", "codec-probe"): "tests/runtime/flythrough/run_codec_probe.py",
}

# These expressions deliberately recognize commands, not text. A path in a step
# name, `if:` expression, comment, or `echo` is not execution (#918). The guard
# fails closed on a future shell wrapper it does not understand: teaching this
# parser the new command shape must be part of the workflow change.
_PYTHON_COMMAND = r"(?:python(?:3(?:\.exe)?|\.exe)?|py(?:\.exe)?(?:\s+-3)?)"
_SAFE_COMMAND_TOKEN = r"[A-Za-z0-9_./:\\=-]+"
# An argument of a declared GPU-work anchor only (see _anchor_command): a safe
# token that may also contain commas, or one double-quoted string.
_ANCHOR_ARGUMENT_TOKEN = r'(?:[A-Za-z0-9_./:\\=,-]+|"[^"]*")'
_PREFLIGHT_COMMAND = re.compile(
    rf"^(?:&\s*)?{_PYTHON_COMMAND}\s+"
    rf"[\"']?{re.escape(PREFLIGHT_SCRIPT)}[\"']?[ \t]*$",
    re.IGNORECASE,
)
# The one quoted argument with a variable that a build may carry, spelled exactly so
# (tests/agentic/test_scons_cache_signature.py demands it in every cached build).
_BUILD_DEFINE = re.escape('cppdefines="GS_THIRDPARTY_TREE=$tree"')
_BUILD_COMMAND = re.compile(
    rf"^(?:&\s*)?{_PYTHON_COMMAND}\s+-m\s+SCons(?:[ \t]+{_BUILD_DEFINE})?"
    rf"(?:[ \t]+{_SAFE_COMMAND_TOKEN})*(?:[ \t]+`)?[ \t]*$",
    re.IGNORECASE,
)
_COMMAND_CONTINUATION = re.compile(
    rf"^[ \t]+{_SAFE_COMMAND_TOKEN}(?:[ \t]+{_SAFE_COMMAND_TOKEN})*"
    rf"(?:[ \t]+`)?[ \t]*$"
)
_STATUS_CHECK_FUNCTION = re.compile(
    r"\b(?:always|cancelled|failure|success)\s*\(", re.IGNORECASE
)

# GitHub's built-in shell keywords. Each one is documented to propagate a
# nonzero exit status: `bash`/`sh` run with `-e`, `pwsh`/`powershell` set
# `$ErrorActionPreference` and re-exit `$LASTEXITCODE`, `cmd` re-exits
# `!ERRORLEVEL!`, and `python` exits on an uncaught exception. A CUSTOM shell
# string is a template GitHub substitutes the script path into -- e.g.
# `pwsh -command "& '{0}'; exit 0"` -- and it can discard the preflight's exit
# status entirely, outside the `run:` scalar this guard models. There is no
# sound way to decide an arbitrary template's status semantics by inspection,
# so an unmodelled shell fails closed and teaching this guard the new shape
# must be part of the workflow change (#932 review).
_MODELLED_SHELLS = frozenset(
    {"bash", "sh", "pwsh", "powershell", "cmd", "python"}
)

_JOB_DEFAULTS_KEY = re.compile(r"^    defaults:\s*$")
_JOB_DEFAULTS_RUN_KEY = re.compile(r"^      run:\s*$")
_JOB_DEFAULTS_SHELL = re.compile(r"^        shell:\s*(.*?)\s*$")

README_SECTION_HEADING = "## Self-hosted GPU runner environment"

_JOB_ENV_KEY = re.compile(r"^    env:\s*$")
_JOB_ENV_ENTRY = re.compile(r"^      ([A-Za-z_][A-Za-z0-9_]*):\s*(.*?)\s*$")


class WorkflowContractError(AssertionError):
    """A workflow shape this guard refuses to interpret."""


class WorkflowStep(NamedTuple):
    """The step fields the GPU-environment contract reasons about."""

    index: int
    name: str
    condition: Optional[str]
    continue_on_error: Optional[str]
    run: str
    #: The step's own `shell:`, or None when it inherits the job default.
    #: Kept rather than discarded because a custom shell template can convert
    #: the preflight's nonzero exit into success outside the parsed `run`
    #: scalar, which no amount of command-text modelling can see (#932 review).
    shell: Optional[str] = None


# --------------------------------------------------------------------------
# Derivation
# --------------------------------------------------------------------------


def workflow_paths() -> List[Path]:
    """Delegated, never re-globbed here.

    This used to be `WORKFLOW_DIR.glob("*.yml")`, which silently excluded
    GitHub's other valid suffix: a self-hosted GPU job in an `x.yaml` workflow
    was outside every assertion below, so the guard stayed green while that job
    ran its GPU measurements with the third-party layers still in the chain
    (#878 review).

    The reused runner-trust helper already scanned both suffixes, so the two
    derivations disagreed about what "the workflows" are while claiming to share
    a classification. Both now read `trust.WORKFLOW_SUFFIX_GLOBS` through
    `trust.workflow_paths()`. Adding `"*.yaml"` here instead would have fixed
    this instance and left the second literal in place to drift again -- the
    same hand-written-list failure the reuse was meant to avoid.
    """
    return trust.workflow_paths()


def job_spans(lines: List[str]) -> Dict[str, Tuple[int, int]]:
    """Job name -> [start, end) line indices of its block.

    Mirrors `test_release_builds_runner_trust.parse_jobs`'s scoping rules: only
    the block under a column-0 `jobs:` counts, so the two-space keys under `on:`
    are never mistaken for jobs.
    """
    spans: Dict[str, Tuple[int, int]] = {}
    in_jobs = False
    current: Optional[str] = None
    start = 0
    for index, line in enumerate(lines):
        if line.rstrip() == "jobs:":
            in_jobs = True
            continue
        if in_jobs and line.strip() and not line.startswith(" "):
            if current is not None:
                spans[current] = (start, index)
                current = None
            in_jobs = False
            continue
        if not in_jobs:
            continue
        match = trust.JOB_KEY.match(line)
        if match:
            if current is not None:
                spans[current] = (start, index)
            current = match.group(1)
            start = index
    if current is not None:
        spans[current] = (start, len(lines))
    return spans


def gpu_jobs() -> Dict[Tuple[str, str], List[str]]:
    """(workflow file name, job name) -> the job's lines, for every GPU-pool job.

    Self-hosted classification is `test_release_builds_runner_trust`'s, so a job
    that reaches the persistent runner without spelling out `self-hosted` is
    still seen, and any unmodelled `runs-on:` raises instead of dropping out.
    """
    policy = trust.runner_label_policy()
    found: Dict[Tuple[str, str], List[str]] = {}
    for path in workflow_paths():
        lines = path.read_text(encoding="utf-8").splitlines()
        jobs = trust.parse_jobs(lines)
        spans = job_spans(lines)
        for name, data in jobs.items():
            labels = {str(label).lower() for label in data["runs_on"]}
            if trust.classify_runner(data["runs_on"], name, policy) != "self-hosted":
                continue
            if GPU_LABEL not in labels:
                continue
            if name not in spans:
                raise WorkflowContractError(
                    f"{path.name}: job {name!r} was parsed but its block could not be "
                    "located; the two parsers disagree, so nothing about it can be checked."
                )
            start, end = spans[name]
            found[(path.name, name)] = lines[start:end]
    return found


def job_level_env(job_lines: List[str]) -> Dict[str, str]:
    """The job's own `env:` mapping (4-space key, 6-space entries).

    Step-level `env:` blocks sit deeper (6 or 8 spaces depending on the file's
    step indentation) and are deliberately not collected: a variable set on one
    step does not protect the rest of the job.
    """
    env: Dict[str, str] = {}
    index = 0
    while index < len(job_lines):
        if _JOB_ENV_KEY.match(job_lines[index]):
            index += 1
            while index < len(job_lines):
                line = job_lines[index]
                if not line.strip() or line.strip().startswith("#"):
                    index += 1
                    continue
                entry = _JOB_ENV_ENTRY.match(line)
                if not entry:
                    break
                env[entry.group(1)] = entry.group(2).strip().strip("\"'")
                index += 1
            continue
        index += 1
    return env


#: A job's own `timeout-minutes:`, at the job's key depth (4 spaces). A
#: step-level `timeout-minutes:` sits deeper and bounds one step, not the job,
#: so matching it here would read a bound the runner never applies to the job.
_JOB_TIMEOUT = re.compile(r"^    timeout-minutes:\s*([0-9]+)\s*(?:#.*)?$")

#: GitHub's documented default when a job declares no `timeout-minutes:`.
#: A job without one is not unbounded and is not excluded from the minimum --
#: it genuinely gets this, and dropping it from the derivation would let a new
#: GPU job silently sit outside every timeout-relative bound.
DEFAULT_JOB_TIMEOUT_MINUTES = 360


def job_timeout_minutes(job_lines: List[str]) -> Tuple[int, bool]:
    """`(the job's timeout in minutes, whether it declared one)`.

    The two are separate answers so a caller can tell "this job is bounded at 60"
    from "nothing was found and 360 is GitHub's default", and so a derivation
    that silently found *no* explicit timeout anywhere -- the shape a broken
    parser produces -- is detectable rather than passing as a comfortable 360.
    """
    for line in job_lines:
        if line.lstrip().startswith("#"):
            continue
        match = _JOB_TIMEOUT.match(line)
        if match:
            return int(match.group(1)), True
    return DEFAULT_JOB_TIMEOUT_MINUTES, False


def shortest_gpu_job_timeout_minutes() -> Tuple[int, Tuple[str, str], int]:
    """`(shortest timeout, the job that sets it, how many declared one)`.

    Derived, never restated. Any bound expressed as a fraction of "the job
    timeout" has to be measured against the *shortest* one in the pool, because
    that is the first job the bound can overrun -- and a constant written into a
    test goes stale the moment a job with a tighter budget joins the pool, which
    is exactly what happened when `baseline_qa.yml`'s 60-minute `gpu-harness`
    landed under an assertion still claiming 120 (#882 review).
    """
    jobs = gpu_jobs()
    if not jobs:
        raise WorkflowContractError(
            "No GPU job was derived, so there is no shortest timeout to bound "
            "anything against. This must fail rather than return a default."
        )
    declared = 0
    shortest: Optional[Tuple[int, Tuple[str, str]]] = None
    for key, lines in sorted(jobs.items()):
        minutes, explicit = job_timeout_minutes(lines)
        declared += int(explicit)
        if shortest is None or minutes < shortest[0]:
            shortest = (minutes, key)
    assert shortest is not None
    return shortest[0], shortest[1], declared

def _indent(line: str) -> int:
    return len(line) - len(line.lstrip(" "))


def _scalar_value(lines: List[str], index: int, property_indent: int, raw: str) -> str:
    """Read the small YAML scalar subset used by workflow step fields.

    This is not a general YAML parser. It is a fail-closed structural reader for
    `name`, `if`, and `run` under an actual `steps:` sequence. Both inline values
    and literal/folded blocks are supported; aliases, flow mappings, and other
    shapes are rejected instead of being guessed at.
    """
    value = raw.strip()
    if value not in {"|", "|-", "|+", ">", ">-", ">+"}:
        if len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'":
            return value[1:-1]
        return value

    continuation: List[str] = []
    cursor = index + 1
    while cursor < len(lines):
        line = lines[cursor]
        if line.strip() and _indent(line) <= property_indent:
            break
        continuation.append(line)
        cursor += 1
    nonempty_indents = [_indent(line) for line in continuation if line.strip()]
    if not nonempty_indents:
        return ""
    content_indent = min(nonempty_indents)
    pieces = [line[content_indent:] if line.strip() else "" for line in continuation]
    separator = " " if value.startswith(">") else "\n"
    return separator.join(pieces)


def workflow_steps(job_lines: List[str]) -> List[WorkflowStep]:
    """Structurally read actual steps from one already-scoped workflow job."""
    first_content = next(
        (line for line in job_lines if line.strip() and not line.lstrip().startswith("#")),
        None,
    )
    if first_content is None:
        raise WorkflowContractError("empty job block")
    job_indent = _indent(first_content)
    steps_keys = [
        index
        for index, line in enumerate(job_lines)
        if _indent(line) == job_indent + 2 and line.strip() == "steps:"
    ]
    if len(steps_keys) != 1:
        raise WorkflowContractError(
            f"expected exactly one job-level steps: key, found {len(steps_keys)}"
        )

    steps_key = steps_keys[0]
    first_item = next(
        (
            index
            for index in range(steps_key + 1, len(job_lines))
            if job_lines[index].strip()
            and not job_lines[index].lstrip().startswith("#")
        ),
        None,
    )
    if first_item is None or not job_lines[first_item].lstrip().startswith("- "):
        raise WorkflowContractError("steps: does not contain a readable sequence")
    step_indent = _indent(job_lines[first_item])
    if step_indent not in {job_indent + 2, job_indent + 4}:
        raise WorkflowContractError(
            f"unsupported step indentation {step_indent}; job starts at {job_indent}"
        )

    starts: List[int] = []
    for index in range(first_item, len(job_lines)):
        line = job_lines[index]
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        indent = _indent(line)
        if indent == step_indent and line.lstrip().startswith("- "):
            starts.append(index)
            continue
        if indent <= job_indent + 2:
            break
    if not starts:
        raise WorkflowContractError("steps: sequence is empty")

    parsed: List[WorkflowStep] = []
    for step_number, start in enumerate(starts):
        end = starts[step_number + 1] if step_number + 1 < len(starts) else len(job_lines)
        properties: Dict[str, str] = {}
        property_lines: List[Tuple[int, int, str]] = []
        initial = job_lines[start].lstrip()[2:]
        property_lines.append((start, step_indent, initial))
        for index in range(start + 1, end):
            line = job_lines[index]
            if (
                _indent(line) == step_indent + 2
                and line.strip()
                and not line.lstrip().startswith("#")
            ):
                property_lines.append((index, step_indent + 2, line.strip()))

        for index, property_indent, text in property_lines:
            if ":" not in text:
                raise WorkflowContractError(f"unreadable step field: {text!r}")
            key, raw = text.split(":", 1)
            if key not in {"name", "if", "continue-on-error", "run", "shell"}:
                continue
            if key in properties:
                raise WorkflowContractError(f"duplicate {key!r} field in workflow step")
            properties[key] = _scalar_value(job_lines, index, property_indent, raw)

        parsed.append(
            WorkflowStep(
                index=step_number,
                name=properties.get("name", ""),
                condition=properties.get("if"),
                continue_on_error=properties.get("continue-on-error"),
                run=properties.get("run", ""),
                shell=properties.get("shell"),
            )
        )
    return parsed


def job_default_shell(job_lines: List[str]) -> Optional[str]:
    """The job's `defaults: run: shell:` value, or None when unset.

    A job default reaches every step that does not override it, so a custom
    template here swallows the preflight's exit status just as a step-level one
    does. Reading only step-level `shell:` would leave that route open.
    """
    index = 0
    while index < len(job_lines):
        if not _JOB_DEFAULTS_KEY.match(job_lines[index]):
            index += 1
            continue
        index += 1
        while index < len(job_lines):
            line = job_lines[index]
            if not line.strip() or line.strip().startswith("#"):
                index += 1
                continue
            if _JOB_DEFAULTS_RUN_KEY.match(line):
                index += 1
                while index < len(job_lines):
                    inner = job_lines[index]
                    if not inner.strip() or inner.strip().startswith("#"):
                        index += 1
                        continue
                    shell_match = _JOB_DEFAULTS_SHELL.match(inner)
                    if shell_match:
                        return shell_match.group(1)
                    if _indent(inner) <= 6:
                        break
                    index += 1
                break
            if _indent(line) <= 4:
                break
            index += 1
        break
    return None


def _assert_modelled_shell(step: WorkflowStep, default_shell: Optional[str], role: str) -> None:
    """Fail closed unless the step's effective shell propagates a failure.

    The exit status of the modelled `run:` command only reaches the job when the
    shell it runs under passes it on. GitHub's built-in keywords all do; an
    arbitrary custom template need not, and `pwsh -command "& '{0}'; exit 0"`
    demonstrably does not. Since the bypass lives outside the `run:` scalar,
    command modelling cannot see it -- so the shell is checked directly.
    """
    effective = step.shell if step.shell is not None else default_shell
    if effective is None:
        return
    normalized = effective.strip().strip("\"'").lower()
    if normalized not in _MODELLED_SHELLS:
        raise WorkflowContractError(
            f"{role} runs under an unmodelled shell {effective!r}; a custom shell "
            "template can discard the command's exit status. Use one of "
            f"{sorted(_MODELLED_SHELLS)} or teach this guard the new shape."
        )


def command_steps(
    steps: List[WorkflowStep], command: re.Pattern[str], marker: str
) -> List[WorkflowStep]:
    """Steps with a modelled top-level command, rejecting textual containers.

    A modelled block is deliberately tiny: blank/comment lines, one column-zero
    invocation, and optional indented PowerShell continuation lines. This makes
    unreachable branches, functions, scriptblocks, here-strings, heredocs and
    every other wrapper fail closed without trying to become a shell parser.
    """
    matched: List[WorkflowStep] = []
    for step in steps:
        if marker.lower() not in step.run.lower():
            continue
        lines = step.run.splitlines()
        command_lines = [index for index, line in enumerate(lines) if command.fullmatch(line)]
        if not command_lines:
            continue
        if len(command_lines) != 1:
            raise WorkflowContractError(
                f"candidate {marker!r} run block has {len(command_lines)} invocations"
            )

        command_index = command_lines[0]
        if any(
            line.strip() and not line.lstrip().startswith("#")
            for line in lines[:command_index]
        ):
            raise WorkflowContractError(
                f"candidate {marker!r} run block contains unmodelled content before "
                "the invocation"
            )

        continuation_open = lines[command_index].rstrip().endswith("`")
        for line in lines[command_index + 1 :]:
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            if not continuation_open or _COMMAND_CONTINUATION.fullmatch(line) is None:
                raise WorkflowContractError(
                    f"candidate {marker!r} run block contains unmodelled content after "
                    "the invocation"
                )
            continuation_open = line.rstrip().endswith("`")
        if continuation_open:
            raise WorkflowContractError(
                f"candidate {marker!r} run block ends with an unfinished continuation"
            )
        matched.append(step)
    return matched


def _anchor_command(script: str) -> re.Pattern[str]:
    """Invocation matcher for a declared GPU-work anchor script.

    Deliberately LOOSER than _PREFLIGHT_COMMAND / _BUILD_COMMAND in one respect
    and no other: leading indentation is allowed, and the invocation may be
    followed by PowerShell backtick continuations.

    Its ARGUMENTS may also be double-quoted (`--godot "$GODOT_BINARY"`) or carry
    a comma (`--categories sorting,renderer`): that is how the GPU jobs that test
    a prebuilt binary hand it over, and those steps are their first GPU work. The
    script itself must still be the invoked command at the start of the line.
    Recognizing MORE invocations of a declared anchor can only move the anchor
    EARLIER (the anchor is the first matching step), which makes the
    preflight-before-anchor assertion stricter, never looser.
    """
    return re.compile(
        rf"^[ 	]*(?:&[ 	]*)?{_PYTHON_COMMAND}[ 	]+"
        rf"[\"']?{re.escape(script)}[\"']?"
        rf"(?:[ 	]+{_ANCHOR_ARGUMENT_TOKEN})*(?:[ 	]+(?:`|\\))?[ 	]*$",
        re.IGNORECASE,
    )


def anchor_steps(steps: List[WorkflowStep], script: str) -> List[WorkflowStep]:
    """Steps that genuinely INVOKE a declared GPU-work anchor script.

    Why this does not reuse command_steps(). That helper requires the whole run
    block to be modelled -- blank/comment lines and one column-zero invocation --
    so that a mention inside a wrapper cannot be mistaken for an execution. That
    strictness is right for the PREFLIGHT, whose entire value is that it really
    ran. It is wrong for an anchor: the anchor only has to say WHERE GPU work
    begins, and a real GPU step is normally a genuine script block (the export
    smoke step guards its own exit code, which is correct and must not be
    penalised).

    What is still enforced, so this stays fail-closed: comment lines are stripped
    first, and a surviving line must MATCH the invocation, so a mention in prose
    or echo output does not qualify.
    """
    matcher = _anchor_command(script)
    matched: List[WorkflowStep] = []
    for step in steps:
        if script.lower() not in step.run.lower():
            continue
        for line in step.run.splitlines():
            if line.lstrip().startswith("#"):
                continue
            if matcher.match(line):
                matched.append(step)
                break
    return matched


def preflight_and_anchor_steps(
    job_lines: List[str], job_key: Optional[Tuple[str, str]] = None
) -> Tuple[WorkflowStep, WorkflowStep]:
    """Return the one executed preflight and the job's GPU-work anchor, or fail closed.

    The anchor is the job's SCons build when it has one, otherwise the command
    declared for it in GPU_WORK_ANCHORS. `job_key` is optional only so the
    synthetic single-job fixtures below need not invent one; a REAL job reaching
    the no-build path without a key still raises.
    """
    steps = workflow_steps(job_lines)
    preflights = command_steps(steps, _PREFLIGHT_COMMAND, PREFLIGHT_SCRIPT)
    builds = command_steps(steps, _BUILD_COMMAND, BUILD_MARKER)
    if len(preflights) != 1:
        raise WorkflowContractError(
            f"expected exactly one executed {PREFLIGHT_SCRIPT} step, found {len(preflights)}"
        )
    if builds:
        build_step = builds[0]
        anchor_label = BUILD_MARKER
    else:
        declared = GPU_WORK_ANCHORS.get(job_key) if job_key is not None else None
        if declared is None:
            raise WorkflowContractError(
                f"no executed {BUILD_MARKER!r} step and no GPU-work anchor declared "
                f"for {job_key!r} in GPU_WORK_ANCHORS; a GPU job that does not build "
                "must name the first step that puts work on the GPU, or the ordering "
                "assertion has nothing to order against"
            )
        anchors = anchor_steps(steps, declared)
        if not anchors:
            raise WorkflowContractError(
                f"declared GPU-work anchor {declared} for {job_key!r} is never executed "
                "in this job; the declaration is stale or the step was removed"
            )
        # The FIRST such step, not the only one. A job may legitimately invoke
        # its GPU workload more than once -- export_smoke_windows runs the smoke
        # test and then a negative control -- and the contract is that the
        # preflight precedes the FIRST of them. Requiring exactly one would fail
        # a well-formed job; requiring at least one keeps it fail-closed.
        build_step = min(anchors, key=lambda step: step.index)
        anchor_label = declared
    preflight_step = preflights[0]
    default_shell = job_default_shell(job_lines)
    _assert_modelled_shell(preflight_step, default_shell, "preflight")
    _assert_modelled_shell(build_step, default_shell, "GPU-work anchor")
    if preflight_step.continue_on_error is not None:
        continue_on_error = preflight_step.continue_on_error.strip()
        if continue_on_error.startswith("${{") and continue_on_error.endswith("}}"):
            continue_on_error = continue_on_error[3:-2].strip()
        if continue_on_error.lower() != "false":
            raise WorkflowContractError(
                "preflight continue-on-error must be absent or literal false, got "
                f"{preflight_step.continue_on_error!r}"
            )
    if preflight_step.index >= build_step.index:
        raise WorkflowContractError(
            f"preflight does not execute before the first {anchor_label} step"
        )
    if (
        preflight_step.condition is not None
        and preflight_step.condition != build_step.condition
    ):
        raise WorkflowContractError(
            f"preflight condition differs from the {anchor_label} condition: "
            f"{preflight_step.condition!r} != {build_step.condition!r}"
        )
    if build_step.condition is not None:
        normalized = build_step.condition.strip()
        if normalized.startswith("${{") and normalized.endswith("}}"):
            normalized = normalized[3:-2].strip()
        if _STATUS_CHECK_FUNCTION.search(normalized) and normalized.lower() != "success()":
            raise WorkflowContractError(
                "build condition uses a status-check function that can override a failed "
                f"preflight: {build_step.condition!r}. Only an exact success() condition "
                "is modeled as preserving the preflight's success gate."
            )
    return preflight_step, build_step


def _job_lines(step_text: str) -> List[str]:
    """Build a minimal already-scoped job block for parser discrimination tests."""
    return ("  gpu-job:\n    steps:\n" + step_text).splitlines()


class GatedImageSetCoversWhatCIExecutesTests(unittest.TestCase):
    """The IFEO gate must name every image the GPU lanes launch (#873 review).

    `CI_IMAGE_NAME_MARKERS` was `("godot",)`, which is the engine's own name --
    but `export_smoke_windows` launches the EXPORTED GAME, and an exported binary
    is named after its preset: `gs_export_smoke.exe`. IFEO binds by image NAME, so
    page heap or Application Verifier configured for that name was recorded by the
    sweep and passed the gate, and the blocking GPU measurement would then have
    run under the debugger -- measuring the debugger, or crashing without a
    symbolised backtrace.

    The exported name is DERIVED from the exporter here rather than transcribed:
    the two must stay in step, and a hand-copied name is how they would not.
    """

    #: The lines in run_export_smoke.py that name the exported binaries (one per target).
    EXPORTED_BINARY_RE = re.compile(r'exported_name="([^"]+)"')

    def _exported_binary_names(self) -> List[str]:
        source = (ROOT / "tests" / "runtime" / "run_export_smoke.py").read_text(encoding="utf-8")
        matches = self.EXPORTED_BINARY_RE.findall(source)
        self.assertGreaterEqual(
            len(matches),
            2,
            "could not read the per-target exported-binary names out of run_export_smoke.py; "
            f"found {matches}. This guard cannot check what it cannot find.",
        )
        return matches

    def _exported_binary_name(self) -> str:
        return self._exported_binary_names()[0]

    def test_the_exported_game_is_a_gated_image(self) -> None:
        for name in self._exported_binary_names():
            with self.subTest(image=name):
                self.assertTrue(
                    preflight._is_ci_image(name),
                    f"the export smoke lane launches {name!r} on the GPU pool, but the IFEO "
                    "gate does not treat it as an image CI executes: page heap on that name "
                    "would be recorded and passed",
                )

    def test_the_engine_is_still_a_gated_image(self) -> None:
        """Discrimination: widening the set must not have replaced what it covered."""
        for name in (
            "godot.windows.editor.x86_64.exe",
            "godot.windows.template_release.x86_64.exe",
        ):
            with self.subTest(image=name):
                self.assertTrue(preflight._is_ci_image(name))

    def test_unrelated_images_still_do_not_gate(self) -> None:
        """The other half: this is a dual-use workstation, not a CI-only box.

        Page heap on someone's unrelated tool is recorded, not fatal. A gate that
        fired on every IFEO entry on this machine would be turned off within a
        week.
        """
        for name in ("chrome.exe", "devenv.exe", "python.exe", "notepad++.exe"):
            with self.subTest(image=name):
                self.assertFalse(preflight._is_ci_image(name))

    def test_the_gate_matches_the_name_as_ifeo_writes_it(self) -> None:
        """IFEO subkeys carry the bare image name, in whatever case it was written."""
        name = self._exported_binary_name()
        for spelling in (name, name.upper(), name.replace(".exe", ".EXE")):
            with self.subTest(spelling=spelling):
                self.assertTrue(preflight._is_ci_image(spelling))


class DeclaredAnchorArgumentParsing(unittest.TestCase):
    """A declared anchor is found with the arguments the prebuilt-binary jobs pass.

    The GPU jobs that test a binary handed over as an artifact have no SCons step,
    so their ordering anchor is the first script that launches that binary, and
    those invocations quote the binary path and list categories with commas.
    """

    SCRIPT = "tests/ci/run_baseline_qa.py"

    def _anchors(self, step_text: str) -> List[WorkflowStep]:
        return anchor_steps(workflow_steps(_job_lines(step_text)), self.SCRIPT)

    def test_quoted_and_comma_arguments_are_an_invocation(self) -> None:
        for run in (
            'python tests/ci/run_baseline_qa.py --categories sorting,renderer --godot "$GODOT_BINARY"',
            'python tests/ci/run_baseline_qa.py --category pipeline --godot "${{ steps.godot_bin.outputs.path }}"',
        ):
            with self.subTest(run=run):
                self.assertEqual(
                    len(self._anchors(f"    - name: Run\n      run: |\n        {run}\n")), 1
                )

    def test_a_mention_with_quoted_arguments_is_still_not_an_invocation(self) -> None:
        """Discrimination: the widening is in the ARGUMENTS only."""
        for run in (
            'echo python tests/ci/run_baseline_qa.py --godot "$GODOT_BINARY"',
            '# python tests/ci/run_baseline_qa.py --godot "$GODOT_BINARY"',
            'python other.py tests/ci/run_baseline_qa.py --godot "$GODOT_BINARY"',
            'python tests/ci/run_baseline_qa.py --godot "$GODOT_BINARY"; rm -rf bin',
        ):
            with self.subTest(run=run):
                self.assertEqual(
                    self._anchors(f"    - name: Run\n      run: |\n        {run}\n"), []
                )

    def test_every_prebuilt_binary_job_declares_an_anchor_its_job_executes(self) -> None:
        """Each GPU job without a build resolves to a declared anchor, not an error."""
        jobs = gpu_jobs()
        for key, lines in jobs.items():
            steps = workflow_steps(lines)
            if command_steps(steps, _BUILD_COMMAND, BUILD_MARKER):
                continue
            with self.subTest(job=key):
                self.assertIn(key, GPU_WORK_ANCHORS)
                self.assertTrue(anchor_steps(steps, GPU_WORK_ANCHORS[key]))


class WorkflowStepExecutionParsing(unittest.TestCase):
    """Textual mentions cannot impersonate execution, and conditions stay aligned (#918)."""

    def test_name_condition_and_echo_mentions_are_not_execution(self) -> None:
        lines = _job_lines(
            """\
    - name: tests/ci/preflight_runner_gpu_environment.py
      if: contains('tests/ci/preflight_runner_gpu_environment.py', 'preflight')
      run: echo tests/ci/preflight_runner_gpu_environment.py
    - name: Build
      run: python -m SCons platform=windows
"""
        )
        with self.assertRaisesRegex(
            WorkflowContractError, "expected exactly one executed .* found 0"
        ):
            preflight_and_anchor_steps(lines)

    def test_command_in_unreachable_control_flow_is_not_execution(self) -> None:
        lines = _job_lines(
            """\
    - name: Preflight decoy
      run: |-
        if (0) {
          python tests/ci/preflight_runner_gpu_environment.py
        }
    - name: Build
      run: python -m SCons platform=windows
"""
        )
        with self.assertRaises(WorkflowContractError):
            preflight_and_anchor_steps(lines)

    def test_command_inside_here_string_is_not_execution(self) -> None:
        lines = _job_lines(
            """\
    - name: Preflight decoy
      run: |-
        $decoy = @'
        python tests/ci/preflight_runner_gpu_environment.py
        '@
    - name: Build
      run: python -m SCons platform=windows
"""
        )
        with self.assertRaisesRegex(WorkflowContractError, "unmodelled content before"):
            preflight_and_anchor_steps(lines)

    def test_preflight_cannot_swallow_its_command_failure(self) -> None:
        for suffix in (
            "|| Write-Output swallowed",
            "|| cmd.exe /c exit 0",
            "; exit 0",
        ):
            lines = _job_lines(
                "    - name: Preflight\n"
                "      run: python tests/ci/preflight_runner_gpu_environment.py "
                f"{suffix}\n"
                "    - name: Build\n"
                "      run: python -m SCons platform=windows\n"
            )
            with self.subTest(suffix=suffix):
                with self.assertRaisesRegex(
                    WorkflowContractError, "expected exactly one executed"
                ):
                    preflight_and_anchor_steps(lines)

    def test_preflight_continue_on_error_must_be_literal_false(self) -> None:
        for value in ("true", "${{ true }}", "${{ matrix.soft_fail }}"):
            lines = _job_lines(
                "    - name: Preflight\n"
                f"      continue-on-error: {value}\n"
                "      run: python tests/ci/preflight_runner_gpu_environment.py\n"
                "    - name: Build\n"
                "      run: python -m SCons platform=windows\n"
            )
            with self.subTest(value=value):
                with self.assertRaisesRegex(
                    WorkflowContractError, "continue-on-error must be absent or literal false"
                ):
                    preflight_and_anchor_steps(lines)

    def test_literal_false_continue_on_error_preserves_failure_gating(self) -> None:
        lines = _job_lines(
            """\
    - name: Preflight
      continue-on-error: ${{ false }}
      run: python tests/ci/preflight_runner_gpu_environment.py
    - name: Build
      run: python -m SCons platform=windows
"""
        )
        preflight_step, _build_step = preflight_and_anchor_steps(lines)
        self.assertEqual(preflight_step.continue_on_error, "${{ false }}")

    def test_different_preflight_and_build_conditions_fail(self) -> None:
        lines = _job_lines(
            """\
    - name: Preflight
      if: steps.filter.outputs.run == 'true'
      run: python tests/ci/preflight_runner_gpu_environment.py
    - name: Build
      if: steps.filter.outputs.build == 'true'
      run: python -m SCons platform=windows
"""
        )
        with self.assertRaisesRegex(WorkflowContractError, "condition differs"):
            preflight_and_anchor_steps(lines)

    def test_matching_conditions_and_real_commands_pass(self) -> None:
        lines = _job_lines(
            """\
    - name: Preflight
      if: steps.filter.outputs.run == 'true'
      run: |-
        # A comment is harmless beside the command.
        python tests/ci/preflight_runner_gpu_environment.py
    - name: Build
      if: steps.filter.outputs.run == 'true'
      run: |-
        python -m SCons platform=windows
"""
        )
        preflight_step, build_step = preflight_and_anchor_steps(lines)
        self.assertLess(preflight_step.index, build_step.index)
        self.assertEqual(preflight_step.condition, build_step.condition)

    def test_unconditional_preflight_may_protect_a_conditional_build(self) -> None:
        lines = _job_lines(
            """\
    - name: Preflight
      run: python tests/ci/preflight_runner_gpu_environment.py
    - name: Build
      if: steps.filter.outputs.run == 'true'
      run: python -m SCons platform=windows
"""
        )
        preflight_step, build_step = preflight_and_anchor_steps(lines)
        self.assertIsNone(preflight_step.condition)
        self.assertIsNotNone(build_step.condition)

    def test_status_conditions_cannot_override_a_failed_preflight(self) -> None:
        for preflight_condition in (None, "always()"):
            condition_line = (
                "" if preflight_condition is None else f"      if: {preflight_condition}\n"
            )
            lines = _job_lines(
                "    - name: Preflight\n"
                f"{condition_line}"
                "      run: python tests/ci/preflight_runner_gpu_environment.py\n"
                "    - name: Build\n"
                "      if: always()\n"
                "      run: python -m SCons platform=windows\n"
            )
            with self.subTest(preflight_condition=preflight_condition):
                with self.assertRaisesRegex(
                    WorkflowContractError, "can override a failed preflight"
                ):
                    preflight_and_anchor_steps(lines)

    def test_a_custom_shell_template_cannot_certify_a_preflight(self) -> None:
        """A shell template can discard the exit status the `run:` command returns.

        `pwsh -command "& '{0}'; exit 0"` executes the exact recognized preflight
        line and then reports success regardless of what it returned, so command
        modelling alone cannot see the bypass -- it lives outside the parsed
        scalar. Both steps are checked: a build whose own failure is discarded
        makes the certification hollow just as a swallowed preflight does.
        """
        swallowing = "pwsh -command \"& '{0}'; exit 0\""
        for role, preflight_shell, build_shell in (
            ("preflight", swallowing, None),
            ("build", None, swallowing),
        ):
            preflight_line = "" if preflight_shell is None else f"      shell: {preflight_shell}\n"
            build_line = "" if build_shell is None else f"      shell: {build_shell}\n"
            lines = _job_lines(
                "    - name: Preflight\n"
                f"{preflight_line}"
                "      run: python tests/ci/preflight_runner_gpu_environment.py\n"
                "    - name: Build\n"
                f"{build_line}"
                "      run: python -m SCons platform=windows\n"
            )
            with self.subTest(role=role):
                with self.assertRaisesRegex(
                    WorkflowContractError, "unmodelled shell"
                ):
                    preflight_and_anchor_steps(lines)

    def test_a_custom_job_default_shell_cannot_certify_a_preflight(self) -> None:
        """A job default reaches every step that does not override it."""
        lines = (
            "  gpu-job:\n"
            "    defaults:\n"
            "      run:\n"
            "        shell: pwsh -command \"& '{0}'; exit 0\"\n"
            "    steps:\n"
            "    - name: Preflight\n"
            "      run: python tests/ci/preflight_runner_gpu_environment.py\n"
            "    - name: Build\n"
            "      run: python -m SCons platform=windows\n"
        ).splitlines()
        with self.assertRaisesRegex(WorkflowContractError, "unmodelled shell"):
            preflight_and_anchor_steps(lines)

    def test_builtin_shells_still_certify(self) -> None:
        """Non-vacuity: the shell check must not reject the real workflow shape.

        Every `shell:` in this repository's workflows is the bare `pwsh`
        keyword. A guard that rejected those would be trivially "safe" and
        entirely useless, so the accepting direction is asserted too.
        """
        for shell in (None, "pwsh", "bash", "cmd"):
            shell_line = "" if shell is None else f"      shell: {shell}\n"
            lines = _job_lines(
                "    - name: Preflight\n"
                f"{shell_line}"
                "      run: python tests/ci/preflight_runner_gpu_environment.py\n"
                "    - name: Build\n"
                f"{shell_line}"
                "      run: python -m SCons platform=windows\n"
            )
            with self.subTest(shell=shell):
                preflight_step, build_step = preflight_and_anchor_steps(lines)
                self.assertEqual(preflight_step.shell, shell)
                self.assertEqual(build_step.shell, shell)

    def test_a_step_shell_overrides_an_unmodelled_job_default(self) -> None:
        """Overriding the bad default on every modelled step is a legal repair."""
        lines = (
            "  gpu-job:\n"
            "    defaults:\n"
            "      run:\n"
            "        shell: pwsh -command \"& '{0}'; exit 0\"\n"
            "    steps:\n"
            "    - name: Preflight\n"
            "      shell: pwsh\n"
            "      run: python tests/ci/preflight_runner_gpu_environment.py\n"
            "    - name: Build\n"
            "      shell: pwsh\n"
            "      run: python -m SCons platform=windows\n"
        ).splitlines()
        preflight_step, build_step = preflight_and_anchor_steps(lines)
        self.assertEqual(preflight_step.shell, "pwsh")
        self.assertEqual(build_step.shell, "pwsh")

    def test_exact_success_condition_preserves_the_preflight_gate(self) -> None:
        lines = _job_lines(
            """\
    - name: Preflight
      run: python tests/ci/preflight_runner_gpu_environment.py
    - name: Build
      if: ${{ success() }}
      run: python -m SCons platform=windows
"""
        )
        preflight_step, build_step = preflight_and_anchor_steps(lines)
        self.assertIsNone(preflight_step.condition)
        self.assertEqual(build_step.condition, "${{ success() }}")


# --------------------------------------------------------------------------
# The workflow contract
# --------------------------------------------------------------------------


class GpuJobEnvironmentContract(unittest.TestCase):
    def setUp(self) -> None:
        self.jobs = gpu_jobs()

    def test_gpu_pool_is_not_empty(self) -> None:
        """A derivation that found nothing must fail, not pass quietly."""
        self.assertTrue(
            self.jobs,
            f"No self-hosted job in {WORKFLOW_DIR} carries the {GPU_LABEL!r} label, so every "
            "assertion below would pass over an empty set. Either the GPU pool moved to a "
            "different label -- update GPU_LABEL -- or the `runs-on:` parser stopped seeing "
            "these jobs. Do not read this as 'nothing to check'.",
        )

    def test_every_gpu_job_disables_third_party_implicit_layers(self) -> None:
        for (workflow, job), lines in sorted(self.jobs.items()):
            with self.subTest(workflow=workflow, job=job):
                env = job_level_env(lines)
                self.assertEqual(
                    env.get(preflight.LOADER_LAYERS_DISABLE_VAR),
                    preflight.LOADER_LAYERS_DISABLE_VALUE,
                    f"{workflow}: job {job!r} runs on the self-hosted GPU pool but does not "
                    f"export {preflight.LOADER_LAYERS_DISABLE_VAR}="
                    f"{preflight.LOADER_LAYERS_DISABLE_VALUE!r} at job level. Without it the "
                    "runner's third-party implicit Vulkan layers (OBS hook, Overwolf "
                    "overlay + graphics hook, and any newly installed one) inject into every "
                    "GPU process this job starts (#875).",
                )
                if any(re.search(r"runs-on:.*\bLinux\b", line, re.IGNORECASE) for line in lines):
                    # Linux: the driver's layers are not implicit, so re-enabling
                    # them would ADD layers to the chain (measured on the runner).
                    self.assertNotIn(
                        preflight.LOADER_LAYERS_ENABLE_VAR,
                        env,
                        f"{workflow}: Linux GPU job {job!r} must not export "
                        f"{preflight.LOADER_LAYERS_ENABLE_VAR}: it force-enables the NVIDIA "
                        "layers onto a chain the driver does not put them on by itself.",
                    )
                else:
                    self.assertEqual(
                        env.get(preflight.LOADER_LAYERS_ENABLE_VAR),
                        preflight.LOADER_LAYERS_ENABLE_VALUE,
                        f"{workflow}: job {job!r} must re-enable the GPU driver's own implicit "
                        f"layers with {preflight.LOADER_LAYERS_ENABLE_VAR}="
                        f"{preflight.LOADER_LAYERS_ENABLE_VALUE!r}. `~implicit~` alone removes "
                        "those too, which changes the driver stack rather than only removing "
                        "third-party instrumentation.",
                    )

    def test_every_gpu_job_sets_the_per_layer_disable_variables(self) -> None:
        """The half that actually works on this runner (#878).

        The two variables above are read through the loader's `secure_getenv`
        and are discarded outright in an elevated process -- which every job on
        this pool is, because the runner service is registered as LocalSystem.
        These per-layer opt-outs come from each layer's own manifest and are
        read unprivileged, so they are what removes the layers here. A job
        carrying only the loader-filter pair looks configured and is not.
        """
        for (workflow, job), lines in sorted(self.jobs.items()):
            env = job_level_env(lines)
            for layer, variable, value in preflight.LAYER_DISABLE_ENV:
                with self.subTest(workflow=workflow, job=job, layer=layer):
                    self.assertEqual(
                        env.get(variable),
                        value,
                        f"{workflow}: job {job!r} runs on the self-hosted GPU pool but does "
                        f"not export {variable}={value!r}, the `disable_environment` opt-out "
                        f"{layer} declares in its own manifest. Without it that layer stays "
                        "in the chain of every GPU process this job starts: the loader "
                        f"discards {preflight.LOADER_LAYERS_DISABLE_VAR} in an elevated "
                        "process, so it will not cover for this (#878).",
                    )

    def test_every_gpu_job_runs_the_preflight(self) -> None:
        for (workflow, job), lines in sorted(self.jobs.items()):
            with self.subTest(workflow=workflow, job=job):
                steps = workflow_steps(lines)
                executed = command_steps(steps, _PREFLIGHT_COMMAND, PREFLIGHT_SCRIPT)
                self.assertEqual(
                    len(executed),
                    1,
                    f"{workflow}: job {job!r} must execute exactly one {PREFLIGHT_SCRIPT} "
                    "command; mentions in names, conditions, comments, or echo output do "
                    "not count as execution (#918).",
                )

    def test_preflight_runs_before_the_build(self) -> None:
        for (workflow, job), lines in sorted(self.jobs.items()):
            with self.subTest(workflow=workflow, job=job):
                preflight_and_anchor_steps(lines, (workflow, job))

    def test_readme_documents_the_gpu_runner_environment(self) -> None:
        text = README.read_text(encoding="utf-8")
        self.assertIn(
            README_SECTION_HEADING,
            text,
            f"{README} must carry a {README_SECTION_HEADING!r} section: the runner's Vulkan "
            "environment is a trust/behaviour property of the persistent runner, and "
            "`.github/workflows/AGENTS.md` requires such properties to be readable there.",
        )
        for job_key in sorted(self.jobs):
            with self.subTest(job=job_key):
                self.assertIn(
                    f"`{job_key[1]}`",
                    text,
                    f"GPU-pool job {job_key[1]!r} ({job_key[0]}) is not named anywhere in "
                    f"{README.name}; the documented picture of what runs on the persistent "
                    "runner is partial again (#825's failure mode).",
                )


#: A minimal self-hosted GPU job carrying none of the protections this guard
#: requires. Written to a `.yaml` file on purpose: the point of the scenarios
#: below is the *suffix*, not the contents.
_UNPROTECTED_GPU_WORKFLOW = """\
name: probe
on:
  push:
jobs:
  gpu-probe:
    name: probe
    runs-on: [self-hosted, Windows, X64, godotgs, gpu]
    steps:
    - name: Build
      run: python -m SCons platform=windows
"""


class WorkflowSuffixCoverage(unittest.TestCase):
    """`.yaml` is as real as `.yml`, and a guard that cannot see it protects nothing.

    GitHub reads both suffixes. This guard scanned only `*.yml` while reusing a
    helper that scanned both, so the two derivations disagreed about what "the
    workflows" are -- and a self-hosted GPU job in an `x.yaml` file sat outside
    every assertion here while the guard stayed green over it (#878 review).
    """

    def test_both_github_suffixes_are_scanned(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            for name in ("a.yml", "b.yaml", "c.txt", "d.yml.bak"):
                (base / name).write_text("", encoding="utf-8")
            found = {path.name for path in trust.workflow_paths(base)}
        self.assertEqual(found, {"a.yml", "b.yaml"})

    def test_the_suffix_set_is_a_single_source_both_guards_read(self) -> None:
        """Not "both lists happen to agree" -- one list, read twice.

        A second literal spelled the same way is the drift this fix exists to
        remove, so the assertion is on the *source*, not on the values matching.
        """
        self.assertIn("*.yaml", trust.WORKFLOW_SUFFIX_GLOBS)
        self.assertIn("*.yml", trust.WORKFLOW_SUFFIX_GLOBS)
        self.assertEqual(workflow_paths(), trust.workflow_paths())

    def test_a_gpu_job_in_a_dot_yaml_workflow_is_derived(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "extra_gpu.yaml"
            path.write_text(_UNPROTECTED_GPU_WORKFLOW, encoding="utf-8")
            with mock.patch(f"{__name__}.workflow_paths", return_value=[path]):
                jobs = gpu_jobs()
        self.assertIn(
            ("extra_gpu.yaml", "gpu-probe"),
            jobs,
            "a self-hosted `gpu`-labelled job in a .yaml workflow was not derived, so "
            "every assertion in this file would pass over it while it ran GPU work with "
            "the third-party implicit layers still in the chain.",
        )

    def test_an_unprotected_dot_yaml_gpu_job_fails_the_contract(self) -> None:
        """Being derived has to mean being *checked*, or the derivation is decorative."""
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "extra_gpu.yaml"
            path.write_text(_UNPROTECTED_GPU_WORKFLOW, encoding="utf-8")
            with mock.patch(f"{__name__}.workflow_paths", return_value=[path]):
                case = GpuJobEnvironmentContract("test_every_gpu_job_runs_the_preflight")
                case.setUp()
                with self.assertRaises(AssertionError):
                    case.test_every_gpu_job_runs_the_preflight()
                with self.assertRaises(AssertionError):
                    case.test_every_gpu_job_disables_third_party_implicit_layers()


class PreflightPolicyMatchesWorkflows(unittest.TestCase):
    """The allowlist the preflight gates on is the one the workflows enable.

    Two hand-maintained lists that must agree is exactly the drift #825 was
    about. If someone adds a driver layer to `VK_LOADER_LAYERS_ENABLE` without
    adding it to `EXPECTED_LAYERS`, every GPU job goes red on a layer we chose to
    keep; the reverse silently widens the allowlist. So they are compared.
    """

    def test_expected_layers_equal_the_enabled_layers(self) -> None:
        self.assertEqual(
            list(preflight.EXPECTED_LAYERS),
            [name for name in preflight.LOADER_LAYERS_ENABLE_VALUE.split(",") if name],
        )

    def test_expected_layers_are_not_empty(self) -> None:
        self.assertTrue(preflight.EXPECTED_LAYERS)

    def test_per_layer_disable_vars_are_stripped_for_the_control_run(self) -> None:
        """A control run that carries the treatment is not a control.

        If a per-layer variable is added to the job env but not to the stripped
        set, the control probe runs with that layer already disabled, "removed
        by the disable" comes back empty, and the two runs stop being
        comparable.
        """
        for layer, variable, _value in preflight.LAYER_DISABLE_ENV:
            with self.subTest(layer=layer):
                self.assertIn(variable, preflight._CONTROL_STRIPPED_VARS)

    def test_per_layer_disable_entries_are_well_formed(self) -> None:
        self.assertTrue(preflight.LAYER_DISABLE_ENV)
        for entry in preflight.LAYER_DISABLE_ENV:
            layer, variable, value = entry
            with self.subTest(layer=layer):
                self.assertTrue(layer.startswith("VK_LAYER_"))
                self.assertTrue(variable and value)
                self.assertNotIn(
                    layer,
                    preflight.EXPECTED_LAYERS,
                    f"{layer} is both disabled per-layer and allowlisted as the GPU driver's "
                    "own. One of the two is wrong.",
                )


# --------------------------------------------------------------------------
# The preflight's own logic
# --------------------------------------------------------------------------

#: Verbatim Vulkan loader output, captured off the runner rather than invented.
#:
#: Provenance: `VK_LOADER_DEBUG=layer,info C:\\Windows\\System32\\vulkaninfo.exe`
#: against `C:\\Windows\\System32\\vulkan-1.dll` 1.4.341.0 -- the chain lines from
#: an interactive-user run, the `elevated permissions` lines from the
#: System-integrity CI job (run 31603970211). Nothing was reformatted.
#:
#: A parser proven only against strings this file invented can drift from the
#: producer's real spacing, prefix or wording and stay green while matching
#: nothing, so the producer's own bytes are the contract, and every scenario
#: below is *built from this file's line shape* rather than typed out again.
LOADER_CAPTURE = FIXTURES / "vulkan_loader_layer_report_1_4_341.txt"
_CAPTURED_TEXT = LOADER_CAPTURE.read_text(encoding="utf-8")

#: The producer's line prefix, taken from the capture instead of assumed:
#: everything ahead of `Insert instance layer` on a real chain line.
_CAPTURED_PREFIX = _CAPTURED_TEXT.split("Insert instance layer", 1)[0].rsplit("\n", 1)[-1]


def loader_line(chain: str, name: str, module: str) -> str:
    """One chain line in the producer's real format.

    `chain` is `"instance"` or `"device"`. The wording and prefix come from the
    captured output, so a scenario cannot quietly assert against a format the
    loader does not emit.
    """
    phrase = "Insert instance layer" if chain == "instance" else "Inserted device layer"
    return f'{_CAPTURED_PREFIX}{phrase} "{name}" ({module})'


_OBS_DLL = "C:\\ProgramData\\obs-studio-hook\\graphics-hook64.dll"
_OW_DLL = "C:\\Program Files (x86)\\Overwolf\\0.305.0.9\\owclient.dll"
_NV_DLL = (
    "C:\\WINDOWS\\System32\\DriverStore\\FileRepository"
    "\\nv_dispig.inf_amd64_f4c7a2fd13e0f763\\nvoglv64.dll"
)

_CONTROL_TEXT = "\n".join(
    [
        loader_line("instance", "VK_LAYER_OBS_HOOK", _OBS_DLL),
        loader_line("instance", "VK_LAYER_OW_OVERLAY", _OW_DLL),
        loader_line("instance", "VK_LAYER_NV_optimus", _NV_DLL),
        loader_line("instance", "VK_LAYER_NV_present", _NV_DLL),
        loader_line("device", "VK_LAYER_OBS_HOOK", _OBS_DLL),
        loader_line("device", "VK_LAYER_NV_optimus", _NV_DLL),
        loader_line("device", "VK_LAYER_NV_present", _NV_DLL),
    ]
) + "\n"

_CLEAN_TEXT = "\n".join(
    [
        loader_line("instance", "VK_LAYER_NV_optimus", _NV_DLL),
        loader_line("instance", "VK_LAYER_NV_present", _NV_DLL),
        loader_line("device", "VK_LAYER_NV_optimus", _NV_DLL),
        loader_line("device", "VK_LAYER_NV_present", _NV_DLL),
    ]
) + "\n"

#: The driver's own layers stripped along with the third-party ones. Reachable
#: for real if a loader update changes what `~implicit~` covers, and it is the
#: shape that passes an "is anything unexpected present?" check while meaning
#: the GPU jobs now measure a different driver stack.
_NO_LAYERS_TEXT = f"{_CAPTURED_PREFIX}no layers were inserted into the chain\n"


def _probe(text: str, returncode: int = 0):
    """A fake `subprocess.run` result for the loader probe."""
    return mock.Mock(returncode=returncode, stdout=text, stderr="")


class CapturedLoaderOutputContract(unittest.TestCase):
    """The parser is proven against the producer's own bytes, not a model of them.

    Everything else in this file constructs its input. That is fine for
    scenarios, but it cannot detect the failure that matters most: the loader's
    real format differing from what we imagined, leaving a parser that matches
    nothing and a preflight that reports an empty chain -- which the gate then
    has to interpret. So the recorded output of the loader version the runner
    actually has is checked directly.
    """

    def setUp(self) -> None:
        self.layers = preflight.parse_layer_report(_CAPTURED_TEXT)

    def test_capture_is_present_and_is_loader_output(self) -> None:
        """An emptied or replaced capture must fail here, not degrade silently."""
        self.assertTrue(
            LOADER_CAPTURE.is_file(), f"the captured loader output {LOADER_CAPTURE} is missing"
        )
        self.assertIn(preflight._LOADER_DEBUG_MARKER, _CAPTURED_TEXT)
        self.assertGreaterEqual(len(_CAPTURED_TEXT.splitlines()), 20)

    def test_every_layer_the_runner_registers_is_recognised(self) -> None:
        self.assertEqual(
            sorted(self.layers),
            [
                "VK_LAYER_NV_optimus",
                "VK_LAYER_NV_present",
                "VK_LAYER_OBS_HOOK",
                "VK_LAYER_OW_OBS_HOOK",
                "VK_LAYER_OW_OVERLAY",
            ],
        )
        for name, entry in self.layers.items():
            with self.subTest(layer=name):
                self.assertEqual(entry.chains, ("device", "instance"))

    def test_real_module_paths_survive_the_parse(self) -> None:
        self.assertEqual(
            self.layers["VK_LAYER_OW_OVERLAY"].modules,
            ("C:\\Program Files (x86)\\Overwolf\\0.305.0.9\\owclient.dll",),
        )
        self.assertEqual(
            self.layers["VK_LAYER_OBS_HOOK"].modules,
            ("C:\\ProgramData\\obs-studio-hook\\graphics-hook64.dll",),
        )

    def test_elevated_permission_notices_are_read(self) -> None:
        """The line that explains why a set variable did nothing (#878)."""
        ignored = preflight.parse_ignored_env_vars(_CAPTURED_TEXT)
        self.assertIn(preflight.LOADER_LAYERS_DISABLE_VAR, ignored)
        self.assertIn(preflight.LOADER_LAYERS_ENABLE_VAR, ignored)

    def test_scenario_lines_match_the_captured_format(self) -> None:
        """The constructed scenarios below use the producer's real line shape."""
        for line in (_CONTROL_TEXT + _CLEAN_TEXT).splitlines():
            with self.subTest(line=line):
                self.assertRegex(line, preflight._LAYER_LINE)


class LoaderReportParsing(unittest.TestCase):
    def test_instance_and_device_chains_are_both_read(self) -> None:
        layers = preflight.parse_layer_report(_CONTROL_TEXT)
        self.assertEqual(
            sorted(layers),
            [
                "VK_LAYER_NV_optimus",
                "VK_LAYER_NV_present",
                "VK_LAYER_OBS_HOOK",
                "VK_LAYER_OW_OVERLAY",
            ],
        )
        self.assertEqual(layers["VK_LAYER_OBS_HOOK"].chains, ("device", "instance"))
        # Instance-chain only: a layer that never reaches the device chain is
        # still in the instance chain and still ours to report.
        self.assertEqual(layers["VK_LAYER_OW_OVERLAY"].chains, ("instance",))

    def test_module_path_containing_parentheses_is_not_truncated(self) -> None:
        """`C:\\Program Files (x86)\\...` is the common case, not an edge case.

        A non-greedy `[^)]*` truncates it to `C:\\Program Files (x86`, which
        misnames the module in the exact message a maintainer acts on.
        """
        layers = preflight.parse_layer_report(_CONTROL_TEXT)
        self.assertEqual(
            layers["VK_LAYER_OW_OVERLAY"].modules,
            ("C:\\Program Files (x86)\\Overwolf\\0.305.0.9\\owclient.dll",),
        )

    def test_text_without_layer_lines_yields_nothing(self) -> None:
        self.assertEqual(preflight.parse_layer_report("no layers here"), {})

    def test_unprefixed_layer_shaped_text_cannot_spoof_chain_membership(self) -> None:
        """Only a loader-debug line may contribute a layer or chain (#923)."""
        spoof = (
            'Inserted device layer "VK_LAYER_NV_optimus" '
            f'({_NV_DLL})\nInsert instance layer "VK_LAYER_NV_optimus" ({_NV_DLL})\n'
        )
        self.assertEqual(
            preflight.parse_layer_report(spoof),
            {},
            "unprefixed stdout/stderr text impersonated Vulkan loader chain evidence",
        )


_WINDOWS_POLICY_PATCH = mock.patch.object(preflight, "_is_windows", return_value=True)


def setUpModule() -> None:
    # The pre-existing gate scenarios are Windows-shaped recordings; they must
    # keep asserting the Windows policy whichever host runs them (this file also
    # runs on ubuntu-latest in agentic-pr-gate). The Linux scenarios below patch
    # the policy back to Linux explicitly.
    _WINDOWS_POLICY_PATCH.start()


def tearDownModule() -> None:
    _WINDOWS_POLICY_PATCH.stop()


class VulkanLayerGate(unittest.TestCase):
    def _run(self, control: str, effective: str, returncode: int = 0):
        calls = {"n": 0}

        def fake_run(command, **kwargs):
            env = kwargs.get("env") or {}
            stripped = preflight.LOADER_LAYERS_DISABLE_VAR not in env
            calls["n"] += 1
            return _probe(control if stripped else effective, returncode)

        with mock.patch.object(preflight, "resolve_probe", return_value="fake-probe"):
            with mock.patch.dict(
                preflight.os.environ,
                {preflight.LOADER_LAYERS_DISABLE_VAR: preflight.LOADER_LAYERS_DISABLE_VALUE},
            ):
                with mock.patch.object(preflight.subprocess, "run", side_effect=fake_run):
                    return preflight.check_vulkan_layers()

    def test_clean_chain_passes(self) -> None:
        ok, lines, _record = self._run(_CONTROL_TEXT, _CLEAN_TEXT)
        self.assertTrue(ok, "\n".join(lines))
        self.assertIn("VK_LAYER_OBS_HOOK", "\n".join(lines))  # reported as removed

    def test_remaining_third_party_layer_fails_and_is_named(self) -> None:
        ok, lines, _record = self._run(_CONTROL_TEXT, _CONTROL_TEXT)
        self.assertFalse(ok)
        text = "\n".join(lines)
        self.assertIn("VK_LAYER_OBS_HOOK", text)
        self.assertIn("VK_LAYER_OW_OVERLAY", text)
        self.assertIn("graphics-hook64.dll", text)

    def test_empty_control_run_fails_rather_than_passing_vacuously(self) -> None:
        """The assertion that keeps a broken parser from reading as success."""
        ok, lines, _record = self._run("[Vulkan Loader] LAYER: nothing inserted", _CLEAN_TEXT)
        self.assertFalse(ok)
        self.assertIn("cannot discriminate", "\n".join(lines))

    def test_probe_without_loader_debug_output_fails(self) -> None:
        ok, lines, _record = self._run("totally silent", "totally silent")
        self.assertFalse(ok)
        self.assertIn("no Vulkan loader debug output", "\n".join(lines))

    def test_probe_failure_fails(self) -> None:
        ok, lines, _record = self._run(_CONTROL_TEXT, _CLEAN_TEXT, returncode=3)
        self.assertFalse(ok)
        self.assertIn("exited 3", "\n".join(lines))

    def test_effective_layer_absent_from_control_fails(self) -> None:
        ok, lines, _record = self._run(_CLEAN_TEXT, _CONTROL_TEXT)
        self.assertFalse(ok)
        self.assertIn("the control run did not", "\n".join(lines))

    def test_missing_probe_fails(self) -> None:
        with mock.patch.object(preflight, "resolve_probe", return_value=None):
            ok, lines, _record = preflight.check_vulkan_layers()
        self.assertFalse(ok)
        self.assertIn("no Vulkan loader probe found", "\n".join(lines))

    def test_losing_the_driver_layers_fails_rather_than_passing_as_clean(self) -> None:
        """An empty effective chain contains nothing unexpected -- and is a failure.

        `~implicit~` without a working enable produces exactly this, and so
        would a loader update that changes what the enable covers. Checking only
        for the absence of third-party layers would call it a pass while every
        GPU job silently moved to a driver stack nothing else uses.
        """
        ok, lines, _record = self._run(_CONTROL_TEXT, _NO_LAYERS_TEXT)
        self.assertFalse(ok, "\n".join(lines))
        text = "\n".join(lines)
        self.assertIn("missing from the effective chain", text)
        self.assertIn("VK_LAYER_NV_optimus", text)
        self.assertIn("VK_LAYER_NV_present", text)

    def test_losing_one_driver_layer_fails(self) -> None:
        partial = "\n".join(
            [
                loader_line("instance", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_optimus", _NV_DLL),
            ]
        )
        ok, lines, _record = self._run(_CONTROL_TEXT, partial)
        self.assertFalse(ok)
        self.assertIn("VK_LAYER_NV_present", "\n".join(lines))

    def test_driver_layer_lost_from_the_device_chain_only_fails(self) -> None:
        """The failure a *name* comparison cannot see (#878 review, P1).

        The loader builds two chains and reports them separately. If a loader or
        manifest update drops `VK_LAYER_NV_optimus` from the **device** chain
        while leaving it on the instance chain, the layer's *name* is still in
        the effective set, so a name-set difference is empty and the gate passed
        -- on output it could not distinguish from a healthy run, byte for byte.
        The device stack the GPU jobs measure on had changed anyway.
        """
        device_chain_loss = "\n".join(
            [
                loader_line("instance", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("instance", "VK_LAYER_NV_present", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_present", _NV_DLL),
            ]
        )
        ok, lines, _record = self._run(_CONTROL_TEXT, device_chain_loss)
        text = "\n".join(lines)
        self.assertFalse(ok, text)
        self.assertIn("VK_LAYER_NV_optimus", text)
        self.assertIn("gone from the device chain", text)

    def test_driver_layer_lost_from_the_instance_chain_only_fails(self) -> None:
        """The same defect in the other direction, so the fix is not device-specific."""
        instance_chain_loss = "\n".join(
            [
                loader_line("instance", "VK_LAYER_NV_present", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_present", _NV_DLL),
            ]
        )
        ok, lines, _record = self._run(_CONTROL_TEXT, instance_chain_loss)
        text = "\n".join(lines)
        self.assertFalse(ok, text)
        self.assertIn("gone from the instance chain", text)

    def test_a_healthy_two_chain_run_still_passes(self) -> None:
        """The leg that stops the fix from passing by rejecting everything.

        A per-chain comparison that failed a *healthy* chain would be no better
        than the name comparison it replaces -- it would just be red instead of
        green. The retained line is asserted to name both chains, so this cannot
        pass because chain data stopped being read at all.
        """
        ok, lines, _record = self._run(_CONTROL_TEXT, _CLEAN_TEXT)
        text = "\n".join(lines)
        self.assertTrue(ok, text)
        self.assertIn("VK_LAYER_NV_optimus [device+instance]", text)
        self.assertIn("VK_LAYER_NV_present [device+instance]", text)

    def test_a_driver_layer_the_control_only_had_on_one_chain_is_not_demanded_on_both(
        self,
    ) -> None:
        """The bar is the control run's chains, not a chain list written here.

        If this machine's loader only ever puts `NV_present` on the instance
        chain, requiring it on the device chain would be the guard asserting
        facts about the driver instead of measuring it -- and would fail every
        job on a machine that is behaving correctly.
        """
        control = "\n".join(
            [
                loader_line("instance", "VK_LAYER_OBS_HOOK", _OBS_DLL),
                loader_line("device", "VK_LAYER_OBS_HOOK", _OBS_DLL),
                loader_line("instance", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("instance", "VK_LAYER_NV_present", _NV_DLL),
            ]
        )
        effective = "\n".join(
            [
                loader_line("instance", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("instance", "VK_LAYER_NV_present", _NV_DLL),
            ]
        )
        ok, lines, _record = self._run(control, effective)
        self.assertTrue(ok, "\n".join(lines))

    def test_a_driver_layer_gaining_the_device_chain_fails(self) -> None:
        """A chain membership *added* by the job's environment fails (#878 review, P1).

        The survival diff alone is a one-way subtraction: if the control run
        observed `NV_present` on the instance chain only and the effective run
        has it on instance+device -- `VK_LOADER_LAYERS_ENABLE` force-enabling
        it onto both chains is the concrete route -- then nothing is lost,
        nothing is outside the control's names, nothing is unallowlisted, and
        the gate approved a device stack this machine never runs outside CI.
        This is the mirror image of the test above: the same control, the same
        instance-only layer, and the only difference is the added membership.
        """
        control = "\n".join(
            [
                loader_line("instance", "VK_LAYER_OBS_HOOK", _OBS_DLL),
                loader_line("device", "VK_LAYER_OBS_HOOK", _OBS_DLL),
                loader_line("instance", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("instance", "VK_LAYER_NV_present", _NV_DLL),
            ]
        )
        effective = "\n".join(
            [
                loader_line("instance", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("instance", "VK_LAYER_NV_present", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_present", _NV_DLL),
            ]
        )
        ok, lines, _record = self._run(control, effective)
        text = "\n".join(lines)
        self.assertFalse(ok, text)
        self.assertIn("VK_LAYER_NV_present", text)
        self.assertIn("added to the device chain", text)
        # And the verdict names both sides of the diff, so a maintainer sees
        # the direction rather than inferring it.
        self.assertIn("control had instance; effective has device+instance", text)

    def test_a_driver_layer_gaining_the_instance_chain_fails(self) -> None:
        """The same defect in the other direction, so the fix is not device-specific."""
        control = "\n".join(
            [
                loader_line("instance", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_present", _NV_DLL),
            ]
        )
        effective = "\n".join(
            [
                loader_line("instance", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("instance", "VK_LAYER_NV_present", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_present", _NV_DLL),
            ]
        )
        ok, lines, _record = self._run(control, effective)
        text = "\n".join(lines)
        self.assertFalse(ok, text)
        self.assertIn("added to the instance chain", text)

    def test_control_without_any_driver_layer_fails(self) -> None:
        """Control saw layers, but none of the driver's own: nothing to check survival against."""
        third_party_only = "\n".join(
            [
                loader_line("instance", "VK_LAYER_OBS_HOOK", _OBS_DLL),
                loader_line("device", "VK_LAYER_OBS_HOOK", _OBS_DLL),
            ]
        )
        ok, lines, _record = self._run(third_party_only, _NO_LAYERS_TEXT)
        self.assertFalse(ok)
        self.assertIn("none of them were the GPU driver's own", "\n".join(lines))

    def test_control_that_never_saw_the_device_chain_fails(self) -> None:
        """A control blind to the device chain must not certify it (#878 review, P1).

        The two chains have different line formats, so a loader update can hide
        the device lines from control and effective runs *symmetrically*:
        `control_names` stays nonempty, nothing is lost against the control's
        own chains, nothing unexpected is parsed -- and a device-only
        third-party layer is invisible while the gate passes. Note the control
        below even contains a third-party layer; without the both-chains
        assertion this scenario is GREEN.
        """
        instance_only_control = "\n".join(
            [
                loader_line("instance", "VK_LAYER_OBS_HOOK", _OBS_DLL),
                loader_line("instance", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("instance", "VK_LAYER_NV_present", _NV_DLL),
            ]
        )
        instance_only_clean = "\n".join(
            [
                loader_line("instance", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("instance", "VK_LAYER_NV_present", _NV_DLL),
            ]
        )
        ok, lines, record = self._run(instance_only_control, instance_only_clean)
        text = "\n".join(lines)
        self.assertFalse(ok, text)
        self.assertIn("device", text)
        self.assertIn("never observed that chain", text)
        # The failure is about blindness, not cleanliness.
        self.assertNotIn("PASS", text)
        self.assertEqual(record["control_chain_types"], ["instance"])

    def test_control_that_never_saw_the_instance_chain_fails(self) -> None:
        """The same defect in the other direction, so the fix is not device-specific."""
        device_only_control = "\n".join(
            [
                loader_line("device", "VK_LAYER_OBS_HOOK", _OBS_DLL),
                loader_line("device", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_present", _NV_DLL),
            ]
        )
        device_only_clean = "\n".join(
            [
                loader_line("device", "VK_LAYER_NV_optimus", _NV_DLL),
                loader_line("device", "VK_LAYER_NV_present", _NV_DLL),
            ]
        )
        ok, lines, record = self._run(device_only_control, device_only_clean)
        text = "\n".join(lines)
        self.assertFalse(ok, text)
        self.assertIn("instance", text)
        self.assertIn("never observed that chain", text)
        self.assertEqual(record["control_chain_types"], ["device"])

    def test_a_control_that_saw_both_chains_is_accepted_and_recorded(self) -> None:
        """The leg that stops the fix from passing by rejecting everything.

        Healthy captured-format output -- both chains present in the control --
        must still pass, and the record must show which chain types the control
        demonstrated, so a later reader of --json can see the evidence rather
        than infer it.
        """
        ok, lines, record = self._run(_CONTROL_TEXT, _CLEAN_TEXT)
        self.assertTrue(ok, "\n".join(lines))
        self.assertEqual(record["control_chain_types"], ["device", "instance"])

    def test_elevated_notice_is_reported_next_to_the_verdict(self) -> None:
        """Why a set variable did nothing, said in the failure a maintainer reads."""
        elevated = _CONTROL_TEXT + "".join(
            f"{preflight._LOADER_DEBUG_MARKER} INFO:           Loader is running with "
            f"elevated permissions. Environment variable {name} will be ignored\n"
            for name in (
                preflight.LOADER_LAYERS_DISABLE_VAR,
                preflight.LOADER_LAYERS_ENABLE_VAR,
            )
        )
        ok, lines, record = self._run(_CONTROL_TEXT, elevated)
        self.assertFalse(ok)
        text = "\n".join(lines)
        self.assertIn("because this process is elevated", text)
        self.assertIn(preflight.LOADER_LAYERS_DISABLE_VAR, text)
        self.assertEqual(
            sorted(record["ignored_filter_env_vars"]),
            sorted([preflight.LOADER_LAYERS_DISABLE_VAR, preflight.LOADER_LAYERS_ENABLE_VAR]),
        )


class PageHeapFlagReading(unittest.TestCase):
    def test_dword_and_string_forms_are_both_understood(self) -> None:
        # gflags writes REG_SZ, other tooling writes REG_DWORD; reading only one
        # form reports "not set" for an image that is in fact under page heap.
        self.assertTrue(preflight._flag_is_set(0x02000000))
        self.assertTrue(preflight._flag_is_set("0x02000000"))
        self.assertTrue(preflight._flag_is_set("33554432"))
        self.assertTrue(preflight._flag_is_set("verifier.dll"))

    def test_zero_and_absent_forms_are_not_set(self) -> None:
        self.assertFalse(preflight._flag_is_set(0))
        self.assertFalse(preflight._flag_is_set("0x0"))
        self.assertFalse(preflight._flag_is_set("0"))
        self.assertFalse(preflight._flag_is_set(""))

    def test_ci_image_matching(self) -> None:
        self.assertTrue(preflight._is_ci_image("godot.windows.editor.dev.x86_64.exe"))
        self.assertTrue(preflight._is_ci_image("Godot_v4.7-stable_win64.exe"))
        self.assertFalse(preflight._is_ci_image("notepad.exe"))


class _FakeWinreg:
    """Enough of `winreg` to drive the IFEO sweep's error handling.

    `errors` maps a registry step to the OSError it should raise, so a read that
    fails can be told apart from a key that is not there -- which is the whole
    distinction under test.
    """

    HKEY_LOCAL_MACHINE = object()

    def __init__(self, images, errors=None, values=None):
        self.images = list(images)
        self.errors = errors or {}
        #: `"<image>!<value_name>" -> data`, so a sweep can be driven with real
        #: registry contents and not only with failures.
        self.values = values or {}

    @staticmethod
    def _oserror(winerror: int) -> OSError:
        exc = OSError(f"winerror {winerror}")
        exc.winerror = winerror
        return exc

    def OpenKey(self, root, path):  # noqa: N802 - mirrors winreg's spelling
        if path in self.errors:
            raise self._oserror(self.errors[path])
        return _FakeKey(self, path)

    def EnumKey(self, key, index):  # noqa: N802
        if index >= len(self.images):
            raise self._oserror(preflight._ERROR_NO_MORE_ITEMS)
        return self.images[index]

    def QueryValueEx(self, key, value_name):  # noqa: N802
        marker = f"{key.path}!{value_name}"
        if marker in self.errors:
            raise self._oserror(self.errors[marker])
        if marker in self.values:
            return self.values[marker], 4  # REG_DWORD
        raise self._oserror(preflight._ERROR_FILE_NOT_FOUND)


class _FakeKey:
    def __init__(self, reg, path):
        self.reg = reg
        self.path = path

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False


class IfeoReadsFailClosed(unittest.TestCase):
    """"Could not read" and "not set" must not produce the same verdict.

    An access-denied IFEO view that still holds a page-heap entry looks exactly
    like a clean machine to a sweep that swallows `OSError`, and Gate 2 would
    report green on a runner it never managed to inspect.
    """

    def _scan(self, images, errors):
        fake = _FakeWinreg(images, errors)
        with mock.patch.dict(sys.modules, {"winreg": fake}):
            return preflight.collect_ifeo_flags()

    def test_unreadable_ci_image_is_an_error_not_an_empty_result(self) -> None:
        scan = self._scan(
            ["godot.windows.editor.dev.x86_64.exe"],
            {"godot.windows.editor.dev.x86_64.exe": 5},  # ERROR_ACCESS_DENIED
        )
        self.assertIsNotNone(scan.error)
        self.assertIn("godot", str(scan.error))
        self.assertEqual(scan.entries, [])

    def test_unreadable_value_on_a_ci_image_is_an_error(self) -> None:
        image = "godot.windows.editor.dev.x86_64.exe"
        scan = self._scan([image], {f"{image}!GlobalFlag": 5})
        self.assertIsNotNone(scan.error)

    def test_unreadable_foreign_image_is_recorded_not_gated(self) -> None:
        """Several IFEO subkeys on this workstation are ACL'd against non-admins.

        Failing on those would mean the preflight could only run as an
        administrator -- a worse failure mode than the one being guarded -- so
        an image CI never executes is reported as unread instead.
        """
        scan = self._scan(["DefenderAgentScan.exe"], {"DefenderAgentScan.exe": 5})
        self.assertIsNone(scan.error)
        # Once per registry view: the sweep walks the native and WOW6432Node views.
        self.assertEqual(
            [entry["image"] for entry in scan.unreadable],
            ["DefenderAgentScan.exe"] * len(preflight._IFEO_PATHS),
        )
        self.assertEqual(
            {entry["view"] for entry in scan.unreadable}, set(preflight._IFEO_PATHS)
        )

    def test_absent_view_is_not_an_error(self) -> None:
        scan = self._scan([], {path: preflight._ERROR_FILE_NOT_FOUND for path in preflight._IFEO_PATHS})
        self.assertIsNone(scan.error)
        self.assertEqual(scan.entries, [])

    def test_unreadable_view_is_an_error(self) -> None:
        scan = self._scan([], {preflight._IFEO_PATHS[0]: 5})
        self.assertIsNotNone(scan.error)


class GlobalFlagIsABitfieldNotABoolean(unittest.TestCase):
    """`GlobalFlag != 0` is not the same question as "is page heap on".

    `GlobalFlag` carries ~30 unrelated NT debug flags. Gating on any nonzero
    value means a runner with loader snaps set fails every GPU job under a
    "full page heap" diagnosis that is false, and the next person to see it
    deletes the gate rather than reading it.
    """

    def test_page_heap_and_verifier_bits_gate(self) -> None:
        self.assertTrue(preflight.classify_global_flag(preflight.FLG_HEAP_PAGE_ALLOCS).gating)
        self.assertTrue(
            preflight.classify_global_flag(preflight.FLG_APPLICATION_VERIFIER).gating
        )

    def test_unrelated_bits_do_not_gate_but_are_reported(self) -> None:
        # 0x1 FLG_STOP_ON_EXCEPTION, 0x2 FLG_SHOW_LDR_SNAPS -- neither is ours.
        verdict = preflight.classify_global_flag(0x3)
        self.assertFalse(verdict.gating)
        self.assertEqual(verdict.gated_bits, 0)
        self.assertEqual(verdict.other_bits, 0x3)

    def test_mixed_value_gates_on_the_page_heap_bit_alone(self) -> None:
        verdict = preflight.classify_global_flag(preflight.FLG_HEAP_PAGE_ALLOCS | 0x2)
        self.assertTrue(verdict.gating)
        self.assertEqual(verdict.gated_bits, preflight.FLG_HEAP_PAGE_ALLOCS)
        self.assertEqual(verdict.other_bits, 0x2)

    def test_string_forms_are_masked_too(self) -> None:
        # gflags writes REG_SZ; the mask has to survive that spelling as well.
        self.assertFalse(preflight.classify_global_flag("0x2").gating)
        self.assertTrue(preflight.classify_global_flag("0x02000000").gating)
        self.assertTrue(preflight.classify_global_flag("33554432").gating)

    def test_unparseable_value_fails_closed(self) -> None:
        verdict = preflight.classify_global_flag("not-a-number")
        self.assertTrue(verdict.gating)
        self.assertFalse(verdict.parsed)

    def test_other_ifeo_values_keep_the_generic_nonzero_test(self) -> None:
        # `PageHeapFlags`/`VerifierDlls` exist only to configure page heap, so
        # any set value there is this gate's business -- unlike `GlobalFlag`.
        self.assertFalse(preflight._value_gates("GlobalFlag", 0x2))
        self.assertTrue(preflight._value_gates("PageHeapFlags", 0x2))
        self.assertTrue(preflight._value_gates("VerifierDlls", "verifier.dll"))


class PageHeapGateMasksGlobalFlag(unittest.TestCase):
    """The masking has to hold end-to-end, not just in the classifier."""

    CI_IMAGE = "godot.windows.editor.dev.x86_64.exe"

    def _gate(self, values, systemwide=None):
        fake = _FakeWinreg([self.CI_IMAGE], {}, values)
        with mock.patch.dict(sys.modules, {"winreg": fake}), mock.patch.object(
            preflight, "collect_systemwide_global_flag", return_value=(systemwide, None)
        ), mock.patch.object(preflight.os, "name", "nt"):
            return preflight.check_page_heap()

    def test_ci_image_with_only_unrelated_bits_passes_and_is_reported(self) -> None:
        passed, lines, record = self._gate({f"{self.CI_IMAGE}!GlobalFlag": 0x2})
        self.assertTrue(passed, "\n".join(lines))
        self.assertEqual(record["ci_images_flagged"], [])
        # Reported, so "no page-heap flags" is never standing in for "not looked at".
        self.assertTrue(
            any("record-only" in line and self.CI_IMAGE in line for line in lines),
            "\n".join(lines),
        )

    def test_ci_image_with_the_page_heap_bit_still_fails(self) -> None:
        passed, lines, _ = self._gate(
            {f"{self.CI_IMAGE}!GlobalFlag": preflight.FLG_HEAP_PAGE_ALLOCS}
        )
        self.assertFalse(passed)
        self.assertTrue(any("FAIL" in line and self.CI_IMAGE in line for line in lines))

    def test_ci_image_with_page_heap_flags_value_still_fails(self) -> None:
        passed, _lines, _ = self._gate({f"{self.CI_IMAGE}!PageHeapFlags": 0x2})
        self.assertFalse(passed)

    def test_systemwide_unrelated_bits_pass_with_a_note(self) -> None:
        passed, lines, _ = self._gate({}, systemwide=0x2)
        self.assertTrue(passed, "\n".join(lines))
        self.assertTrue(any("NOTE: system-wide GlobalFlag" in line for line in lines))

    def test_systemwide_verifier_bit_fails_and_names_the_bit(self) -> None:
        passed, lines, _ = self._gate({}, systemwide=preflight.FLG_APPLICATION_VERIFIER)
        self.assertFalse(passed)
        self.assertTrue(
            any("FLG_APPLICATION_VERIFIER" in line for line in lines), "\n".join(lines)
        )


class GpuOccupancyRecordsFailure(unittest.TestCase):
    """`nvidia-smi` on PATH is not the same fact as `nvidia-smi answered`."""

    def _record(self, returncode, stdout="", stderr=""):
        completed = subprocess.CompletedProcess(
            args=["nvidia-smi"], returncode=returncode, stdout=stdout, stderr=stderr
        )
        with mock.patch.object(preflight.shutil, "which", return_value="nvidia-smi"), \
                mock.patch.object(preflight.subprocess, "run", return_value=completed):
            return preflight.record_gpu_occupancy()

    def test_nonzero_exit_is_not_recorded_as_ok(self) -> None:
        lines, record = self._record(9, stderr="Failed to initialize NVML")
        self.assertEqual(record["status"], "error")
        self.assertIn("Failed to initialize NVML", record["error"])
        self.assertIn("9", record["error"])
        self.assertTrue(any("nvidia-smi failed" in line for line in lines))

    def test_successful_query_is_recorded_as_ok(self) -> None:
        _lines, record = self._record(0, stdout="1 %, 900 MiB, 24576 MiB, RTX 3090\n")
        self.assertEqual(record["status"], "ok")
        self.assertEqual(record["rows"], ["1 %, 900 MiB, 24576 MiB, RTX 3090"])

    def test_zero_rows_on_a_clean_exit_is_not_ok_either(self) -> None:
        """Exit 0 naming no GPU is still an absent measurement.

        This is the same defect as the nonzero-exit case reached by another
        route: `status: "ok"` with `rows: []` reads as "we asked and the
        machine is idle", when what happened is "we asked and learned nothing".
        """
        lines, record = self._record(0, stdout="   \n\n")
        self.assertEqual(record["status"], "unavailable")
        self.assertEqual(record["rows"], [])
        self.assertIn("no GPU rows", record["error"])
        self.assertTrue(any("not recorded" in line for line in lines))

    def test_the_record_never_gates_the_job(self) -> None:
        # It is a record, not a gate: a failed query must still not fail the run.
        _lines, record = self._record(9)
        self.assertEqual(record["status"], "error")


# --------------------------------------------------------------------------
# Linux GPU runner (gpu-linux-3080)
# --------------------------------------------------------------------------

#: Recorded from the runner's own loader (Vulkan Loader 1.3.275, Ubuntu 24.04)
#: via `VK_LOADER_DEBUG=layer,info vulkaninfo --summary`: the Linux format has no
#: `[Vulkan Loader]` marker and puts the message type in front instead.
_LINUX_CONTROL_TEXT = (
    "INFO:              Vulkan Loader Version 1.3.275\n"
    "LAYER:             Searching for implicit layer manifest files\n"
    "LAYER:                Found the following files:\n"
    "LAYER:                   /usr/share/vulkan/implicit_layer.d/VkLayer_MESA_device_select.json\n"
    'INFO | LAYER:      Insert instance layer "VK_LAYER_MESA_device_select" (libVkLayer_MESA_device_select.so)\n'
    "LAYER:                            Disable Env Var:  NODEVICE_SELECT\n"
)
_LINUX_CLEAN_TEXT = (
    "INFO:              Vulkan Loader Version 1.3.275\n"
    "LAYER:             Searching for implicit layer manifest files\n"
)


class LinuxLoaderFormat(unittest.TestCase):
    def setUp(self) -> None:
        patcher = mock.patch.object(preflight, "_is_windows", return_value=False)
        patcher.start()
        self.addCleanup(patcher.stop)

    def test_the_wider_linux_anchor_does_not_apply_under_the_windows_policy(self) -> None:
        # The Windows gate keeps its reviewed provenance anchor: Linux-shaped
        # lines must not influence a Windows verdict.
        with mock.patch.object(preflight, "_is_windows", return_value=True):
            self.assertEqual(preflight.parse_layer_report(_LINUX_CONTROL_TEXT), {})

    def test_the_linux_insert_line_is_parsed(self) -> None:
        layers = preflight.parse_layer_report(_LINUX_CONTROL_TEXT)
        self.assertEqual(list(layers), ["VK_LAYER_MESA_device_select"])
        self.assertEqual(layers["VK_LAYER_MESA_device_select"].chains, ("instance",))
        self.assertEqual(
            layers["VK_LAYER_MESA_device_select"].modules,
            ("libVkLayer_MESA_device_select.so",),
        )

    def test_unprefixed_text_still_cannot_spoof_a_linux_layer(self) -> None:
        spoof = 'Insert instance layer "VK_LAYER_EVIL" (evil.so)\n'
        self.assertEqual(preflight.parse_layer_report(spoof), {})

    def test_linux_debug_lines_count_as_loader_output(self) -> None:
        def fake_run(command, **kwargs):
            return _probe(_LINUX_CLEAN_TEXT)

        with mock.patch.object(preflight.subprocess, "run", side_effect=fake_run):
            result = preflight.run_probe("fake-probe", strip_disable=False)
        self.assertTrue(result.ok, result.error)
        self.assertGreater(result.loader_debug_lines, 0)


class LinuxVulkanLayerGate(unittest.TestCase):
    """On Linux the driver registers no implicit layers: the effective chain must be empty."""

    def _run(self, control: str, effective: str):
        def fake_run(command, **kwargs):
            env = kwargs.get("env") or {}
            stripped = preflight.LOADER_LAYERS_DISABLE_VAR not in env
            return _probe(control if stripped else effective)

        with mock.patch.object(preflight, "_is_windows", return_value=False):
            with mock.patch.object(preflight, "resolve_probe", return_value="fake-probe"):
                with mock.patch.dict(
                    preflight.os.environ,
                    {preflight.LOADER_LAYERS_DISABLE_VAR: preflight.LOADER_LAYERS_DISABLE_VALUE},
                ):
                    with mock.patch.object(preflight.subprocess, "run", side_effect=fake_run):
                        return preflight.check_vulkan_layers()

    def test_the_mesa_layer_stripped_by_its_opt_out_passes(self) -> None:
        ok, lines, _record = self._run(_LINUX_CONTROL_TEXT, _LINUX_CLEAN_TEXT)
        self.assertTrue(ok, "\n".join(lines))
        self.assertIn("VK_LAYER_MESA_device_select", "\n".join(lines))

    def test_a_layer_that_survives_the_disable_fails_and_is_named(self) -> None:
        ok, lines, _record = self._run(_LINUX_CONTROL_TEXT, _LINUX_CONTROL_TEXT)
        self.assertFalse(ok)
        self.assertIn("VK_LAYER_MESA_device_select", "\n".join(lines))

    def test_an_empty_control_still_fails_rather_than_passing_vacuously(self) -> None:
        ok, lines, _record = self._run(_LINUX_CLEAN_TEXT, _LINUX_CLEAN_TEXT)
        self.assertFalse(ok)
        self.assertIn("cannot discriminate", "\n".join(lines))

    def test_the_mesa_opt_out_is_part_of_the_declared_disable_set(self) -> None:
        self.assertIn(
            ("VK_LAYER_MESA_device_select", "NODEVICE_SELECT", "1"),
            preflight.LAYER_DISABLE_ENV,
        )

    def test_linux_expects_no_driver_layers_and_windows_still_does(self) -> None:
        with mock.patch.object(preflight, "_is_windows", return_value=False):
            self.assertEqual(preflight.expected_layers(), ())
            self.assertEqual(preflight.required_control_chains(), ("instance",))
        with mock.patch.object(preflight, "_is_windows", return_value=True):
            self.assertEqual(preflight.expected_layers(), preflight.EXPECTED_LAYERS)
            self.assertEqual(preflight.required_control_chains(), ("device", "instance"))


if __name__ == "__main__":
    unittest.main(verbosity=2)
