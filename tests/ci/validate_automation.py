#!/usr/bin/env python3
"""Local validation script for Gaussian Splatting CI automation."""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable


ROOT_DIR = Path(__file__).resolve().parents[2]


@dataclass(frozen=True)
class MarkerContract:
    issue_id: str
    description: str
    relative_path: str
    required_markers: tuple[str, ...]


ISSUE_CONTRACTS: tuple[MarkerContract, ...] = (
    MarkerContract(
        issue_id="ISSUE-041",
        # PR-11b-2: scripts/tools/run_painterly_regression.gd and its PAINTERLY_TEST_PASSED marker were
        # deleted with the screen-space painterly pass (it compiled painterly_resolve.glsl permutations for
        # the CPU demo scenes); the toggle smoke is what remains of the route.
        description="Painterly toggle smoke route is wired through CI evidence collection.",
        relative_path="tests/ci/collect_production_evidence.ps1",
        required_markers=(
            "tests/examples/godot/test_toggle_painterly.gd",
        ),
    ),
    MarkerContract(
        issue_id="ISSUE-042",
        description="Sort algorithm selection is driven through unified policy probes/traits.",
        relative_path="modules/gaussian_splatting/renderer/gpu_sorter.h",
        required_markers=(
            "struct SorterCapabilities",
            "struct PolicyProbe",
            "static PolicyDecision evaluate_auto_policy(",
        ),
    ),
    MarkerContract(
        issue_id="ISSUE-042",
        description="Factory auto-selection path continues to evaluate PolicyProbe inputs centrally.",
        relative_path="modules/gaussian_splatting/renderer/gpu_sorter.cpp",
        required_markers=(
            "PolicyDecision auto_decision = evaluate_auto_policy(",
            "_to_policy_probe(",
            "get_policy_probe(ALGORITHM_RADIX)",
        ),
    ),
    MarkerContract(
        issue_id="ISSUE-043",
        description="Theoretical complexity units/scaling assumptions stay documented in sorter contract comments.",
        relative_path="modules/gaussian_splatting/renderer/gpu_sorter.h",
        required_markers=(
            "The returned float is a unitless relative indicator (lower = fewer passes):",
            "These values do NOT reflect real-world throughput.",
            "virtual float get_theoretical_complexity() const = 0;",
        ),
    ),
    MarkerContract(
        issue_id="ISSUE-044",
        description="Clip blending guards prevent circular/self chains and enforce depth cap.",
        relative_path="modules/gaussian_splatting/animation/animation_state_machine.cpp",
        required_markers=(
            "if (p_clip_index == current_clip_index) {",
            "MAX_BLEND_CHAIN_DEPTH = 8",
            "if (blend_targets.size() >= MAX_BLEND_CHAIN_DEPTH) {",
        ),
    ),
    MarkerContract(
        issue_id="ISSUE-045",
        description="Incremental saver layout version is part of the serialized contract and validated on load.",
        relative_path="modules/gaussian_splatting/persistence/incremental_saver.h",
        required_markers=(
            "INCREMENTAL_SAVER_LAYOUT_VERSION",
            "Layout version tracks the on-disk struct layout of SplatChange / ChangeEntry.",
        ),
    ),
    MarkerContract(
        issue_id="ISSUE-045",
        description="Incremental saver read/write paths persist and enforce layout version.",
        relative_path="modules/gaussian_splatting/persistence/incremental_saver.cpp",
        required_markers=(
            "file->store_16(INCREMENTAL_SAVER_LAYOUT_VERSION);",
            "uint16_t layout_version = file->get_16();",
            "layout_version != INCREMENTAL_SAVER_LAYOUT_VERSION",
        ),
    ),
)


def check_godot_binary() -> tuple[bool, str | None]:
    """Check if Godot binary is available."""
    godot_binary = os.environ.get("GODOT_BINARY", "godot")

    try:
        result = subprocess.run(
            [godot_binary, "--version"],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        if result.returncode == 0:
            print(f"✅ Godot binary available: {result.stdout.strip()}")
            return True, godot_binary
        print(f"❌ Godot binary not working: {result.stderr}")
        return False, None
    except Exception as exc:
        print(f"❌ Godot binary not found: {exc}")
        return False, None


def check_test_files() -> tuple[bool, list[str]]:
    """Check that all required test files exist."""
    test_files = [
        "tests/ci/test_ply_loader_ci.gd",
        "tests/ci/test_ply_pipeline_ci.gd",
        "tests/ci/test_gpu_sorting_ci.gd",
        "tests/ci/run_baseline_qa.py",
    ]

    missing_files: list[str] = []
    for test_file in test_files:
        file_path = ROOT_DIR / test_file
        if file_path.exists():
            print(f"✅ Found: {test_file}")
        else:
            print(f"❌ Missing: {test_file}")
            missing_files.append(test_file)

    return len(missing_files) == 0, missing_files


def _load_text(path: Path) -> str | None:
    try:
        return path.read_text(encoding="utf-8")
    except OSError as exc:
        print(f"❌ Failed reading {path}: {exc}")
        return None


def _check_markers(text: str, markers: Iterable[str]) -> list[str]:
    missing = []
    for marker in markers:
        if marker not in text:
            missing.append(marker)
    return missing


def check_issue_contract_markers() -> tuple[bool, list[str]]:
    """Check static marker contracts for ISSUE-041..045."""
    failures: list[str] = []

    print("\n🔒 Validating issue marker contracts (ISSUE-041..045)...")
    for contract in ISSUE_CONTRACTS:
        file_path = ROOT_DIR / contract.relative_path
        text = _load_text(file_path)
        if text is None:
            failures.append(
                f"{contract.issue_id}: unable to read {contract.relative_path}"
            )
            continue

        missing_markers = _check_markers(text, contract.required_markers)
        if missing_markers:
            failures.append(
                f"{contract.issue_id}: {contract.relative_path} missing markers: "
                + ", ".join(repr(marker) for marker in missing_markers)
            )
            print(f"❌ {contract.issue_id} marker check failed: {contract.description}")
        else:
            print(f"✅ {contract.issue_id}: {contract.description}")

    return len(failures) == 0, failures


def test_individual_scripts(godot_binary: str) -> list[dict]:
    """Test individual CI scripts."""
    test_scripts = [
        ("tests/ci/test_ply_loader_ci.gd", "PLY Loader CI Test"),
        ("tests/ci/test_ply_pipeline_ci.gd", "PLY Pipeline CI Test"),
        ("tests/ci/test_gpu_sorting_ci.gd", "GPU Sorting CI Test"),
    ]

    results = []
    for script_path, test_name in test_scripts:
        print(f"\n🧪 Testing {test_name}...")
        try:
            cmd = [godot_binary, "--headless", "--script", script_path]
            result = subprocess.run(
                cmd,
                capture_output=True,
                text=True,
                timeout=60,
                cwd=ROOT_DIR,
                check=False,
            )

            success = result.returncode == 0
            status = "✅ PASS" if success else "❌ FAIL"
            print(f"   {status} (exit code: {result.returncode})")
            if not success and result.stderr:
                print(f"   Error: {result.stderr[:200]}...")

            results.append(
                {
                    "name": test_name,
                    "script": script_path,
                    "success": success,
                    "exit_code": result.returncode,
                    "stdout": result.stdout,
                    "stderr": result.stderr,
                }
            )
        except subprocess.TimeoutExpired:
            print("   ⏰ TIMEOUT (>60s)")
            results.append(
                {
                    "name": test_name,
                    "script": script_path,
                    "success": False,
                    "exit_code": -1,
                    "error": "Timeout",
                }
            )
        except Exception as exc:
            print(f"   💥 EXCEPTION: {exc}")
            results.append(
                {
                    "name": test_name,
                    "script": script_path,
                    "success": False,
                    "exit_code": -2,
                    "error": str(exc),
                }
            )

    return results


def test_baseline_qa_runner(godot_binary: str) -> dict:
    """Test the main baseline QA runner."""
    print("\n🎯 Testing Baseline QA Runner...")
    try:
        env = os.environ.copy()
        env["GODOT_BINARY"] = godot_binary
        cmd = [sys.executable, "tests/ci/run_baseline_qa.py", "--godot", godot_binary]
        result = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            timeout=120,
            cwd=ROOT_DIR,
            env=env,
            check=False,
        )

        success = result.returncode == 0
        status = "✅ PASS" if success else "❌ FAIL"
        print(f"   {status} (exit code: {result.returncode})")
        if not success:
            print(f"   Error output: {result.stderr[:300]}...")

        results_file = ROOT_DIR / "baseline_qa_results.json"
        if results_file.exists():
            print(f"   ✅ Results file created: {results_file}")
            try:
                data = json.loads(results_file.read_text(encoding="utf-8"))
                print(
                    "   📊 Test summary: "
                    f"{data.get('passed_tests', 0)}/{data.get('total_tests', 0)} passed"
                )
            except Exception as exc:
                print(f"   ⚠️ Could not parse results file: {exc}")
        else:
            print("   ⚠️ No results file created")

        return {
            "success": success,
            "exit_code": result.returncode,
            "stdout": result.stdout,
            "stderr": result.stderr,
        }
    except Exception as exc:
        print(f"   💥 EXCEPTION: {exc}")
        return {"success": False, "error": str(exc)}


REQUIRED_WORKFLOW_NAMES = frozenset(
    {
        "agentic_pr_gate.yml",
        "baseline_qa.yml",
        "gaussian_production_gates.yml",
        "gaussian_shader_validation.yml",
    }
)


#: Workflow events GitHub Actions recognises. A typo such as `on: pus` parses as
#: a perfectly good string, so treating arbitrary text as an execution signal
#: means a workflow that can never run passes validation.
#:
#: This is a hand-maintained list, which this repository normally distrusts --
#: but the event vocabulary belongs to GitHub, not to this tree, so there is
#: nothing here to derive it from. The trade is made fail-CLOSED on purpose: an
#: event GitHub adds later is rejected until someone adds it here, which is a
#: loud, one-line fix. The alternative -- accepting anything unknown -- is the
#: silent failure this check exists to prevent.
GITHUB_WORKFLOW_EVENTS = frozenset(
    {
        "branch_protection_rule", "check_run", "check_suite", "create", "delete",
        "deployment", "deployment_status", "discussion", "discussion_comment",
        "fork", "gollum", "issue_comment", "issues", "label", "merge_group",
        "milestone", "page_build", "project", "project_card", "project_column",
        "public", "pull_request", "pull_request_review",
        "pull_request_review_comment", "pull_request_target", "push",
        "registry_package", "release", "repository_dispatch", "schedule",
        "status", "watch", "workflow_call", "workflow_dispatch", "workflow_run",
    }
)


def _unknown_trigger_events(value: object) -> list[str]:
    """Event names in an `on:` value that GitHub Actions does not recognise."""
    if isinstance(value, str):
        names = [value]
    elif isinstance(value, list):
        names = [event for event in value if isinstance(event, str)]
    elif isinstance(value, dict):
        names = [event for event in value if isinstance(event, str)]
    else:
        return []
    return sorted({name.strip() for name in names if name.strip() not in GITHUB_WORKFLOW_EVENTS})


def _job_launcher_problem(job_body: dict) -> "str | None":
    """Why this job cannot launch, or None if it can.

    Key PRESENCE is not enough, which is what the first version of this check
    got wrong: `runs-on:` with a YAML null value, or `runs-on: []`, satisfies
    `"runs-on" in job_body` while naming no runner at all, leaving a workflow
    inert with the validator green.
    """
    has_runs_on = "runs-on" in job_body
    has_uses = "uses" in job_body
    if has_runs_on and has_uses:
        return "declares both runs-on and uses; a job is one or the other"
    if has_uses:
        uses = job_body["uses"]
        if not isinstance(uses, str) or not uses.strip():
            return f"uses is {uses!r}, which names no reusable workflow"
        return None
    if has_runs_on:
        runs_on = job_body["runs-on"]
        if isinstance(runs_on, str):
            return None if runs_on.strip() else "runs-on is an empty string"
        if isinstance(runs_on, list):
            if not runs_on:
                return "runs-on is an empty list, which selects no runner"
            if not all(isinstance(label, str) and label.strip() for label in runs_on):
                return f"runs-on has a non-label entry: {runs_on!r}"
            return None
        if isinstance(runs_on, dict):
            # The `group:` / `labels:` form. Non-emptiness is not enough: a
            # mapping of unrelated keys, or `labels: []`, selects no runner while
            # satisfying a bare truthiness test.
            unknown = sorted(set(runs_on) - {"group", "labels"})
            if unknown:
                return f"runs-on mapping has unrecognised field(s): {', '.join(unknown)}"
            group = runs_on.get("group")
            labels = runs_on.get("labels")
            if "group" in runs_on and not (isinstance(group, str) and group.strip()):
                return f"runs-on group is {group!r}, which names no runner group"
            if "labels" in runs_on:
                if isinstance(labels, str):
                    if not labels.strip():
                        return "runs-on labels is an empty string"
                elif isinstance(labels, list):
                    if not labels or not all(
                        isinstance(label, str) and label.strip() for label in labels
                    ):
                        return f"runs-on labels is {labels!r}, which selects no runner"
                else:
                    return f"runs-on labels is {labels!r}, which selects no runner"
            if "group" not in runs_on and "labels" not in runs_on:
                return "runs-on mapping declares neither group nor labels"
            return None
        return f"runs-on is {runs_on!r}, which selects no runner"
    return "neither runs-on nor uses"


def _has_nonempty_workflow_trigger(value: object) -> bool:
    """Return whether a GitHub Actions `on` value declares at least one event."""
    if isinstance(value, str):
        return bool(value.strip())
    if isinstance(value, list):
        return bool(value) and all(
            isinstance(event, str) and bool(event.strip()) for event in value
        )
    if isinstance(value, dict):
        return bool(value) and all(
            isinstance(event, str) and bool(event.strip()) for event in value
        )
    return False


def _github_actions_loader(yaml_module: object) -> type:
    """Preserve the literal `on` key while retaining all other safe scalar types."""
    safe_loader = yaml_module.SafeLoader  # type: ignore[attr-defined]
    bool_tag = "tag:yaml.org,2002:bool"
    string_tag = "tag:yaml.org,2002:str"

    class GitHubActionsLoader(safe_loader):
        def construct_mapping(self, node: object, deep: bool = False) -> object:
            # GitHub Actions follows YAML 1.2 for its reserved `on` mapping key,
            # while PyYAML resolves that YAML 1.1 spelling as boolean True.
            # Retag only mapping keys; scalar values keep SafeLoader's null,
            # boolean, numeric, sequence, and mapping types.
            seen: set = set()
            for key_node, _value_node in node.value:  # type: ignore[attr-defined]
                if key_node.tag == bool_tag and key_node.value.lower() == "on":
                    key_node.tag = string_tag
                # PyYAML silently keeps the LAST of duplicate mapping keys, so a
                # workflow with two `on:` or two `jobs:` blocks parses cleanly
                # here while GitHub Actions rejects the document outright -- the
                # workflow disappears and every check below still passes.
                key = getattr(key_node, "value", None)
                if key in seen:
                    raise ValueError(f"duplicate mapping key {key!r}")
                seen.add(key)
            return super().construct_mapping(node, deep=deep)

    return GitHubActionsLoader


def check_ci_workflow() -> bool:
    """Parse every workflow GitHub Actions discovers, failing closed on absence."""
    try:
        import yaml  # type: ignore
    except ImportError as exc:
        print(f"❌ PyYAML is required for CI workflow validation: {exc}")
        print(
            "   Install the pinned automation dependencies from "
            "tests/ci/requirements-automation.txt"
        )
        return False

    workflow_dir = ROOT_DIR / ".github" / "workflows"
    try:
        workflow_files = sorted(
            path
            for path in workflow_dir.iterdir()
            if path.is_file() and path.suffix in {".yml", ".yaml"}
        )
    except OSError as exc:
        print(f"❌ Cannot enumerate CI workflow directory {workflow_dir}: {exc}")
        return False

    if not workflow_files:
        print("❌ No GitHub Actions workflow files found")
        return False

    discovered_names = {path.name for path in workflow_files}
    missing_required = sorted(REQUIRED_WORKFLOW_NAMES - discovered_names)
    success = not missing_required
    for name in missing_required:
        print(f"❌ Missing required CI workflow file: .github/workflows/{name}")

    for workflow_file in workflow_files:
        relative = workflow_file.relative_to(ROOT_DIR).as_posix()
        print(f"✅ CI workflow file exists: {relative}")
        try:
            # PyYAML's YAML 1.1 resolver converts an unquoted top-level `on` key
            # to boolean True. The narrow loader preserves that key while SafeLoader
            # retains null/bool/number value types for fail-closed trigger checks.
            document = yaml.load(
                workflow_file.read_text(encoding="utf-8"),
                Loader=_github_actions_loader(yaml),
            )
        except Exception as exc:
            print(f"❌ CI workflow YAML is invalid ({relative}): {exc}")
            success = False
            continue

        if not isinstance(document, dict):
            print(f"❌ CI workflow root must be a mapping: {relative}")
            success = False
            continue

        jobs = document.get("jobs")
        if not isinstance(jobs, dict) or not jobs:
            print(f"❌ CI workflow must define a non-empty jobs mapping: {relative}")
            success = False
            continue

        # A non-empty `jobs` mapping is not the same as an executable workflow.
        # A job body truncated to `null` or `{}`, or one carrying only metadata
        # (a name, a timeout) with neither `runs-on` nor a reusable-workflow
        # `uses`, leaves the OUTER mapping populated while GitHub Actions can run
        # nothing -- so a workflow could lose its entire executable definition
        # while this required validator stayed green. Verified before fixing: two
        # such workflows both reported "YAML workflow structure valid".
        hollow_jobs = []
        for job_name, job_body in jobs.items():
            if not isinstance(job_body, dict):
                hollow_jobs.append(f"{job_name} (body is {type(job_body).__name__})")
                continue
            problem = _job_launcher_problem(job_body)
            if problem is not None:
                hollow_jobs.append(f"{job_name} ({problem})")
        if hollow_jobs:
            print(
                f"❌ CI workflow job is not executable: {relative}: "
                + ", ".join(sorted(hollow_jobs))
                + " -- a job needs `runs-on` (or `uses` for a reusable workflow); "
                "a populated jobs mapping alone does not make a workflow runnable"
            )
            success = False
            continue

        if not _has_nonempty_workflow_trigger(document.get("on")):
            print(f"❌ CI workflow must define a non-empty top-level on trigger: {relative}")
            success = False
            continue

        unknown_events = _unknown_trigger_events(document.get("on"))
        if unknown_events:
            print(
                f"❌ CI workflow declares unrecognised trigger event(s): {relative}: "
                + ", ".join(unknown_events)
                + " -- GitHub Actions runs nothing for an event it does not know, so a "
                "typo here is a workflow that silently never fires"
            )
            success = False
            continue

        print(f"✅ YAML workflow structure valid: {relative}")

    return success


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Validate Gaussian Splatting CI automation scripts.")
    parser.add_argument(
        "--contracts-only",
        action="store_true",
        help="Run static contract/file/workflow checks only (skip Godot runtime script execution).",
    )
    return parser.parse_args()


def main() -> bool:
    """Main validation workflow."""
    args = parse_args()
    print("=== Baseline QA Automation Validation ===")

    print("\n1. Checking prerequisites and contracts...")
    files_available, missing_files = check_test_files()
    ci_valid = check_ci_workflow()
    contract_valid, contract_failures = check_issue_contract_markers()

    if not files_available:
        print(f"\n❌ VALIDATION FAILED: Missing test files: {missing_files}")
        return False
    if not ci_valid:
        print("\n❌ VALIDATION FAILED: CI workflow issues")
        return False
    if not contract_valid:
        print("\n❌ VALIDATION FAILED: Issue marker contract checks failed")
        for failure in contract_failures:
            print(f"   - {failure}")
        return False

    print("\n✅ Static prerequisites and contracts satisfied")

    if args.contracts_only:
        print("\n=== Validation Summary ===")
        print("Mode: contracts-only")
        print("Result: PASS")
        return True

    print("\n2. Checking Godot binary...")
    godot_available, godot_binary = check_godot_binary()
    if not godot_available or godot_binary is None:
        print("\n❌ VALIDATION FAILED: Godot binary not available")
        print("💡 Install Godot or set GODOT_BINARY environment variable")
        return False

    print("\n3. Testing individual CI scripts...")
    script_results = test_individual_scripts(godot_binary)
    script_failures = [result for result in script_results if not result["success"]]
    if script_failures:
        print(f"\n⚠️ {len(script_failures)} individual script(s) failed")
        for failure in script_failures:
            print(f"   - {failure['name']}: {failure.get('error', 'Failed')}")
    else:
        print("\n✅ All individual scripts passed")

    print("\n4. Testing baseline QA runner...")
    runner_result = test_baseline_qa_runner(godot_binary)
    if runner_result["success"]:
        print("\n✅ Baseline QA runner passed")
    else:
        print(f"\n⚠️ Baseline QA runner failed: {runner_result.get('error', 'Unknown error')}")

    print("\n=== Validation Summary ===")
    total_tests = len(script_results) + 1
    passed_tests = sum(1 for result in script_results if result["success"]) + (
        1 if runner_result["success"] else 0
    )
    failed_tests = total_tests - passed_tests

    print(f"Total Tests: {total_tests}")
    print(f"Passed: {passed_tests}")
    print(f"Failed: {failed_tests}")

    if failed_tests == 0:
        print("\n🎉 ALL VALIDATION TESTS PASSED!")
        print("✅ Baseline QA automation is ready for CI")
        return True

    print(f"\n⚠️ {failed_tests} validation test(s) failed")
    print("💡 Check individual test outputs for details")
    print("💡 Some failures may be expected in environments without full GPU support")
    return False


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
