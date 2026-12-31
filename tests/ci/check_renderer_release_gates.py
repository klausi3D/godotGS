#!/usr/bin/env python3
"""Validate renderer evidence and public-alpha release gate contracts."""

from __future__ import annotations

import argparse
import collections
import datetime as _dt
import fnmatch
import hashlib
import importlib.util
import json
import math
import re
import subprocess
import sys
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Iterable


ROOT = Path(__file__).resolve().parents[2]
DEFAULT_MANIFEST = ROOT / "docs" / "reference" / "renderer_release_gate_manifest.json"
TEST_CASE_RE = re.compile(r'TEST_CASE\("([^"]*\[RequiresGPU\][^"]*)"')
TAG_RE = re.compile(r"\[([^\]]+)\]")
PUBLIC_ALPHA_REQUIRED_FLAGS = (
    "disallow_path_filter_downgrade",
    "disallow_manual_downgrade",
    "disallow_missing_gpu_runner_downgrade",
    "disallow_open_world_advisory_only",
)
PREFERRED_ISSUE_CLASSIFICATIONS = (
    "blocking",
    "accepted_alpha_limitation",
    "deferred",
)
UNSUPPORTED_WORKFLOW_CLAIMS = (
    "must_enforce_readiness",
    "manual_input_may_disable",
    "path_filter_may_disable",
    "linux_only_release_allowed",
    "unmatched_release_files_allowed",
)
EXPECTED_WORKFLOW_ENFORCEMENT_SCOPE = "workflow-presence-and-required-job-markers"


def _load_json(path: Path) -> Any:
    with path.open("r", encoding="utf-8") as fh:
        return json.load(fh)


def _repo_path(root: Path, value: str) -> Path:
    return root / value


def _repo_relative_path(root: Path, value: Any, label: str) -> tuple[Path | None, list[str]]:
    if not isinstance(value, str) or not value.strip():
        return None, [f"{label} must be a non-empty repo-relative path"]
    path = Path(value)
    if path.is_absolute():
        return None, [f"{label} must be repo-relative: {value}"]
    if ".." in path.parts:
        return None, [f"{label} must not escape the repository: {value}"]

    candidate = (root / path).resolve()
    repo_root = root.resolve()
    try:
        candidate.relative_to(repo_root)
    except ValueError:
        return None, [f"{label} must stay inside the repository: {value}"]
    return candidate, []


def _repo_relative_path_exists(root: Path, value: Any, label: str) -> list[str]:
    path, failures = _repo_relative_path(root, value, label)
    if failures:
        return failures
    if path is None or not path.exists():
        return [f"{label} missing: {value}"]
    return []


def _extract_requires_gpu_tests(root: Path) -> list[dict[str, Any]]:
    tests_root = root / "modules" / "gaussian_splatting" / "tests"
    tests: list[dict[str, Any]] = []
    for path in sorted(tests_root.rglob("*")):
        if path.suffix not in {".h", ".cpp"}:
            continue
        try:
            text = path.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        for match in TEST_CASE_RE.finditer(text):
            name = match.group(1)
            body = _test_case_body(text, match.end())
            tests.append(
                {
                    "path": path.relative_to(root).as_posix(),
                    "line": text[: match.start()].count("\n") + 1,
                    "name": name,
                    "tags": TAG_RE.findall(name),
                    # None when the body cannot be delimited: hashed as a sentinel that no real body produces, so an
                    # unparseable case moves the digest instead of hashing as an empty body.
                    "body_sha256": (
                        hashlib.sha256(_normalize_cpp_body(body).encode("utf-8")).hexdigest() if body is not None else None
                    ),
                }
            )
    return tests


# Audit 2026-12-13 (Lane H, A4-7): the snapshot hashed each case's path and name only, so gutting a case's body, or
# rewriting what it asserts under the same name, left the digest - and the manifest's claim about the GPU corpus -
# unchanged. Each row now carries the case's tags (explicitly, though they are also part of the name) and the sha256 of
# its normalized body. An inventory hash is still not behaviour identity: a moved digest says "this corpus changed and
# needs fresh execution evidence", never "this corpus passed".
REQUIRES_GPU_SNAPSHOT_ROW_FORMAT = "path\\tname\\ttags\\tsha256(normalized body)"
# V2 (refactoring plan 2026-12-24): the rows themselves, one line per case and sorted, live in a file of their own instead
# of one count and one hash in the manifest. The check is the same (every added, removed, renamed, retagged or rewritten
# case fails it) and it names the cases that changed; two PRs that each change their own cases touch different lines, so
# git merges them. The history the manifest used to carry is in git log.
REQUIRES_GPU_ROWS_HEADER = (
    "# [RequiresGPU] doctest cases, one per line: path, name, tags, sha256 of the normalized body (tab-separated, sorted).\n"
    "# Regenerate with: python tests/ci/check_renderer_release_gates.py --write-requires-gpu-rows\n"
)
BODY_NOT_DELIMITED = "<body-not-delimited>"


def _test_case_body(text: str, start: int) -> str | None:
    """The text between the braces of the TEST_CASE body that follows ``start``; None when it cannot be delimited.

    Skips string and character literals and comments, so a brace inside them never ends the body.
    """
    index = text.find("{", start)
    if index < 0:
        return None
    depth = 0
    i = index
    length = len(text)
    while i < length:
        ch = text[i]
        if ch == "/" and text.startswith("//", i):
            end = text.find("\n", i)
            i = length if end < 0 else end
            continue
        if ch == "/" and text.startswith("/*", i):
            end = text.find("*/", i + 2)
            if end < 0:
                return None
            i = end + 2
            continue
        if ch == "R" and text.startswith('R"', i):
            open_paren = text.find("(", i + 2)
            if open_paren < 0:
                return None
            delimiter = text[i + 2 : open_paren]
            end = text.find(")" + delimiter + '"', open_paren)
            if end < 0:
                return None
            i = end + len(delimiter) + 2
            continue
        if ch in "\"'":
            j = i + 1
            while j < length and text[j] != ch:
                j += 2 if text[j] == "\\" else 1
            if j >= length:
                return None
            i = j + 1
            continue
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return text[index + 1 : i]
        i += 1
    return None


def _normalize_cpp_body(body: str) -> str:
    """Comments removed and whitespace runs collapsed, so reformatting or re-commenting a body leaves its hash."""
    out: list[str] = []
    i = 0
    length = len(body)
    while i < length:
        ch = body[i]
        if ch == "/" and body.startswith("//", i):
            end = body.find("\n", i)
            i = length if end < 0 else end
            out.append(" ")
            continue
        if ch == "/" and body.startswith("/*", i):
            end = body.find("*/", i + 2)
            i = length if end < 0 else end + 2
            out.append(" ")
            continue
        if ch in "\"'":
            j = i + 1
            while j < length and body[j] != ch:
                j += 2 if body[j] == "\\" else 1
            out.append(body[i : j + 1])
            i = j + 1
            continue
        out.append(ch)
        i += 1
    return re.sub(r"\s+", " ", "".join(out)).strip()


def _requires_gpu_rows(tests: Iterable[dict[str, Any]]) -> list[str]:
    """One row per case (path, name, tags, body hash; tab-separated), sorted so that the file merges by case."""
    return sorted(
        "\t".join(
            (
                item["path"],
                item["name"],
                ",".join(item.get("tags", [])),
                item.get("body_sha256") or BODY_NOT_DELIMITED,
            )
        )
        for item in tests
    )


def _render_requires_gpu_rows(rows: Iterable[str]) -> str:
    return REQUIRES_GPU_ROWS_HEADER + "".join(row + "\n" for row in rows)


def _read_requires_gpu_rows(path: Path) -> list[str]:
    """The recorded rows in file order; comment and blank lines are not rows."""
    return [line for line in path.read_text(encoding="utf-8").splitlines() if line and not line.startswith("#")]


def _load_gpu_harness_batches(root: Path, script_rel: str) -> dict[str, tuple[str, ...]]:
    script, failures = _repo_relative_path(root, script_rel, "gpu_harness_policy.script")
    if failures or script is None:
        raise RuntimeError("; ".join(failures))
    spec = importlib.util.spec_from_file_location("godotgs_gpu_harness_contract", script)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Unable to import {script_rel}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return {batch.name: tuple(batch.filters) for batch in module.BATCHES}


def _filter_matches(filter_pattern: str, test_name: str) -> bool:
    """Match a doctest --test-case pattern against a test-case name.

    #329: this used `fnmatch.fnmatchcase`, which is NOT doctest's grammar.
    doctest treats only `*` and `?` as special (see doctest's wildcard matcher);
    `fnmatch` additionally treats `[...]` as a character class. Every doctest
    name here is bracket-heavy ("[GaussianSplatting][Node][RequiresGPU] ..."),
    so the two disagree badly: under fnmatch the Integration, OutputCompositor
    and TileRenderer batches each matched 0 tests while really matching 2, 3
    and 3. That silently under-counts `minimum_test_cases`, so promoting any
    of those batches to REQUIRED would have failed the gate with a bogus
    "matches 0 tests".

    It also forced batch authors to contort their filters into bracket-free
    phrases purely to keep fnmatch and doctest agreeing (see the comments on
    the RendererPipeline / Lifetime batches). With real doctest semantics a
    filter can just say what it means.
    """
    regex = "".join(
        ".*" if ch == "*" else ("." if ch == "?" else re.escape(ch))
        for ch in filter_pattern
    )
    return re.fullmatch(regex, test_name, re.DOTALL) is not None


def _is_broad_required_filter(filter_pattern: str) -> bool:
    compact = filter_pattern.replace("*", "").replace("?", "")
    return compact in {"[RequiresGPU]", "][RequiresGPU]", "RequiresGPU"}


def _tracked_actual_pngs(root: Path) -> list[str]:
    try:
        result = subprocess.run(
            ["git", "ls-files", "tests/visual_baselines/*.actual.png", "tests/visual_baselines/**/*.actual.png"],
            cwd=root,
            text=True,
            capture_output=True,
            check=False,
        )
        if result.returncode == 0:
            return [line for line in result.stdout.splitlines() if line.strip()]
    except OSError:
        pass
    return [p.relative_to(root).as_posix() for p in (root / "tests" / "visual_baselines").rglob("*.actual.png")]


def _deferred_requires_gpu_tests(
    manifest: dict[str, Any],
    tests: Iterable[dict[str, Any]],
) -> list[dict[str, Any]]:
    # #329: deferral used to be purely tag-based ("every [SceneTree] or
    # [Importer] RequiresGPU case is deferred"). That is no longer true: the
    # [SceneTree] corpus now runs in the NodeSceneTree / WorldSceneTree /
    # SceneDirectorSceneTree batches of run_gpu_harness.py, and only the
    # individually-broken cases are still deferred.
    #
    # So the deferred set is the union of:
    #   * tag-based deferral   (deferred_tags_any)   — a whole family that
    #     cannot run at all; [Importer] is the only remaining one, and
    #   * name-based deferral  (deferred_test_names_any) — individual cases
    #     carved out of an otherwise-running batch via BatchSpec.excludes.
    #
    # Keeping both means "which tests are deferred" has exactly one machine-
    # readable answer, instead of living in a Python comment that drifts (this
    # issue's original defect: a comment claiming 26 while the truth was 28).
    snapshot = manifest.get("requires_gpu_test_snapshot", {})
    deferred_tags = set(snapshot.get("deferred_tags_any", []))
    deferred_names = set(snapshot.get("deferred_test_names_any", []))
    return [
        item
        for item in tests
        if deferred_tags.intersection(item["tags"]) or item["name"] in deferred_names
    ]


def _validate_manifest_basics(root: Path, manifest: dict[str, Any]) -> list[str]:
    failures: list[str] = []

    if manifest.get("schema_version") != 1:
        failures.append("manifest schema_version must be 1")

    for ref in manifest.get("references", []):
        failures.extend(_repo_relative_path_exists(root, ref, "reference path"))

    known_limitations = manifest.get("known_limitations_page")
    if not known_limitations:
        failures.append("known limitations page is missing")
    else:
        known_limitations_failures = _repo_relative_path_exists(root, known_limitations, "known limitations page")
        if known_limitations_failures:
            failures.append("known limitations page is missing")
            failures.extend(known_limitations_failures)

    return failures


def _validate_public_alpha_predicate(manifest: dict[str, Any]) -> list[str]:
    failures: list[str] = []
    predicate = manifest.get("public_alpha_predicate", {})
    for flag in PUBLIC_ALPHA_REQUIRED_FLAGS:
        if predicate.get(flag) is not True:
            failures.append(f"public_alpha_predicate.{flag} must be true")
    allowed = predicate.get("required_issue_query", {}).get("allowed_classifications", [])
    if not isinstance(allowed, list) or set(allowed) != set(PREFERRED_ISSUE_CLASSIFICATIONS):
        failures.append(
            "public_alpha_predicate.required_issue_query.allowed_classifications must be "
            f"{list(PREFERRED_ISSUE_CLASSIFICATIONS)!r}"
        )
    return failures


def _manifest_issue_classifications(manifest: dict[str, Any]) -> dict[str, dict[str, Any]]:
    ledger = manifest.get("public_alpha_issue_ledger", {})
    tracked = ledger.get("tracked_issues", []) if isinstance(ledger, dict) else []
    classifications: dict[str, dict[str, Any]] = {}
    for issue in tracked:
        if not isinstance(issue, dict):
            continue
        number = issue.get("number")
        if number is None:
            continue
        classifications[str(number)] = issue
    return classifications


def _validate_issue_evidence_requirements(number: Any, classification: dict[str, Any]) -> list[str]:
    evidence_required = classification.get("evidence_required")
    if not isinstance(evidence_required, list) or not evidence_required:
        return [f"candidate issue #{number} classification missing evidence_required"]
    if any(not isinstance(item, str) or not item.strip() for item in evidence_required):
        return [f"candidate issue #{number} evidence_required entries must be non-empty strings"]
    return []


def _validate_public_alpha_issue_ledger(root: Path, manifest: dict[str, Any]) -> list[str]:
    ledger = manifest.get("public_alpha_issue_ledger")
    if not isinstance(ledger, dict):
        return ["public_alpha_issue_ledger must be a JSON object"]

    failures: list[str] = []
    allowed = ledger.get("allowed_statuses", [])
    if not isinstance(allowed, list) or set(allowed) != set(PREFERRED_ISSUE_CLASSIFICATIONS):
        failures.append(
            "public_alpha_issue_ledger.allowed_statuses must be "
            f"{list(PREFERRED_ISSUE_CLASSIFICATIONS)!r}"
        )

    tracked = ledger.get("tracked_issues", [])
    if not isinstance(tracked, list) or not tracked:
        failures.append("public_alpha_issue_ledger.tracked_issues must be a non-empty list")
        tracked = []

    seen: set[Any] = set()
    for issue in tracked:
        if not isinstance(issue, dict):
            failures.append(f"public_alpha_issue_ledger issue must be a JSON object: {issue!r}")
            continue
        number = issue.get("number")
        if not isinstance(number, int) or number <= 0:
            failures.append(f"public_alpha_issue_ledger issue number must be positive integer: {issue!r}")
            continue
        if number in seen:
            failures.append(f"public_alpha_issue_ledger duplicate issue #{number}")
        seen.add(number)

        status = issue.get("status")
        if status not in PREFERRED_ISSUE_CLASSIFICATIONS:
            failures.append(f"public_alpha_issue_ledger issue #{number} has invalid status {status!r}")
            continue
        for field in ("title", "goal"):
            if not issue.get(field):
                failures.append(f"public_alpha_issue_ledger issue #{number} missing {field}")
        failures.extend(_validate_issue_evidence_requirements(number, issue))
        if status == "accepted_alpha_limitation":
            failures.extend(_candidate_issue_accepted_limitation_failures(root, manifest, str(number), issue))
        if status == "deferred" and not issue.get("rationale"):
            failures.append(f"public_alpha_issue_ledger issue #{number} deferred classification missing rationale")

    return failures


def _validate_external_status_check_policy(manifest: dict[str, Any]) -> list[str]:
    policy = manifest.get("external_status_check_policy")
    if not isinstance(policy, dict):
        return ["external_status_check_policy must be a JSON object"]

    failures: list[str] = []
    required_status_checks = policy.get("branch_protection_required_status_checks", [])
    public_alpha_status_checks = policy.get("required_for_public_alpha", [])
    if not isinstance(required_status_checks, list):
        return ["external_status_check_policy.branch_protection_required_status_checks must be a list"]
    if not isinstance(public_alpha_status_checks, list):
        return ["external_status_check_policy.required_for_public_alpha must be a list"]
    for field, checks in (
        ("branch_protection_required_status_checks", required_status_checks),
        ("required_for_public_alpha", public_alpha_status_checks),
    ):
        for index, check in enumerate(checks):
            if not isinstance(check, str) or not check:
                failures.append(f"external_status_check_policy.{field}[{index}] must be a non-empty string")
    required_contexts = {check for check in required_status_checks if isinstance(check, str)}
    public_alpha_required = {check for check in public_alpha_status_checks if isinstance(check, str)}
    non_blocking = policy.get("non_blocking_checks", [])
    if not isinstance(non_blocking, list):
        return ["external_status_check_policy.non_blocking_checks must be a list"]

    qlty_non_blocking = False
    qlty_required = "qlty check" in required_contexts or "qlty check" in public_alpha_required
    for check in non_blocking:
        if not isinstance(check, dict):
            failures.append(f"external non-blocking check must be a JSON object: {check!r}")
            continue
        context = check.get("context")
        if not isinstance(context, str) or not context:
            failures.append(f"external non-blocking check context must be a non-empty string: {check!r}")
            continue
        if context == "qlty check":
            qlty_non_blocking = True
        if context in required_contexts or context in public_alpha_required or check.get("required_for_public_alpha") is True:
            failures.append(f"external check {context!r} cannot be both non-blocking and public-alpha required")
        if check.get("classification") != "deferred":
            failures.append(f"external non-blocking check {context!r} must use deferred classification")
        for field in ("issue", "reason", "decision_evidence", "local_gate_behavior"):
            if not check.get(field):
                failures.append(f"external non-blocking check {context!r} missing {field}")
    if not qlty_non_blocking and not qlty_required:
        failures.append("external_status_check_policy must classify qlty check as required or non-blocking")
    return failures


def _validate_requires_gpu_snapshot(
    root: Path,
    manifest: dict[str, Any],
    tests: Iterable[dict[str, Any]],
) -> list[str]:
    failures: list[str] = []
    test_list = list(tests)
    snapshot = manifest.get("requires_gpu_test_snapshot", {})
    if snapshot.get("row_format") != REQUIRES_GPU_SNAPSHOT_ROW_FORMAT:
        # Rows recorded in another format cannot be compared; they must be re-derived, not trusted.
        failures.append(
            f"RequiresGPU test snapshot row_format is {snapshot.get('row_format')!r}, "
            f"expected {REQUIRES_GPU_SNAPSHOT_ROW_FORMAT!r}: re-derive the snapshot"
        )
    undelimited = [f"{item['path']}:{item.get('line')}" for item in test_list if not item.get("body_sha256")]
    if undelimited:
        failures.append("RequiresGPU test bodies that cannot be delimited (fail closed): " + ", ".join(undelimited))
    unsafe = [f"{item['path']}:{item.get('line')}" for item in test_list if any(c in item["name"] for c in "\t\r\n")]
    if unsafe:
        # A tab or line break in a name would split or join rows; fail closed instead of comparing shifted fields.
        failures.append("RequiresGPU test names with a tab or line break (fail closed): " + ", ".join(unsafe))
    rows_rel = snapshot.get("rows_file")
    rows_path, path_failures = _repo_relative_path(root, rows_rel, "requires_gpu_test_snapshot.rows_file")
    if path_failures or rows_path is None:
        failures.extend(path_failures or ["requires_gpu_test_snapshot.rows_file missing"])
        return failures
    try:
        recorded = _read_requires_gpu_rows(rows_path)
    except (OSError, UnicodeDecodeError) as exc:
        failures.append(f"RequiresGPU test rows file {rows_rel} unreadable: {exc}")
        return failures
    current = _requires_gpu_rows(test_list)
    if recorded != current:
        recorded_set, current_set = collections.Counter(recorded), collections.Counter(current)
        added = sorted((current_set - recorded_set).elements())
        removed = sorted((recorded_set - current_set).elements())
        detail = [f"  + {row}" for row in added[:20]] + [f"  - {row}" for row in removed[:20]]
        if not added and not removed:
            detail = ["  (same rows, but the file is not sorted: regenerate it)"]
        failures.append(
            f"RequiresGPU test snapshot drift: {rows_rel} records {len(recorded)} cases, the tree has {len(current)} "
            f"({len(added)} new or changed, {len(removed)} gone or changed); regenerate with --write-requires-gpu-rows "
            "and review the diff:\n" + "\n".join(detail)
        )

    deferred = _deferred_requires_gpu_tests(manifest, test_list)
    if len(deferred) != snapshot.get("deferred_count"):
        failures.append(
            f"deferred RequiresGPU count drift: current={len(deferred)} "
            f"manifest={snapshot.get('deferred_count')}"
        )
    if deferred and snapshot.get("closure_policy", "").find("blocks") < 0:
        failures.append("deferred RequiresGPU tests must be declared closure blockers")
    return failures


def _validate_deferred_requires_gpu_waivers(
    root: Path,
    manifest: dict[str, Any],
    *,
    now_utc: _dt.datetime | None = None,
) -> list[str]:
    """Validate waiver ownership and enforce expiry against a policy clock.

    `now_utc` is injectable so tests prove both sides of the boundary without
    depending on the wall clock. Production callers omit it and use the current
    UTC time. A malformed expiry fails closed rather than becoming permanent.
    """
    policy_now = _to_utc_aware(now_utc or _dt.datetime.now(_dt.timezone.utc))
    failures: list[str] = []
    for waiver in manifest.get("deferred_requires_gpu_waivers", []):
        for field in ("test_name", "issue_url", "owner", "expires_utc", "risk", "mitigation", "docs_path"):
            if not waiver.get(field):
                failures.append(f"deferred waiver missing {field}: {waiver!r}")
        expires_raw = waiver.get("expires_utc")
        expires = _parse_time(expires_raw) if isinstance(expires_raw, str) else None
        if expires is None:
            failures.append(
                f"deferred waiver has unparseable expires_utc {expires_raw!r}: {waiver!r}"
            )
        elif expires.tzinfo is None or expires.utcoffset() is None:
            failures.append(
                f"deferred waiver expires_utc must include a UTC offset {expires_raw!r}: {waiver!r}"
            )
        elif _to_utc_aware(expires) <= policy_now:
            failures.append(
                f"deferred waiver EXPIRED on {expires_raw}: {waiver.get('test_name', '?')!r}; "
                "restore GPU coverage or renew the waiver with fresh justification"
            )
        docs_path = waiver.get("docs_path")
        if docs_path:
            failures.extend(_repo_relative_path_exists(root, docs_path, f"deferred waiver docs_path {docs_path}"))
    return failures


def _required_gpu_batch_filter_failures(name: Any, filters: tuple[str, ...]) -> list[str]:
    failures: list[str] = []
    for pattern in filters:
        if _is_broad_required_filter(pattern):
            failures.append(f"required GPU batch {name} uses broad filter: {pattern}")
    return failures


def _required_gpu_batch_match_failures(
    batch: dict[str, Any],
    name: Any,
    filters: tuple[str, ...],
    test_names: list[str],
) -> list[str]:
    matched = [case for case in test_names if any(_filter_matches(pattern, case) for pattern in filters)]
    if len(matched) < int(batch.get("minimum_test_cases", 1)):
        return [f"required GPU batch {name} matches {len(matched)} tests"]
    return []


def _required_gpu_batch_reference_failures(
    root: Path,
    batch: dict[str, Any],
    name: Any,
) -> list[str]:
    failures: list[str] = []
    for ref in batch.get("reference_artifacts", []):
        ref_failures = _repo_relative_path_exists(root, ref, f"required GPU batch {name} reference")
        for failure in ref_failures:
            if "missing" in failure:
                failures.append(f"required GPU batch {name} reference missing: {ref}")
            else:
                failures.append(f"required GPU batch {name} reference invalid: {failure}")
    return failures


def _validate_required_gpu_batch(
    root: Path,
    batch: dict[str, Any],
    name: Any,
    filters: tuple[str, ...],
    test_names: list[str],
) -> list[str]:
    failures: list[str] = []
    failures.extend(_required_gpu_batch_filter_failures(name, filters))
    failures.extend(_required_gpu_batch_match_failures(batch, name, filters, test_names))
    failures.extend(_required_gpu_batch_reference_failures(root, batch, name))
    return failures


def _validate_gpu_harness_policy(
    root: Path,
    manifest: dict[str, Any],
    tests: Iterable[dict[str, Any]],
) -> list[str]:
    failures: list[str] = []
    gpu_policy = manifest.get("gpu_harness_policy", {})
    try:
        batches = _load_gpu_harness_batches(root, gpu_policy.get("script", ""))
    except Exception as exc:
        failures.append(f"unable to load GPU harness batches: {exc}")
        batches = {}
    test_names = [item["name"] for item in tests]
    for batch in gpu_policy.get("required_batches", []):
        name = batch.get("name")
        filters = batches.get(name)
        if not filters:
            failures.append(f"required GPU batch missing from harness: {name}")
            continue
        failures.extend(_validate_required_gpu_batch(root, batch, name, filters, test_names))
    return failures


def _validate_visual_acceptance(root: Path, manifest: dict[str, Any]) -> list[str]:
    failures: list[str] = []
    visual = manifest.get("visual_acceptance", {})
    if visual.get("tracked_actual_png_allowed") is False:
        tracked_actual = _tracked_actual_pngs(root)
        if tracked_actual:
            failures.append(f"tracked .actual.png artifacts are forbidden: {tracked_actual}")
    for reference in visual.get("blocking_references", []):
        if reference.get("required"):
            path_value = reference.get("path", "")
            ref_failures = _repo_relative_path_exists(root, path_value, "blocking visual reference")
            for failure in ref_failures:
                if "missing" in failure:
                    failures.append(f"blocking visual reference missing: {path_value}")
                else:
                    failures.append(f"blocking visual reference invalid: {failure}")
    return failures


def _workflow_policy_scope_failures(workflow_policy: dict[str, Any]) -> list[str]:
    if workflow_policy.get("machine_enforcement_scope") == EXPECTED_WORKFLOW_ENFORCEMENT_SCOPE:
        return []
    return [
        f"workflow_policy.machine_enforcement_scope must be {EXPECTED_WORKFLOW_ENFORCEMENT_SCOPE!r}"
    ]


def _validate_required_workflow(root: Path, workflow: dict[str, Any]) -> list[str]:
    failures: list[str] = []
    workflow_file = workflow.get("file", "")
    text_path, path_failures = _repo_relative_path(root, workflow_file, "required workflow")
    if path_failures:
        return path_failures
    if not text_path.exists():
        return [f"required workflow missing: {workflow_file}"]

    text = text_path.read_text(encoding="utf-8", errors="ignore")
    for marker in workflow.get("required_jobs", []):
        if marker not in text:
            failures.append(f"required workflow marker {marker!r} missing from {workflow_file}")
    for claim in UNSUPPORTED_WORKFLOW_CLAIMS:
        if claim in workflow:
            failures.append(f"workflow policy claim {claim!r} is not machine-enforced for {workflow_file}")
    return failures


def _validate_workflow_policy(root: Path, manifest: dict[str, Any]) -> list[str]:
    workflow_policy = manifest.get("workflow_policy", {})
    failures = _workflow_policy_scope_failures(workflow_policy)
    for workflow in workflow_policy.get("required_workflows", []):
        failures.extend(_validate_required_workflow(root, workflow))

    return failures


# Cross-field invariant binding for lifetime advisory fields. Each entry
# maps an advisory_field -> (required strict scenario, count threshold key).
# Used at schema-check time to require thresholds_counts to declare the
# threshold and advisory_fields_strict_for to require the field, and at
# runtime to look up the threshold from the advisory field. Keeping the
# table shared means both sides cannot drift apart (Codex P2 review on
# PR #390).
ADVISORY_FIELD_STRICT_BINDINGS: dict[str, tuple[str, str]] = {
    # advisory_field -> (required strict scenario, count threshold key)
    "stringname_orphan_delta": ("stringname_orphans", "stringname_orphans_max"),
}


def _validate_lifetime_accounting_proof_schema(manifest: dict[str, Any]) -> list[str]:
    section = manifest.get("lifetime_accounting_proof")
    if section is None:
        return ["lifetime_accounting_proof section is missing"]
    if not isinstance(section, dict):
        return ["lifetime_accounting_proof must be a JSON object"]

    failures: list[str] = []
    marker = section.get("stdout_marker")
    if not isinstance(marker, str) or not marker:
        failures.append("lifetime_accounting_proof.stdout_marker must be a non-empty string")

    required_scenarios = section.get("required_scenarios")
    if not isinstance(required_scenarios, list) or not required_scenarios:
        failures.append("lifetime_accounting_proof.required_scenarios must be a non-empty list")
    else:
        for index, name in enumerate(required_scenarios):
            if not isinstance(name, str) or not name:
                failures.append(
                    f"lifetime_accounting_proof.required_scenarios[{index}] must be a non-empty string"
                )
        # Codex P2 review on PR #390 (comment #3295128412): the element-type
        # loop above accepts duplicate scenario names, so a manifest typo
        # that replaces "failed_init" with a second "renderer_instance"
        # silently disables coverage for the dropped scenario -- the
        # runtime walks scenarios via membership in required_scenarios, so
        # the duplicated entry is matched twice while failed_init is never
        # required to appear in stdout, and validate_lifetime_accounting_proof
        # passes a stdout artifact that never reports failed_init at all.
        # Reject duplicates at contract time and name them so the operator
        # can locate the typo immediately.
        seen: list[str] = []
        duplicates: list[str] = []
        for name in required_scenarios:
            if not isinstance(name, str) or not name:
                continue
            if name in seen and name not in duplicates:
                duplicates.append(name)
            else:
                seen.append(name)
        if duplicates:
            failures.append(
                f"lifetime_accounting_proof.required_scenarios contains duplicate "
                f"entries: {duplicates}; every scenario name must be unique so that "
                f"a typo replacing one scenario with a copy of another cannot "
                f"silently disable coverage for the dropped scenario"
            )

    metric_fields = section.get("scenario_metric_fields", {})
    if not isinstance(metric_fields, dict):
        failures.append("lifetime_accounting_proof.scenario_metric_fields must be a JSON object")
        metric_fields = {}
    else:
        for scenario, field in metric_fields.items():
            if not isinstance(scenario, str) or not scenario:
                failures.append(
                    "lifetime_accounting_proof.scenario_metric_fields keys must be non-empty strings"
                )
                continue
            if not isinstance(field, str) or not field:
                failures.append(
                    f"lifetime_accounting_proof.scenario_metric_fields[{scenario!r}] must be a non-empty string"
                )

    thresholds_bytes = section.get("thresholds_bytes")
    if not isinstance(thresholds_bytes, dict) or not thresholds_bytes:
        failures.append("lifetime_accounting_proof.thresholds_bytes must be a non-empty JSON object")
    else:
        for scenario, value in thresholds_bytes.items():
            if not isinstance(scenario, str) or not scenario:
                failures.append("lifetime_accounting_proof.thresholds_bytes keys must be non-empty strings")
                continue
            if not _is_json_number(value) or value < 0:
                failures.append(
                    f"lifetime_accounting_proof.thresholds_bytes[{scenario!r}] must be a non-negative number"
                )

    thresholds_counts = section.get("thresholds_counts", {})
    if not isinstance(thresholds_counts, dict):
        failures.append("lifetime_accounting_proof.thresholds_counts must be a JSON object")
        thresholds_counts = {}
    else:
        for name, value in thresholds_counts.items():
            if not isinstance(name, str) or not name:
                failures.append("lifetime_accounting_proof.thresholds_counts keys must be non-empty strings")
                continue
            if not _is_json_number(value) or value < 0:
                failures.append(
                    f"lifetime_accounting_proof.thresholds_counts[{name!r}] must be a non-negative number"
                )

    advisory_fields = section.get("advisory_fields", [])
    if not isinstance(advisory_fields, list):
        failures.append("lifetime_accounting_proof.advisory_fields must be a list")
    else:
        for index, name in enumerate(advisory_fields):
            if not isinstance(name, str) or not name:
                failures.append(
                    f"lifetime_accounting_proof.advisory_fields[{index}] must be a non-empty string"
                )

    sentinel = section.get("advisory_sentinel_value")
    if sentinel is not None and not _is_json_number(sentinel):
        failures.append("lifetime_accounting_proof.advisory_sentinel_value must be numeric or omitted")

    strict_for_raw = section.get("advisory_fields_strict_for", {})
    strict_for_valid: dict[str, list[str]] = {}
    if not isinstance(strict_for_raw, dict):
        failures.append(
            "lifetime_accounting_proof.advisory_fields_strict_for must be a JSON object mapping scenario -> [field, ...]"
        )
    else:
        for scenario, fields in strict_for_raw.items():
            if not isinstance(scenario, str) or not scenario:
                failures.append(
                    "lifetime_accounting_proof.advisory_fields_strict_for keys must be non-empty strings"
                )
                continue
            if not isinstance(fields, list) or not fields:
                failures.append(
                    f"lifetime_accounting_proof.advisory_fields_strict_for[{scenario!r}] must be a non-empty list of field names"
                )
                continue
            valid_fields: list[str] = []
            for index, field_name in enumerate(fields):
                if not isinstance(field_name, str) or not field_name:
                    failures.append(
                        f"lifetime_accounting_proof.advisory_fields_strict_for[{scenario!r}][{index}] must be a non-empty string"
                    )
                    continue
                valid_fields.append(field_name)
            if valid_fields:
                strict_for_valid[scenario] = valid_fields

    # Cross-field invariant: any advisory field that is bounded by a
    # thresholds_counts entry at runtime MUST appear in
    # advisory_fields_strict_for under the threshold's scenario; otherwise a
    # manifest can silently drop the field from the entry and the count
    # threshold goes unenforced (Codex P2 review on PR #390). The binding
    # is declared once at module scope as ADVISORY_FIELD_STRICT_BINDINGS
    # so the schema validator and the runtime validator look up the same
    # advisory_field -> (scenario, count_threshold_key) mapping.
    advisory_fields_set: set[str] = set()
    if isinstance(advisory_fields, list):
        advisory_fields_set = {name for name in advisory_fields if isinstance(name, str) and name}
    required_scenarios_set: set[str] = set()
    if isinstance(required_scenarios, list):
        required_scenarios_set = {
            name for name in required_scenarios if isinstance(name, str) and name
        }
    for advisory_field, (required_scenario, count_threshold_key) in ADVISORY_FIELD_STRICT_BINDINGS.items():
        if advisory_field not in advisory_fields_set:
            continue
        # Codex P2 review on PR #390 (round 6, comment #3295080072): the
        # bound scenario must appear in required_scenarios whenever the
        # advisory field is listed. Otherwise removing the scenario from
        # required_scenarios silently disables orphan-threshold
        # enforcement even though advisory_fields_strict_for and
        # thresholds_counts still validate: the runtime only walks
        # advisory fields for scenarios that actually appear, so dropping
        # the scenario from required_scenarios means the entry is never
        # required to exist and the count threshold is never compared.
        # Reject at contract-check time, parallel to the round-3/4/5
        # invariants and reusing the same ADVISORY_FIELD_STRICT_BINDINGS
        # source of truth.
        if required_scenario not in required_scenarios_set:
            failures.append(
                f"lifetime_accounting_proof.required_scenarios must include "
                f"{required_scenario!r} when advisory_fields lists "
                f"{advisory_field!r}; otherwise the orphan-threshold "
                f"enforcement is silently disabled by a manifest typo or "
                f"accidental scenario removal (bound scenario not required "
                f"(manifest invariant))"
            )
            continue
        # Codex P2 review on PR #390: the count threshold must be declared
        # whenever the advisory field is listed. A missing threshold would
        # let the runtime silently skip enforcement (arbitrarily large
        # orphan deltas pass as long as passed=true). Reject the manifest
        # at contract-check time instead.
        if not isinstance(thresholds_counts, dict) or count_threshold_key not in thresholds_counts:
            failures.append(
                f"lifetime_accounting_proof.thresholds_counts must declare "
                f"{count_threshold_key!r} when advisory_fields lists "
                f"{advisory_field!r}; otherwise the orphan-count guard is "
                f"silently disabled by a manifest typo or accidental key removal"
            )
            continue
        strict_fields_for_scenario = strict_for_valid.get(required_scenario, [])
        if advisory_field not in strict_fields_for_scenario:
            failures.append(
                f"lifetime_accounting_proof.advisory_fields_strict_for must require "
                f"{advisory_field!r} under scenario {required_scenario!r} when "
                f"advisory_fields lists {advisory_field!r} and thresholds_counts declares "
                f"{count_threshold_key!r}; otherwise the count threshold is silently "
                f"disablable by omitting the field from the entry"
            )

    # Cross-field invariant: every required scenario that declares a metric
    # field (i.e., appears in scenario_metric_fields) MUST also have a
    # thresholds_bytes entry. Otherwise the runtime byte-threshold check
    # silently no-ops (the `if byte_threshold is not None` branch in
    # validate_lifetime_accounting_proof falls through), and a manifest
    # typo or accidental key removal can disable the byte guard while still
    # passing the lifetime gate with arbitrarily large rd_bytes_leaked
    # values (Codex P2 review on PR #390; bot verified the exploit by
    # removing asset_attach_detach from thresholds_bytes and feeding a
    # huge leak value -- validate_lifetime_accounting_proof returned
    # success).
    required_scenarios_list: list[str] = []
    if isinstance(required_scenarios, list):
        required_scenarios_list = [
            name for name in required_scenarios if isinstance(name, str) and name
        ]
    metric_fields_dict: dict[str, Any] = (
        metric_fields if isinstance(metric_fields, dict) else {}
    )
    thresholds_bytes_dict: dict[str, Any] = (
        thresholds_bytes if isinstance(thresholds_bytes, dict) else {}
    )
    for scenario in required_scenarios_list:
        if scenario not in metric_fields_dict:
            # Scenarios without a declared metric field (e.g.
            # stringname_orphans, which is count-only) do not participate
            # in byte-threshold enforcement and so do not require an
            # entry in thresholds_bytes.
            continue
        if scenario not in thresholds_bytes_dict:
            failures.append(
                f"lifetime_accounting_proof.thresholds_bytes must declare an entry for "
                f"required scenario {scenario!r} because scenario_metric_fields binds it "
                f"to metric {metric_fields_dict[scenario]!r}; otherwise the byte-leak "
                f"guard is silently disabled by a manifest typo or accidental key removal "
                f"(byte threshold not declared (manifest invariant))"
            )

    for field in ("test_binary_lane", "gpu_harness_batch"):
        value = section.get(field)
        if value is not None and (not isinstance(value, str) or not value):
            failures.append(f"lifetime_accounting_proof.{field} must be a non-empty string when present")

    return failures


def validate_contract(root: Path, manifest: dict[str, Any]) -> list[str]:
    tests = _extract_requires_gpu_tests(root)
    failures: list[str] = []
    failures.extend(_validate_manifest_basics(root, manifest))
    failures.extend(_validate_public_alpha_predicate(manifest))
    failures.extend(_validate_public_alpha_issue_ledger(root, manifest))
    failures.extend(_validate_external_status_check_policy(manifest))
    failures.extend(_validate_requires_gpu_snapshot(root, manifest, tests))
    failures.extend(_validate_deferred_requires_gpu_waivers(root, manifest))
    failures.extend(_validate_gpu_harness_policy(root, manifest, tests))
    failures.extend(_validate_visual_acceptance(root, manifest))
    failures.extend(_validate_workflow_policy(root, manifest))
    failures.extend(_validate_lifetime_accounting_proof_schema(manifest))
    failures.extend(_validate_content_validation_coverage(manifest))
    return failures


# Artifact groups whose content MUST be validated, held here in code rather than in the
# manifest on purpose: a manifest that declared its own coverage requirement could have
# both the requirement and the validator deleted in one edit and still pass, which is the
# "compared against itself" shape. Keeping the requirement outside the document it checks
# means deleting the validator fails contract mode.
_CONTENT_VALIDATION_REQUIRED_GROUPS = frozenset(
    {"open_world_proof", "production_evidence_summary", "runtime_validation_report"}
)

# Groups whose content is read through a top-level report path of the evidence bundle
# (_validate_candidate_gpu_report, _validate_candidate_benchmark_report) and not by a
# manifest validator: group -> bundle field. The group must name that same file, see
# _candidate_report_binding_failures.
_CANDIDATE_REPORT_FIELDS = {
    "benchmark_suite_report": "benchmark_report",
    "gpu_harness_report": "gpu_harness_report",
}


def _validate_content_validation_coverage(manifest: dict[str, Any]) -> list[str]:
    """Integrity-only checking must not silently return for a proof-bearing group.

    Without this, deleting `artifact_requirements.content_validators.open_world_proof`
    restores the state where a candidate bundle satisfies the open-world obligation with
    `README.md` and a correct digest -- and nothing in contract mode notices, because a
    group with no configured validator is simply not content-checked.
    """
    failures: list[str] = []
    requirements = manifest.get("artifact_requirements", {})
    if not isinstance(requirements, dict):
        return ["artifact_requirements must be a JSON object"]
    validators = requirements.get("content_validators", {})
    if not isinstance(validators, dict):
        return ["artifact_requirements.content_validators must be a JSON object"]
    required_groups = {str(group) for group in requirements.get("required_groups", [])}
    failures.extend(_validate_every_group_is_accounted_for(requirements, required_groups, validators))

    for group in sorted(_CONTENT_VALIDATION_REQUIRED_GROUPS):
        # Only meaningful for a group this manifest actually demands. A manifest that
        # does not require open_world_proof at all has nothing to content-validate; that
        # the SHIPPED manifest requires it is asserted separately, against the real file,
        # in tests/ci/test_renderer_release_gates.py.
        if group in required_groups and group not in validators:
            failures.append(
                f"artifact_requirements.content_validators is missing a validator for "
                f"{group!r}; without it that group is integrity-checked only and any file "
                "with a matching digest satisfies it"
            )

    # Every entry, not only the groups above: an entry counts as "somebody reads this group", so
    # a null, a string or a mistyped kind must not wait for the release to be noticed (#1863).
    for group, validator in sorted(validators.items()):
        if group in _CONTENT_VALIDATOR_METADATA_KEYS:
            continue
        if not isinstance(validator, dict):
            failures.append(
                f"artifact_requirements.content_validators.{group} must be a JSON object, got {validator!r}"
            )
            continue
        kind = validator.get("kind")
        if kind not in _CONTENT_VALIDATOR_KINDS:
            failures.append(
                f"artifact_requirements.content_validators.{group}.kind is {kind!r}, "
                f"which is not a known validator kind"
            )
        failures.extend(_content_validator_spec_failures(group, validator))
        for key in ("minimum_values", "maximum_values"):
            limits = validator.get(key)
            for field in sorted(limits) if isinstance(limits, dict) else ():
                if not _is_json_number(limits[field]):
                    failures.append(
                        f"artifact_requirements.content_validators.{group}.{key}."
                        f"{field} is {limits[field]!r}, not a finite number; a NaN limit "
                        "compares false against every value and silently disables itself"
                    )
    return failures


def _validate_every_group_is_accounted_for(
    requirements: dict[str, Any],
    required_groups: set[str],
    validators: dict[str, Any],
) -> list[str]:
    """Every required group has its content read, or says in the manifest why it has not (#1863).

    A group that is only hashed accepts any file, so a group that is neither read nor listed with
    a reason fails here.
    """
    integrity_only = requirements.get("integrity_only_groups", {})
    if not isinstance(integrity_only, dict):
        return ["artifact_requirements.integrity_only_groups must be a JSON object"]
    failures: list[str] = []
    for group in sorted(required_groups):
        read = group in validators or group in _CANDIDATE_REPORT_FIELDS
        if group not in integrity_only:
            if not read:
                failures.append(
                    f"artifact_requirements.required_groups: nothing reads the content of {group!r}, so any "
                    "file with a matching digest satisfies it; add a content validator, or list the group "
                    "in artifact_requirements.integrity_only_groups with the reason"
                )
            continue
        reason = integrity_only[group]
        if read or group in _CONTENT_VALIDATION_REQUIRED_GROUPS:
            failures.append(
                f"artifact_requirements.integrity_only_groups lists {group!r}, but its content must be read"
            )
        if not isinstance(reason, str) or not reason.strip():
            failures.append(f"artifact_requirements.integrity_only_groups.{group} must give a reason, got {reason!r}")
    for group in sorted(set(integrity_only) - required_groups):
        failures.append(f"artifact_requirements.integrity_only_groups lists {group!r}, which is not a required group")
    return failures


def _find_lane(rows: Iterable[dict[str, Any]], lane_id: str) -> dict[str, Any] | None:
    for row in rows:
        if row.get("lane_id") == lane_id:
            return row
    return None


def _rows_from_report(report: Any) -> list[dict[str, Any]]:
    if isinstance(report, list):
        return [row for row in report if isinstance(row, dict)]
    if isinstance(report, dict):
        # "lane_results" is the key the benchmark suite runner actually writes
        # (run_benchmark.py main()); accept it alongside the legacy aliases.
        for key in ("lanes", "results", "rows", "lane_results"):
            value = report.get(key)
            if isinstance(value, list):
                return [row for row in value if isinstance(row, dict)]
    return []


def _load_candidate_json(root: Path, rel_path: Any, label: str) -> tuple[Any | None, list[str]]:
    if not rel_path:
        return None, [f"candidate evidence missing {label}"]
    path, path_failures = _repo_relative_path(root, rel_path, f"candidate {label}")
    if path_failures or path is None:
        return None, path_failures
    try:
        return _load_json(path), []
    except OSError as exc:
        return None, [f"candidate {label} unreadable: {rel_path} ({exc})"]
    except json.JSONDecodeError as exc:
        return None, [f"candidate {label} invalid JSON: {rel_path} ({exc})"]


def _issue_rows_from_snapshot(snapshot: Any) -> list[dict[str, Any]] | None:
    if isinstance(snapshot, list):
        return [row for row in snapshot if isinstance(row, dict)]
    if isinstance(snapshot, dict):
        for key in ("issues", "nodes", "items", "rows"):
            value = snapshot.get(key)
            if isinstance(value, list):
                return [row for row in value if isinstance(row, dict)]
    return None


def _parse_time(value: str) -> _dt.datetime | None:
    try:
        return _dt.datetime.fromisoformat(value.replace("Z", "+00:00"))
    except (AttributeError, ValueError):
        return None


def _to_utc_aware(value: _dt.datetime) -> _dt.datetime:
    if value.tzinfo is None:
        return value.replace(tzinfo=_dt.timezone.utc)
    return value.astimezone(_dt.timezone.utc)


def _is_json_number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def _candidate_selector_failures(manifest: dict[str, Any], evidence: dict[str, Any]) -> list[str]:
    predicate = manifest.get("public_alpha_predicate", {})
    expected_channel = predicate.get("channel")
    tag_patterns = predicate.get("accepted_tag_patterns", [])
    release_channel = evidence.get("release_channel") or evidence.get("channel")
    release_tag = evidence.get("release_tag") or evidence.get("tag")

    if _candidate_selector_matches(expected_channel, tag_patterns, release_channel, release_tag):
        return []

    expected = _candidate_selector_expected(expected_channel, tag_patterns)
    if release_channel or release_tag:
        return [
            "candidate selector is not public-alpha: "
            f"expected {expected}, got release_channel={release_channel!r} release_tag={release_tag!r}"
        ]
    return [f"candidate selector missing: expected {expected}"]


def _candidate_selector_matches(
    expected_channel: Any,
    tag_patterns: Iterable[Any],
    release_channel: Any,
    release_tag: Any,
) -> bool:
    if expected_channel and release_channel == expected_channel:
        return True
    if release_tag and any(fnmatch.fnmatchcase(str(release_tag), str(pattern)) for pattern in tag_patterns):
        return True
    return False


def _candidate_selector_expected(expected_channel: Any, tag_patterns: Iterable[Any]) -> str:
    expected = f"release_channel={expected_channel}"
    if tag_patterns:
        expected += f" or release_tag matching {tag_patterns}"
    return expected


def _validate_candidate_deferred_waivers(
    manifest: dict[str, Any],
    tests: Iterable[dict[str, Any]],
) -> list[str]:
    deferred = _deferred_requires_gpu_tests(manifest, tests)
    deferred_names = {item["name"] for item in deferred}
    waivers = manifest.get("deferred_requires_gpu_waivers", [])
    waiver_counts: dict[Any, int] = {}
    failures: list[str] = []
    for waiver in waivers:
        if not isinstance(waiver, dict):
            failures.append(f"candidate deferred RequiresGPU waiver must be an object: {waiver!r}")
            continue
        test_name = waiver.get("test_name")
        if not test_name:
            failures.append(f"candidate deferred RequiresGPU waiver missing test_name: {waiver!r}")
            continue
        waiver_counts[test_name] = waiver_counts.get(test_name, 0) + 1

    waiver_names = set(waiver_counts)
    for name in sorted(deferred_names - waiver_names):
        failures.append(f"candidate deferred RequiresGPU test missing waiver: {name}")
    for name in sorted(waiver_names - deferred_names):
        failures.append(f"candidate deferred RequiresGPU waiver does not match a deferred test: {name}")
    for name, count in sorted(waiver_counts.items()):
        if count > 1:
            failures.append(f"candidate deferred RequiresGPU waiver duplicated for {name}: {count}")
    return failures


def _normalize_sha(value: Any) -> str:
    return str(value).strip().lower()


def _candidate_expected_commit_failures(evidence: dict[str, Any], expected_commit: Any) -> list[str]:
    """Bind the evidence bundle to the commit that is actually being published.

    Without this, ``--mode candidate`` only proves the bundle is *internally*
    consistent (its recorded artifact digests match its recorded
    ``godot_binary_commit``). A bundle produced for an older, fully validated
    commit stays internally consistent forever, so it would authorize publishing
    a *different*, never-validated commit's binaries. The release workflow passes
    ``--expected-commit ${{ github.sha }}``; anything but an exact match fails
    closed (#593 supply-chain binding).
    """
    if not expected_commit:
        return []
    expected = _normalize_sha(expected_commit)
    actual = _normalize_sha(evidence.get("commit") or "")
    if not actual:
        # _candidate_commit_metadata_failures already reports the missing field;
        # still fail here so an empty commit can never satisfy the binding.
        return [f"candidate evidence has no commit to bind to the published commit {expected}"]
    if actual != expected:
        return [
            "candidate evidence commit does not match the commit being published: "
            f"evidence commit={actual} published commit={expected}. "
            "The evidence bundle must be regenerated for the commit under release."
        ]
    return []


def _candidate_expected_artifact_sha_failures(
    evidence: dict[str, Any],
    expected_artifact_shas: dict[str, str] | None,
) -> list[str]:
    """Bind the evidence bundle to the exact bytes that will be shipped.

    ``_candidate_artifact_integrity_failures`` only re-hashes the file the bundle
    itself points at, which lives next to the bundle. The archives that
    ``publish_release`` uploads are built by this workflow run and never touch
    that path, so a stale-but-consistent bundle would validate while completely
    different bytes shipped. The release workflow hashes the archives it just
    built and passes them as ``--artifact-sha <group>=<sha256>``; every named
    group must exist in the bundle and record exactly that digest.
    """
    if not expected_artifact_shas:
        return []
    failures: list[str] = []
    artifacts = evidence.get("artifacts")
    if not isinstance(artifacts, dict):
        return [
            "candidate evidence has no artifacts object to bind the built release "
            f"archives to: {sorted(expected_artifact_shas)}"
        ]
    for group in sorted(expected_artifact_shas):
        built_sha = _normalize_sha(expected_artifact_shas[group])
        artifact = artifacts.get(group)
        if not isinstance(artifact, dict):
            failures.append(
                f"candidate evidence is missing artifact group {group}; cannot bind the "
                f"built release archive (sha256={built_sha}) to the evidence bundle"
            )
            continue
        recorded_sha = _normalize_sha(artifact.get("sha256") or "")
        if not recorded_sha:
            failures.append(f"candidate artifact {group} records no sha256 to bind against")
            continue
        if recorded_sha != built_sha:
            failures.append(
                f"candidate artifact {group} sha256 does not match the archive built for this "
                f"release: evidence={recorded_sha} built={built_sha}. The validated bytes are "
                "not the bytes being published."
            )
    return failures


def _parse_artifact_sha_arg(value: str) -> tuple[str, str]:
    group, sep, digest = str(value).partition("=")
    group = group.strip()
    digest = digest.strip().lower()
    if not sep or not group or not digest:
        raise argparse.ArgumentTypeError(f"--artifact-sha expects <group>=<sha256>, got {value!r}")
    if not re.fullmatch(r"[0-9a-f]{64}", digest):
        raise argparse.ArgumentTypeError(f"--artifact-sha digest must be a hex sha256, got {digest!r}")
    return group, digest


def _candidate_commit_metadata_failures(evidence: dict[str, Any]) -> list[str]:
    failures: list[str] = []
    if not evidence.get("commit"):
        failures.append("candidate evidence missing commit")
    commit_time_value = evidence.get("commit_time_utc")
    if not commit_time_value:
        failures.append("candidate evidence missing commit_time_utc")
    elif _parse_time(commit_time_value) is None:
        failures.append(f"candidate evidence has invalid commit_time_utc: {commit_time_value!r}")
    return failures


# "The manifest has no entry for this group". A null entry is not that: it is a broken validator.
_NO_CONTENT_VALIDATOR = object()


def _validate_candidate_artifact_group(
    root: Path,
    group: Any,
    artifact: Any,
    required_fields: Iterable[Any],
    commit: Any,
    commit_time: _dt.datetime | None,
    content_validator: Any = _NO_CONTENT_VALIDATOR,
) -> list[str]:
    failures: list[str] = []
    if not isinstance(artifact, dict):
        return [f"candidate artifact group missing: {group}"]
    failures.extend(_candidate_artifact_required_field_failures(group, artifact, required_fields))
    integrity_failures = _candidate_artifact_integrity_failures(root, group, artifact)
    failures.extend(integrity_failures)
    failures.extend(_candidate_artifact_commit_failures(group, artifact, commit))
    failures.extend(_candidate_artifact_mtime_failures(group, artifact, commit_time))
    # Content validation is skipped only when integrity already failed: re-reading bytes
    # whose digest did not match would report a second, confusing failure for one cause.
    # A group with a declared validator and NO integrity failure is always content-checked,
    # so "the file could not be read" can never be the reason a proof group goes unchecked.
    if content_validator is not _NO_CONTENT_VALIDATOR and not integrity_failures:
        failures.extend(_validate_candidate_artifact_content(root, group, artifact, content_validator))
    return failures


def _candidate_artifact_required_field_failures(
    group: Any,
    artifact: dict[str, Any],
    required_fields: Iterable[Any],
) -> list[str]:
    failures: list[str] = []
    for field in required_fields:
        if not artifact.get(field):
            failures.append(f"candidate artifact {group} missing {field}")
    return failures


def _candidate_artifact_integrity_failures(
    root: Path,
    group: Any,
    artifact: dict[str, Any],
) -> list[str]:
    failures: list[str] = []
    raw_path = artifact.get("path")
    if not raw_path:
        return failures

    artifact_path, path_failures = _candidate_artifact_path(root, raw_path, group)
    if path_failures:
        return path_failures
    if artifact_path is None:
        return [f"candidate artifact {group} path missing: {raw_path}"]
    if not artifact_path.exists():
        return [f"candidate artifact {group} path missing: {raw_path}"]
    if not artifact_path.is_file():
        return [f"candidate artifact {group} path is not a file: {raw_path}"]

    expected_sha = artifact.get("sha256")
    if not expected_sha:
        return failures
    try:
        actual_sha = hashlib.sha256(artifact_path.read_bytes()).hexdigest()
    except OSError as exc:
        return [f"candidate artifact {group} cannot be read for sha256: {raw_path} ({exc})"]
    if str(expected_sha).lower() != actual_sha:
        failures.append(
            f"candidate artifact {group} sha256 mismatch: "
            f"expected {expected_sha} got {actual_sha}"
        )
    return failures


def _candidate_artifact_path(root: Path, raw_path: Any, group: Any) -> tuple[Path | None, list[str]]:
    return _repo_relative_path(root, raw_path, f"candidate artifact {group} path")


def _candidate_artifact_commit_failures(
    group: Any,
    artifact: dict[str, Any],
    commit: Any,
) -> list[str]:
    if commit and artifact.get("godot_binary_commit") != commit:
        return [f"candidate artifact {group} built from stale commit {artifact.get('godot_binary_commit')}"]
    return []


def _candidate_artifact_mtime_failures(
    group: Any,
    artifact: dict[str, Any],
    commit_time: _dt.datetime | None,
) -> list[str]:
    mtime = _parse_time(artifact.get("godot_binary_mtime_utc", ""))
    if commit_time and mtime and _to_utc_aware(mtime) < _to_utc_aware(commit_time):
        return [f"candidate artifact {group} binary predates commit"]
    return []


# Known content-validator kinds. This is a closed policy set, not a derived list:
# discovering a new kind means somebody must decide to implement it, so an unknown
# kind in the manifest is a failure rather than a silently skipped validation.
# Non-group keys allowed inside `content_validators`. Anything else starting with an
# underscore is rejected, so a validator cannot be disabled by renaming its group key.
_CONTENT_VALIDATOR_METADATA_KEYS = frozenset({"_rationale"})


def _validate_candidate_artifact_content(
    root: Path,
    group: Any,
    artifact: dict[str, Any],
    validator: Any,
) -> list[str]:
    """Assert what a required artifact SAYS, not merely that it hashes correctly.

    Integrity validation proves the bytes are the bytes the bundle claims they are. It
    cannot tell a corridor-proof report from ``README.md``: a candidate bundle pointing
    ``open_world_proof`` at the repository README with a correct digest passed the gate
    with no failures at all. Groups listed in
    ``artifact_requirements.content_validators`` have their content asserted here.

    Fails closed on every ambiguity. A malformed validator block, an unknown validator
    kind, an unreadable or non-JSON artifact and a missing field are all failures, so a
    typo in the manifest cannot quietly disable the check it was meant to configure.
    """
    if not isinstance(validator, dict):
        return [f"candidate artifact {group} content validator must be a JSON object"]
    kind = validator.get("kind")
    if kind not in _CONTENT_VALIDATOR_KINDS:
        return [
            f"candidate artifact {group} declares unknown content validator kind {kind!r}; "
            f"known kinds: {', '.join(sorted(_CONTENT_VALIDATOR_KINDS))}"
        ]

    raw_path = artifact.get("path")
    artifact_path, path_failures = _candidate_artifact_path(root, raw_path, group)
    if path_failures:
        return path_failures
    if artifact_path is None:
        return [f"candidate artifact {group} path missing: {raw_path}"]
    # Windows PowerShell 5.1 starts the evidence summary with a byte order mark.
    encoding = "utf-8-sig" if kind == "production_evidence_summary" else "utf-8"
    try:
        document = json.loads(artifact_path.read_text(encoding=encoding))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        return [
            f"candidate artifact {group} is not readable as JSON, so it cannot be the "
            f"{kind} it is required to be: {raw_path} ({exc})"
        ]
    if not isinstance(document, dict):
        return [
            f"candidate artifact {group} must be a JSON object to be a {kind}, "
            f"got {type(document).__name__}"
        ]
    # Dispatch by kind rather than falling through to the corridor-proof checks. Adding a
    # second kind to _CONTENT_VALIDATOR_KINDS without a handler would otherwise apply
    # corridor semantics (lane_id, proof_metrics, chunk minimums) to an unrelated group
    # and report confident failures about fields that group never had.
    failures = _CONTENT_VALIDATOR_HANDLERS[kind](group, document, validator)
    if "binary_commit" in document and document["binary_commit"] != artifact.get("godot_binary_commit"):
        failures.append(
            f"candidate artifact {group} was measured with a binary of {document['binary_commit']!r}, "
            f"but the bundle declares {artifact.get('godot_binary_commit')!r}"
        )
    if kind in _COMMIT_REPORTING_KINDS:
        failures.extend(_content_commit_failures(group, document, artifact.get("godot_binary_commit")))
    return failures


def _content_commit_failures(group: Any, document: dict[str, Any], declared: Any) -> list[str]:
    """The report's own `commit` against the commit the bundle declares for it.

    The declared one is a claim of whoever wrote the bundle; the report's was written by the run.
    """
    commit = document.get("commit")
    if _normalize_sha(commit) != _normalize_sha(declared):
        return [f"candidate artifact {group} was produced from commit {commit!r}, but the bundle declares {declared!r}"]
    return []


def _is_build_of(version: Any, commit: Any) -> bool:
    """Whether `version`, what a Godot binary prints for --version, ends with the short form of `commit`."""
    build = re.search(r"\.([0-9a-f]{7,40})$", version) if isinstance(version, str) else None
    return build is not None and _normalize_sha(commit).startswith(build.group(1))


def _content_validator_spec_failures(group: Any, validator: dict[str, Any]) -> list[str]:
    """Faults in the validator's own manifest block, for the kinds that can name them without a report."""
    check = _CONTENT_VALIDATOR_SPEC_CHECKS.get(validator.get("kind"))
    return check(group, validator) if check else []


def _candidate_report_binding_failures(
    root: Path,
    group: str,
    artifact: Any,
    evidence: dict[str, Any],
) -> list[str]:
    """The hashed file and the file whose content is checked must be the same one.

    The GPU harness and benchmark reports are read through a top-level path of the bundle, but
    hashed and bound to a commit through `artifacts`. With two different paths, the file that was
    checked had no digest and the file with the digest was never checked (#1863).
    """
    if not isinstance(artifact, dict):
        return []
    field = _CANDIDATE_REPORT_FIELDS[group]
    hashed, read = artifact.get("path"), evidence.get(field)
    if hashed and read and _repo_path(root, str(hashed)).resolve() == _repo_path(root, str(read)).resolve():
        return []
    return [
        f"candidate artifact {group} is {hashed!r}, but the gate reads the report from {field} = {read!r}; "
        "both must name the same file"
    ]


_OPEN_WORLD_HLOD_PROOF_SCHEMA = "godotgs-open-world-proof-hlod/2"


def _open_world_hlod_flythrough_proof_content_failures(
    group: Any,
    document: dict[str, Any],
    validator: dict[str, Any],
) -> list[str]:
    """The proof of `tests/runtime/flythrough/open_world_proof.py` against the manifest's limits.

    Everything is refused that is not a finite measured number inside its limit or a literal
    `true`: a value the run did not measure is null in the file.
    """
    failures = [
        f"candidate artifact {group} content validator key {key!r} must be a non-empty {expected.__name__}, "
        f"got {validator.get(key)!r}; a missing or renamed key would silently disable its check"
        for key, expected in (("required_proven", list), ("minimum_values", dict), ("maximum_values", dict))
        if not isinstance(validator.get(key), expected) or not validator.get(key)
    ]
    if failures:
        return failures
    if document.get("schema") != _OPEN_WORLD_HLOD_PROOF_SCHEMA:
        return [f"candidate artifact {group} has schema {document.get('schema')!r}, not {_OPEN_WORLD_HLOD_PROOF_SCHEMA!r}"]
    if not isinstance(document.get("binary_commit"), str) or not document["binary_commit"]:
        failures.append(f"candidate artifact {group} does not name the commit of its binary")
    proven = document.get("proven") if isinstance(document.get("proven"), dict) else {}
    measured = document.get("measured") if isinstance(document.get("measured"), dict) else {}
    for name in validator["required_proven"]:
        if proven.get(name) is not True:
            failures.append(f"candidate artifact {group} proven.{name} is {proven.get(name)!r}, not true")
    for key, breaks, word in (("minimum_values", lambda v, m: v < m, "below the required minimum"),
                              ("maximum_values", lambda v, m: v > m, "above the allowed maximum")):
        for field, limit in sorted(validator[key].items()):
            value = measured.get(field)
            if not _is_json_number(limit):
                failures.append(f"candidate artifact {group} content validator {key}.{field} is {limit!r}, not a finite number")
            elif not _is_json_number(value):
                failures.append(f"candidate artifact {group} measured.{field} is {value!r}: it was not measured")
            elif field.endswith(("_while_moving", "_at_checkpoints")) and (type(value) is not int or value < 0):
                failures.append(f"candidate artifact {group} measured.{field} is {value!r}, not a nonnegative count")
            elif breaks(value, limit):
                failures.append(f"candidate artifact {group} measured.{field} is {value}, {word} {limit}")
    return failures


def _runtime_report_required_scenarios(group: Any, validator: dict[str, Any]) -> tuple[dict[str, int], list[str]]:
    """The GDScript scenarios of the required profile with the assertions each must evaluate at least.

    Both come from this checkout and not from the report. Only a scenario on the runner's
    zero-assertion allowlist has no minimum there; here it still has to evaluate one.

    A report of `--profile release-ci --gd-test X` names the profile and holds one scenario.
    """
    profile = validator.get("required_profile")
    if not isinstance(profile, str) or not profile:
        return {}, [f"candidate artifact {group} content validator key 'required_profile' must be a profile name, got {profile!r}"]
    try:
        runner = _load_runtime_script("run_runtime_validation")
        config = runner._load_scenario_config(runner.DEFAULT_SCENARIO_CONFIG)
    except Exception as exc:  # noqa: BLE001 - any failure to load the policy must fail closed
        return {}, [f"candidate artifact {group} cannot be checked: tests/runtime/run_runtime_validation.py or its scenarios failed to load: {exc}"]
    scenarios = config["profiles"].get(profile, {}).get("gd_tests", [])
    if not scenarios:
        return {}, [f"candidate artifact {group} content validator requires profile {profile!r}, which has no GDScript scenario in tests/runtime/runtime_scenarios.json"]
    return {name: config["minimum_assertions"].get(name, 1) for name in scenarios}, []


# The runner modes that open a RenderingDevice; `headless` proves nothing about the renderer.
_RENDERING_GD_MODES = frozenset({"non-headless", "windows-vulkan", "gpu-vulkan"})


def _is_count(value: Any, expected: int) -> bool:
    """`value == expected`, but False and 0.0 are not a count of zero."""
    return type(value) is int and value == expected


def _runtime_passed_row_contradictions(test: dict[str, Any]) -> list[str]:
    """What a scenario row with status 'passed' says against that status.

    The runner writes 'passed' only after exit code 0 and one completion marker, without a reason.
    """
    found: list[str] = []
    if not _is_count(test["exit_code"], 0):
        found.append(f"exit_code={test['exit_code']!r}")
    if test["reasons"]:
        found.append(f"reasons={test['reasons']!r}")
    if test["completion"].get("marker_present") is not True:
        found.append(f"marker_present={test['completion'].get('marker_present')!r}")
    if "--headless" in test["command"]:
        found.append("a --headless command")
    return found


def _runtime_validation_report_content_failures(
    group: Any,
    document: dict[str, Any],
    validator: dict[str, Any],
) -> list[str]:
    """The report of `tests/runtime/run_runtime_validation.py`: the whole profile ran and passed.

    Stricter than the runner's exit code: a scenario that ended without its completion marker is
    only advisory there, and one with zero assertions passes when it is on an allowlist. Both
    proved nothing, so they are refused here.
    """
    scenarios, failures = _runtime_report_required_scenarios(group, validator)
    if failures:
        return failures
    runner = _load_runtime_script("run_runtime_validation")
    if document.get("schema") != runner.REPORT_SCHEMA:
        return [f"candidate artifact {group} has schema {document.get('schema')!r}, not {runner.REPORT_SCHEMA!r}"]
    # The runner's own check, so that the counters and the per-scenario rows below can be trusted
    # to have their types and to add up.
    schema_errors = runner._validate_summary_schema(document)
    if schema_errors or document.get("schema_valid") is not True or document.get("schema_errors") != []:
        return [
            f"candidate artifact {group} does not have the shape its runner writes "
            f"(schema_valid={document.get('schema_valid')!r}, schema_errors={document.get('schema_errors')!r}): "
            + "; ".join(schema_errors)
        ]

    if document.get("profile") != validator["required_profile"]:
        failures.append(
            f"candidate artifact {group} is of profile {document.get('profile')!r}, not {validator['required_profile']!r}"
        )
    # The profile is only the repository's if its rules came from the repository's file.
    config = document.get("scenario_config")
    expected_config = runner.DEFAULT_SCENARIO_CONFIG.relative_to(runner.ROOT).as_posix()
    if not isinstance(config, str) or config.replace("\\", "/") != expected_config:
        failures.append(f"candidate artifact {group} was run with scenario config {config!r}, not {expected_config!r}")
    if document.get("gd_mode") not in _RENDERING_GD_MODES:
        failures.append(
            f"candidate artifact {group} was run in gd_mode {document.get('gd_mode')!r}, which draws nothing; "
            f"one of {', '.join(sorted(_RENDERING_GD_MODES))} is needed"
        )
    if not _is_build_of(document.get("godot_version"), document.get("commit")):
        failures.append(
            f"candidate artifact {group} was run with Godot {document.get('godot_version')!r}, "
            f"which is not a build of commit {document.get('commit')!r}"
        )

    tests = document["tests"]
    if not tests:
        failures.append(f"candidate artifact {group} holds no scenario: nothing was run")
    if document["passed"] != document["total"]:
        failures.append(
            f"candidate artifact {group} reports total={document['total']} passed={document['passed']} "
            f"failed={document['failed']} skipped={document['skipped']} "
            f"no_completion_marker={document['no_completion_marker']}; every scenario must pass"
        )
    for test in tests:
        if test["status"] != "passed":
            failures.append(f"candidate artifact {group} scenario {test['name']!r} is {test['status']!r}, not 'passed'")
            continue
        contradictions = _runtime_passed_row_contradictions(test)
        if contradictions:
            failures.append(
                f"candidate artifact {group} scenario {test['name']!r} is 'passed' but has {', '.join(contradictions)}"
            )
        if test["name"] in scenarios:
            assertions = test["completion"].get("assertions")
            minimum = scenarios[test["name"]]
            if type(assertions) is not int or assertions < minimum:
                failures.append(
                    f"candidate artifact {group} scenario {test['name']!r} passed with assertions={assertions!r}; "
                    f"at least {minimum} are required (minimum_assertions in runtime_scenarios.json)"
                )
    names = [test["name"] for test in tests]
    for scenario in scenarios:
        if names.count(scenario) != 1:
            failures.append(
                f"candidate artifact {group} holds scenario {scenario!r} {names.count(scenario)} times; "
                f"the full {validator['required_profile']!r} profile runs it once"
            )
    proof = document.get("renderer_proof")
    proof = proof if isinstance(proof, dict) else {}
    if proof.get("required") is not True or proof.get("status") != "passed":
        failures.append(
            f"candidate artifact {group} has no passed renderer proof "
            f"(required={proof.get('required')!r}, status={proof.get('status')!r})"
        )
    # The runner derives the proof from the metrics of the scenarios, so the same must come out here.
    rows = [SimpleNamespace(name=test["name"], status=test["status"], metrics=test["metrics"]) for test in tests]
    derived = runner._build_renderer_proof_summary(rows, required=True)
    if proof != derived:
        differing = sorted(key for key in {*proof, *derived} if proof.get(key) != derived.get(key))
        failures.append(
            f"candidate artifact {group} has a renderer proof that its scenarios do not give; "
            f"different in: {', '.join(differing)}"
        )
    return failures


def _production_evidence_spec_failures(group: Any, validator: dict[str, Any]) -> list[str]:
    for key in ("required_flags", "required_commands"):
        names = validator.get(key)
        if not isinstance(names, list) or not names or not all(isinstance(name, str) and name for name in names):
            return [f"candidate artifact {group} content validator key {key!r} must be a non-empty list of names, got {names!r}"]
    flags = validator["required_flags"]
    waived = validator.get("waived_flags", {})
    if not isinstance(waived, dict):
        return [f"candidate artifact {group} content validator key 'waived_flags' must be an object, got {waived!r}"]
    failures: list[str] = []
    for flag, waiver in sorted(waived.items()):
        waiver = waiver if isinstance(waiver, dict) else {}
        issue, reason = waiver.get("issue"), waiver.get("reason")
        if flag not in flags:
            failures.append(f"candidate artifact {group} content validator waives {flag!r}, which is not a required flag")
        if type(issue) is not int or issue <= 0 or not isinstance(reason, str) or not reason.strip():
            failures.append(f"candidate artifact {group} content validator waiver of {flag!r} needs an issue number and a reason")
    return failures


def _production_evidence_result_contradictions(result: dict[str, Any]) -> list[str]:
    """What a command row with `passed` true says against it, by the rules the collector sets `passed` with."""
    expected: dict[str, int] = {"exit_code": 0}
    name = str(result.get("name"))
    if re.match(r"(loop\d+_)?runtime_", name):
        expected.update(runtime_pass_markers=1, runtime_skip_markers=0, runtime_fail_markers=0)
    elif name == "qa_import_verify":
        expected["marker_count"] = 1
    found = [f"{key}={result.get(key)!r}" for key, value in expected.items() if not _is_count(result.get(key), value)]
    if "error" not in result or result["error"] is not None:
        found.append(f"error={result.get('error', 'missing')!r}")
    return found


def _production_evidence_flag_contradictions(document: dict[str, Any], flags: dict[str, Any]) -> list[str]:
    """What the summary says against a readiness flag that is true.

    The collector computes each flag from fields it also writes down. A true flag next to a field
    that makes it false is not a result of the collector.
    """
    def section(parent: Any, key: str) -> dict[str, Any]:
        value = parent.get(key) if isinstance(parent, dict) else None
        return value if isinstance(value, dict) else {}

    found: list[str] = []

    def need(flag: str, label: str, value: Any, holds: bool) -> None:
        if flags.get(flag) is True and not holds:
            found.append(f"{flag} is true but {label}={value!r}")

    loops = document.get("runtime_loops")
    need("900_ready", "runtime_loops", loops, type(loops) is int and loops > 0)
    budget = section(document.get("runtime_metrics"), "runtime_hlod_streaming_stress")
    need("943_ready", "baseline_passed", budget.get("baseline_passed"), budget.get("baseline_passed") is True)
    need("943_ready", "tiers", budget.get("tiers"), isinstance(budget.get("tiers"), list) and bool(budget.get("tiers")))
    for key, wanted in (
        ("qa_runner_effective_pass", True),
        ("qa_streaming_visual_gate_required", True),
        ("qa_streaming_visual_present", True),
        ("qa_streaming_visual_passed", True),
        ("qa_streaming_visual_skipped", False),
        ("qa_streaming_visual_infra_failure", False),
        ("qa_only_streaming_visual_failure", False),
    ):
        need("871_ready", key, document.get(key), document.get(key) is wanted)
    scenes = document.get("qa_streaming_scene_count")
    need("871_ready", "qa_streaming_scene_count", scenes, type(scenes) is int and scenes > 0)
    painterly = section(document, "painterly_refusal_evidence")
    need("815_ready", "painterly status", painterly.get("status"), painterly.get("status") == "PASS")
    need("815_ready", "painterly reasons", painterly.get("reasons"), painterly.get("reasons") == [])
    for flag, ready in flags.items():
        if flag != "902_ready":
            need("902_ready", flag, ready, ready is True)
    return found


def _production_evidence_summary_content_failures(
    group: Any,
    document: dict[str, Any],
    validator: dict[str, Any],
) -> list[str]:
    """The `summary.json` of `tests/ci/collect_production_evidence.ps1`: ready on every flag.

    A flag that the manifest does not name is refused as well: then the collector has moved on
    and somebody has to decide about the new flag. A waiver excuses the verdict of a flag. It does
    not excuse a run that did not take place, so the commands are required by name.
    """
    failures = _production_evidence_spec_failures(group, validator)
    if failures:
        return failures
    flags = document.get("issues")
    results = document.get("results")
    if not isinstance(flags, dict) or not isinstance(results, list):
        return [
            f"candidate artifact {group} is not a summary of collect_production_evidence.ps1: "
            "it has no `issues` object with the readiness flags or no `results` list"
        ]
    waived = validator.get("waived_flags", {})
    for flag in validator["required_flags"]:
        ready = flags.get(flag)
        if ready is not True and not (ready is False and flag in waived):
            failures.append(f"candidate artifact {group} readiness flag {flag} is {ready!r}, not true")
    for flag in sorted(set(flags) - set(validator["required_flags"])):
        failures.append(f"candidate artifact {group} has readiness flag {flag!r}, which the manifest does not know")
    results = [result if isinstance(result, dict) else {} for result in results]
    names = [result.get("name") for result in results]
    for command in validator["required_commands"]:
        if command not in names:
            failures.append(f"candidate artifact {group} does not record command {command!r}: it was not run")
    qa_failures = document.get("qa_failures_excluding_streaming_visual")
    if type(qa_failures) is not int or qa_failures != 0:
        failures.append(
            f"candidate artifact {group} reports {qa_failures!r} failed QA scenes besides the streaming one, not 0 "
            "(null: QA left no results)"
        )
    # Not tied to 871_ready: a waiver of that flag does not excuse a QA run that failed.
    for key, wanted in (("qa_runner_passed", True), ("qa_actually_invoked", True), ("qa_preparation_failed", False)):
        if document.get(key) is not wanted:
            failures.append(f"candidate artifact {group} has {key}={document.get(key)!r}, not {wanted!r}")
    failures.extend(
        f"candidate artifact {group} contradicts itself: {contradiction}"
        for contradiction in _production_evidence_flag_contradictions(document, flags)
    )
    if not _is_build_of(document.get("godot_version"), document.get("commit")):
        failures.append(
            f"candidate artifact {group} was collected with Godot {document.get('godot_version')!r}, "
            f"which is not a build of commit {document.get('commit')!r}"
        )
    # 815_ready comes from a runtime report that an earlier run may have left in the checkout.
    if flags.get("815_ready") is True:
        proof = document.get("painterly_refusal_evidence")
        proof = proof if isinstance(proof, dict) else {}
        if _normalize_sha(proof.get("commit")) != _normalize_sha(document.get("commit")) or not _is_build_of(
            proof.get("godot_version"), document.get("commit")
        ):
            failures.append(
                f"candidate artifact {group} takes 815_ready from a runtime report of commit {proof.get('commit')!r} "
                f"and Godot {proof.get('godot_version')!r}, not of commit {document.get('commit')!r}"
            )
    for index, result in enumerate(results):
        if result.get("passed") is not True:
            failures.append(
                f"candidate artifact {group} command {result.get('name', index)!r} did not pass "
                f"(passed={result.get('passed')!r}, exit_code={result.get('exit_code')!r})"
            )
            continue
        contradictions = _production_evidence_result_contradictions(result)
        if contradictions:
            failures.append(
                f"candidate artifact {group} command {result.get('name', index)!r} is recorded as passed "
                f"but has {', '.join(contradictions)}"
            )
    return failures


def _open_world_corridor_proof_content_failures(
    group: Any,
    document: dict[str, Any],
    validator: dict[str, Any],
) -> list[str]:
    """Require the open-world proof to be a lane report that actually streamed.

    Three things are asserted, and each one rejects a real way this group has been or
    could be satisfied without evidence:

    * the report is the corridor-proof lane's, not some other lane's or some other file;
    * every declared telemetry-availability flag is ``true`` — a ``false`` flag means the
      numbers beside it are defaults, and a defaulted zero must never read as a measured
      zero;
    * the declared minimums hold, so a single-chunk or empty-window run cannot pass as
      chunked streaming evidence.
    """
    # A spec key that is missing, renamed or the wrong type must FAIL, not fall back to
    # a permissive default. Misspelling `minimum_values` as `minimums` previously let a
    # report with zero chunk turnover through with no failure at all, which is the exact
    # silent-disable this validator exists to prevent.
    spec_failures: list[str] = []
    for key, expected_type, type_label in (
        ("required_lane_id", str, "a non-empty string"),
        ("required_telemetry_available", list, "a non-empty list"),
        ("minimum_values", dict, "a non-empty object"),
    ):
        value = validator.get(key)
        if not isinstance(value, expected_type) or not value:
            spec_failures.append(
                f"candidate artifact {group} content validator key {key!r} must be "
                f"{type_label}, got {value!r}; a missing or renamed key would silently "
                "disable the check it configures"
            )
    if spec_failures:
        return spec_failures

    failures: list[str] = []

    required_lane = validator.get("required_lane_id")
    actual_lane = document.get("lane_id")
    if required_lane and actual_lane != required_lane:
        failures.append(
            f"candidate artifact {group} reports lane_id {actual_lane!r}, not the required "
            f"{required_lane!r}: this is not the lane that drives a chunked world"
        )

    metrics = document.get("proof_metrics")
    if not isinstance(metrics, dict):
        failures.append(
            f"candidate artifact {group} has no proof_metrics block, so no streaming "
            "measurement can be read out of it at all"
        )
        return failures

    for flag in validator.get("required_telemetry_available", []):
        if metrics.get(flag) is not True:
            failures.append(
                f"candidate artifact {group} proof_metrics.{flag} is {metrics.get(flag)!r}, "
                "not true: the streaming numbers in this report were defaulted, not measured"
            )

    minimums = validator.get("minimum_values") or {}
    for field in sorted(minimums):
        minimum = minimums[field]
        if not _is_json_number(minimum):
            # `json.loads` accepts a bare NaN in the manifest too, and `value < NaN` is
            # False for every value, so a NaN floor would silently disable itself.
            failures.append(
                f"candidate artifact {group} content validator minimum_values.{field} is "
                f"{minimum!r}, not a finite number; a non-finite floor rejects nothing"
            )
            continue
        value = metrics.get(field)
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            failures.append(
                f"candidate artifact {group} proof_metrics.{field} is {value!r}, "
                f"not a number at or above the required {minimum}"
            )
        elif not math.isfinite(value):
            # `json.loads` accepts bare NaN and Infinity, and every comparison with NaN
            # is False -- so a report whose metrics are all NaN satisfies every minimum
            # below without reporting a single real measurement. Reject non-finite
            # values explicitly rather than letting them fall through the `<` check.
            failures.append(
                f"candidate artifact {group} proof_metrics.{field} is {value!r}, which is "
                "not a finite measurement; NaN and Infinity compare false against every "
                "threshold and cannot back a release claim"
            )
        elif value < minimum:
            failures.append(
                f"candidate artifact {group} proof_metrics.{field} is {value}, below the "
                f"required minimum {minimum}"
            )

    failures.extend(_corridor_proof_contract_failures(group, str(required_lane), document))
    return failures


_RUNTIME_SCRIPT_MODULES: dict[str, Any] = {}


def _load_runtime_script(name: str) -> Any:
    """Import ``tests/runtime/<name>.py`` once.

    Loaded from this checkout rather than from the candidate root: what these scripts
    require is the repository's policy, not something a candidate bundle may supply for itself.
    """
    if name not in _RUNTIME_SCRIPT_MODULES:
        runtime_dir = ROOT / "tests" / "runtime"
        # The scripts import their sibling helpers by bare module name.
        if str(runtime_dir) not in sys.path:
            sys.path.insert(0, str(runtime_dir))
        spec = importlib.util.spec_from_file_location(
            f"godotgs_release_gate_{name}", runtime_dir / f"{name}.py"
        )
        if spec is None or spec.loader is None:
            raise RuntimeError(f"unable to import tests/runtime/{name}.py")
        module = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = module
        spec.loader.exec_module(module)
        _RUNTIME_SCRIPT_MODULES[name] = module
    return _RUNTIME_SCRIPT_MODULES[name]


def _load_benchmark_runner() -> Any:
    """``tests/runtime/run_benchmark.py``, which owns the lane proof contracts."""
    return _load_runtime_script("run_benchmark")


def _corridor_proof_contract_failures(group: Any, lane_id: str, document: dict[str, Any]) -> list[str]:
    """The report must PASS the lane's own correctness contract, not only show turnover.

    The minimum_values floors prove chunks loaded and evicted; they say nothing about
    whether anything was visible. A run that streamed chunks behind a black screen met
    every floor while failing ``run_benchmark.py``'s corridor contract (residency_ratio,
    first_visible_ms, no-progress and scan-starved frames, VRAM cap hits), and because
    ``open_world_corridor_proof`` is not a candidate-required benchmark lane nothing
    else in the candidate gate reads its ``proof_status`` (Codex review on #1046).

    The contract is evaluated with the harness's own function against the harness's own
    table, so this gate and ``run_benchmark.py`` cannot disagree about what "passed"
    means. ``proof_valid`` is the harness's verdict: ``pass`` or ``warn`` (a soft
    timing budget only) is accepted; ``fail``, ``missing_telemetry`` and
    ``report_unavailable`` are not, so a report missing a correctness metric fails
    closed rather than being scored on the metrics it happens to carry.
    """
    try:
        runner = _load_benchmark_runner()
    except Exception as exc:  # noqa: BLE001 - any import failure must fail closed
        return [
            f"candidate artifact {group} could not be checked against the corridor proof "
            f"contract because tests/runtime/run_benchmark.py failed to load: {exc}"
        ]
    if lane_id not in runner.LARGE_WORLD_PROOF_CONTRACTS:
        return [
            f"candidate artifact {group} requires lane {lane_id!r}, which has no large-world "
            "proof contract in tests/runtime/run_benchmark.py, so there is nothing that "
            "could establish the proof passed"
        ]
    outcome = runner._evaluate_large_world_proof_contract(lane_id, document)
    if outcome.get("proof_valid") is True:
        return []
    return [
        f"candidate artifact {group} fails the {lane_id} proof contract "
        f"(proof_status={outcome.get('proof_status')!r}): " + _proof_outcome_detail(outcome)
    ]


def _proof_outcome_detail(outcome: dict[str, Any]) -> str:
    """Name why a proof contract was not met, saying WHY a metric is null where it can.

    #1086/#1112 made the corridor metrics null rather than a defaulted 0 whenever they
    were not measured: ``scan_starved_frames`` is null when no proof-window frame was
    eligible to starve, and ``residency_ratio`` is null when no frame had needed-set
    demand. The harness reports both as missing telemetry, and the gate keeps refusing
    them: in a corridor run that actually streams, newly visible chunks create unserved
    demand while the scan has headroom, so zero eligible (or zero demand) frames means
    the check was never exercised -- the run did not stream under demand -- and an
    unexercised check is not a pass (AGENTS.md: absence of a signal is never a passing
    signal). What changes is only the message, so "never exercised" is not misread as
    "telemetry broken" and the opposite.
    """
    metrics = outcome.get("proof_metrics")
    metrics = metrics if isinstance(metrics, dict) else {}
    issues: list[str] = []
    for key in ("proof_failures", "proof_missing_telemetry"):
        for issue in outcome.get(key) or []:
            message = str(issue.get("message", ""))
            metric = issue.get("metric")
            if key == "proof_missing_telemetry" and metric == "scan_starved_frames":
                eligible = metrics.get("scan_starvation_eligible_frames")
                if _is_json_number(eligible) and eligible == 0:
                    message += (
                        " (the check was never exercised: 0 proof-window frames were "
                        "eligible to starve, so this run never had unserved demand with scan "
                        "headroom -- not a pass)"
                    )
            elif key == "proof_missing_telemetry" and metric == "first_visible_ms":
                first_visible = metrics.get("first_visible_ms")
                if _is_json_number(first_visible) and first_visible < 0:
                    message += (
                        f" (first_visible_ms={first_visible!r} is the producer's never-visible "
                        "sentinel: nothing in this run ever became visible)"
                    )
            elif key == "proof_missing_telemetry" and metric == "residency_ratio":
                demand = metrics.get("residency_demand_frames")
                if _is_json_number(demand) and demand == 0:
                    message += (
                        " (no proof-window frame had needed-set demand; "
                        f"needed_set_unmeasured_frames={metrics.get('needed_set_unmeasured_frames')!r})"
                    )
            issues.append(message)
    return "; ".join(issues) if issues else "no detail reported"


# The single registry of content-validator kinds. `_CONTENT_VALIDATOR_KINDS` is DERIVED
# from it so "this kind is known" and "this kind has an implementation" cannot diverge --
# a kind listed as known but unimplemented would have fallen through to the corridor-proof
# checks and reported confident failures about fields the artifact never had.
_CONTENT_VALIDATOR_HANDLERS = {
    "open_world_hlod_flythrough_proof": _open_world_hlod_flythrough_proof_content_failures,
    # The chunk route's lane report. The shipped manifest no longer uses it; it leaves with that route.
    "open_world_corridor_proof_lane_report": _open_world_corridor_proof_content_failures,
    "runtime_validation_report": _runtime_validation_report_content_failures,
    "production_evidence_summary": _production_evidence_summary_content_failures,
}
_CONTENT_VALIDATOR_KINDS = frozenset(_CONTENT_VALIDATOR_HANDLERS)
# Kinds whose report names its own commit in `commit`; it must be the bundle's.
_COMMIT_REPORTING_KINDS = frozenset({"runtime_validation_report", "production_evidence_summary"})
_CONTENT_VALIDATOR_SPEC_CHECKS = {
    "runtime_validation_report": lambda group, validator: _runtime_report_required_scenarios(group, validator)[1],
    "production_evidence_summary": _production_evidence_spec_failures,
}


def _validate_candidate_artifacts(root: Path, manifest: dict[str, Any], evidence: dict[str, Any]) -> list[str]:
    failures: list[str] = []
    artifacts = evidence.get("artifacts", {})
    if not isinstance(artifacts, dict):
        return ["candidate artifacts must be a JSON object"]
    required_groups = manifest.get("artifact_requirements", {}).get("required_groups", [])
    required_fields = manifest.get("artifact_requirements", {}).get("each_artifact_requires", [])
    commit = evidence.get("commit")
    commit_time = _parse_time(evidence.get("commit_time_utc", ""))
    content_validators = manifest.get("artifact_requirements", {}).get("content_validators", {})
    if not isinstance(content_validators, dict):
        return ["manifest artifact_requirements.content_validators must be a JSON object"]

    # A content validator configured for a group that is not required would never run.
    # That is the "guard wired to nothing" shape, so it is an error rather than a no-op.
    required_group_names = {str(group) for group in required_groups}
    for configured in sorted(str(key) for key in content_validators):
        if configured.startswith("_"):
            # Only an explicit allowlist of metadata keys may be skipped. Skipping every
            # underscore-prefixed key would let somebody disable a validator by renaming
            # `open_world_proof` to `_open_world_proof` with nothing reported.
            if configured not in _CONTENT_VALIDATOR_METADATA_KEYS:
                failures.append(
                    f"manifest content_validators key {configured!r} is not a known "
                    f"metadata key ({', '.join(sorted(_CONTENT_VALIDATOR_METADATA_KEYS))}); "
                    "an underscore-prefixed group name would disable its validator silently"
                )
            continue
        if configured not in required_group_names:
            failures.append(
                f"manifest declares a content validator for {configured!r}, which is not in "
                "artifact_requirements.required_groups, so the validator would never run"
            )

    for group in required_groups:
        artifact = artifacts.get(group)
        failures.extend(
            _validate_candidate_artifact_group(
                root,
                group,
                artifact,
                required_fields,
                commit,
                commit_time,
                content_validator=content_validators.get(group, _NO_CONTENT_VALIDATOR),
            )
        )
        if group in _CANDIDATE_REPORT_FIELDS:
            failures.extend(_candidate_report_binding_failures(root, group, artifact, evidence))

    return failures


def _candidate_gpu_batch_count_failures(
    name: Any,
    cases: dict[str, Any],
    required: dict[str, Any],
) -> list[str]:
    total = cases.get("total", 0)
    if not _is_json_number(total):
        return [f"candidate GPU batch {name} test_cases.total must be numeric"]
    if total < int(required.get("minimum_test_cases", 1)):
        return [f"candidate GPU batch {name} matched zero/too few tests"]
    return []


def _candidate_gpu_batch_execution_failures(
    name: Any,
    batch: dict[str, Any],
    cases: dict[str, Any],
    assertions: dict[str, Any],
    required: dict[str, Any],
) -> list[str]:
    failures: list[str] = []
    if batch.get("timed_out") and not required.get("allow_timeout", False):
        failures.append(f"candidate GPU batch {name} timed out")
    if batch.get("summary_parse_ok") is not True:
        failures.append(f"candidate GPU batch {name} summary did not parse")

    case_failed = cases.get("failed", 0)
    assertion_failed = assertions.get("failed", 0)
    rc = batch.get("rc", 0)
    invalid_counters = False
    if not _is_json_number(case_failed):
        failures.append(f"candidate GPU batch {name} test_cases.failed must be numeric")
        invalid_counters = True
    if not _is_json_number(assertion_failed):
        failures.append(f"candidate GPU batch {name} assertions.failed must be numeric")
        invalid_counters = True
    if not _is_json_number(rc):
        failures.append(f"candidate GPU batch {name} rc must be numeric")
        invalid_counters = True
    if not invalid_counters and (case_failed or assertion_failed or rc != 0):
        failures.append(f"candidate GPU batch {name} failed")
    return failures


def _candidate_gpu_batch_policy_failures(
    name: Any,
    batch: dict[str, Any],
    cases: dict[str, Any],
    required: dict[str, Any],
) -> list[str]:
    failures: list[str] = []
    # `test_cases.skipped` is STRUCTURALLY validated but deliberately NOT gated
    # on (#695).
    #
    # It is doctest's `numTestCases - numTestCasesPassingFilters`
    # (thirdparty/doctest/doctest.h:6307): the entire registered corpus minus the
    # cases this batch's `--test-case=` filter selected. Every batch selects a
    # handful out of ~2008, so on a perfectly clean RTX 3090 run it measures
    # 2007 / 2004 / 2004 for CompositorHazard / RendererPipeline / Lifetime.
    #
    # Gating `allow_skips` on it (as this function did until #695) therefore
    # rejected EVERY real harness report on ALL THREE required batches,
    # unconditionally, for a reason that is pure filter arithmetic. The check
    # only ever passed against fixtures that set `"skipped": 0` -- a value the
    # producer cannot emit for a filtered batch -- which is why the defect
    # survived: `--mode candidate` had never met a real report.
    #
    # `allow_skips` now means what the manifest always intended, gated on the
    # audit below. The three things doctest's summary conflates are separated as:
    #   * case never started (filter miss)      -> benign, not a signal;
    #   * case has a `doctest::skip()` decorator -> lowers the batch's reported
    #     `total`, so `minimum_test_cases` already rejects it;
    #   * case STARTED and asserted nothing      -> a runtime skip, reported
    #     per-case by the listener as `zero_assertion_cases`. THAT is the signal.
    skipped = cases.get("skipped", 0)
    if not _is_json_number(skipped):
        failures.append(f"candidate GPU batch {name} test_cases.skipped must be numeric")
    failures.extend(_candidate_gpu_batch_hollow_case_failures(name, batch, required))
    rid_leak_bytes = batch.get("rid_leak_bytes", 0)
    if not _is_json_number(rid_leak_bytes):
        failures.append(f"candidate GPU batch {name} rid_leak_bytes must be numeric")
    elif not required.get("allow_rid_leaks", False) and rid_leak_bytes:
        failures.append(f"candidate GPU batch {name} reported RID leaks")
    failures.extend(_candidate_gpu_batch_lifetime_failures(name, batch, required))
    return failures


def _candidate_gpu_batch_hollow_case_failures(
    name: Any,
    batch: dict[str, Any],
    required: dict[str, Any],
) -> list[str]:
    """Reject a candidate GPU batch containing a case that ran and asserted nothing.

    This is what ``allow_skips: false`` is actually asking for. run_gpu_harness.py
    scrapes the harness listener's ``[GS-GPU][NO-ASSERTS] test=<name>`` lines into
    ``zero_assertion_cases``: cases doctest STARTED, counted PASSED, and which
    evaluated zero assertions -- an early return past every check. doctest's own
    ``test_cases.skipped`` column cannot express this (see the commentary in
    ``_candidate_gpu_batch_policy_failures``), and the report-level
    ``zero_assertion_required_batches`` (#692) only fires when the WHOLE batch
    asserted nothing, so a four-case batch with three hollow cases and one real
    one passes it. This is the per-case refinement.

    ``case_assert_audit_ok`` must be present and true. The hollow-case signal is
    carried by the ABSENCE of NO-ASSERTS lines, and absence is equally what a
    binary built without the listener produces -- so an empty list is only
    evidence when the producer affirmatively recorded that it looked. Same
    fail-closed reasoning as requiring ``supervisor_exit`` to be present.
    """
    if required.get("allow_skips", False):
        return []
    failures: list[str] = []
    if batch.get("case_assert_audit_ok") is not True:
        failures.append(
            f"candidate GPU batch {name} is missing the per-case assertion audit "
            "(case_assert_audit_ok is not true): the report cannot show whether its "
            "cases verified anything, so an empty zero_assertion_cases means "
            "'nobody looked', not 'nothing hollow' (#695)"
        )
    raw = batch.get("zero_assertion_cases")
    if raw is None:
        failures.append(
            f"candidate GPU batch {name} is missing zero_assertion_cases: a report "
            "without the per-case assertion audit cannot be release evidence (#695)"
        )
        return failures
    if not isinstance(raw, list):
        return failures + [
            f"candidate GPU batch {name} zero_assertion_cases must be a list"
        ]
    hollow = [str(entry) for entry in raw if str(entry).strip()]
    if hollow:
        failures.append(
            f"candidate GPU batch {name} ran case(s) that evaluated ZERO assertions: "
            f"{hollow}. doctest counted them PASSED; they verified nothing (#695)"
        )
    failures.extend(_candidate_gpu_batch_audit_count_failures(name, batch, len(hollow)))
    return failures


def _candidate_gpu_batch_audit_count_failures(
    name: Any,
    batch: dict[str, Any],
    named_count: int,
) -> list[str]:
    """Reconcile the audit marker's own hollow-case COUNT against the named cases.

    ``case_assert_audit_ok`` above proves only that the listener spoke. The line
    it prints is ``[GS-GPU][CASE-ASSERT-AUDIT] started=N zero_assert=M``, and M
    is recorded here as ``zero_assert_reported``. The listener increments M in
    the same branch that prints each ``NO-ASSERTS`` line, so on intact evidence
    ``M == len(zero_assertion_cases)`` by construction.

    They can diverge, and the divergence is exactly the failure mode the gate
    must not swallow: run_gpu_harness.py streams each batch's stdout through a
    bounded 64 KiB TAIL ring buffer, so a batch that prints enough after its
    hollow cases loses their per-case lines while keeping the audit line emitted
    at run end. The result is ``case_assert_audit_ok: true`` with an EMPTY
    ``zero_assertion_cases`` and a report that silently drops M hollow cases --
    a green gate over a batch its own listener said verified nothing.

    Requiring the field (not merely checking it when present) closes the
    delete-the-field laundering path, the same reasoning that makes
    ``supervisor_exit`` and ``case_assert_audit_ok`` mandatory. A mismatch in
    either direction is refused: more named lines than counted means the marker
    or the lines are malformed, which is equally disqualifying as evidence.
    (Codex PR #696.)
    """
    reported = batch.get("zero_assert_reported")
    if reported is None:
        return [
            f"candidate GPU batch {name} is missing zero_assert_reported: without the "
            "audit marker's own hollow-case count there is nothing to reconcile "
            "zero_assertion_cases against, so trimmed or malformed per-case lines "
            "read as 'nothing hollow' (Codex PR #696)"
        ]
    if not _is_json_number(reported):
        return [f"candidate GPU batch {name} zero_assert_reported must be numeric"]
    if reported != named_count:
        return [
            f"candidate GPU batch {name} audit marker reports zero_assert={reported} "
            f"but names {named_count} zero-assertion case(s): the per-case lines were "
            "trimmed off the harness's bounded stdout buffer or are malformed, so this "
            "report cannot show which cases verified nothing (Codex PR #696)"
        ]
    return []


def _candidate_gpu_batch_lifetime_failures(
    name: Any,
    batch: dict[str, Any],
    required: dict[str, Any],
) -> list[str]:
    """Reject candidate GPU reports that recorded a non-passing lifetime scenario.

    run_gpu_harness.py scrapes the fixture's [GS-LIFETIME] lines and records every
    scenario that reported ``passed != true`` (a real failure, a mark_skipped(), or
    a scope-exited-without-finalize) into the batch's ``lifetime_failed_scenarios``
    list (and escalates them at harness runtime via ``required_lifetime_failures``).
    The byte-leak / skip-count gates above cannot see these: doctest counts a
    fixture skip as PASSED and a non-byte (pipeline/shader/uniform-set) RID leak
    adds zero ``rid_leak_bytes`` — so a candidate report carrying a lifetime
    skip/failure would otherwise PASS ``--mode candidate`` even though the harness
    itself failed the batch. Fold the field into the candidate gate so the release
    decision matches the harness decision (Codex PR #419 round-2 Finding 1).

    Enforced whenever the manifest forbids EITHER skips or RID leaks for the batch
    (``allow_skips=false`` or ``allow_rid_leaks=false``): a non-passing lifetime
    scenario is simultaneously a hollow-coverage skip and a potential non-byte RID
    leak, so either prohibition is sufficient to reject it. A batch that explicitly
    allows both still tolerates the field, matching the harness's REQUIRED-only
    escalation.
    """
    enforce = (not required.get("allow_skips", False)) or (not required.get("allow_rid_leaks", False))
    if not enforce:
        return []
    raw = batch.get("lifetime_failed_scenarios", [])
    if raw is None:
        return []
    if not isinstance(raw, list):
        return [f"candidate GPU batch {name} lifetime_failed_scenarios must be a list"]
    scenarios = [str(entry) for entry in raw if str(entry).strip()]
    if not scenarios:
        return []
    return [
        f"candidate GPU batch {name} reported non-passing lifetime scenario(s): "
        f"{scenarios}"
    ]


def _validate_candidate_gpu_batch(
    name: Any,
    batch: dict[str, Any],
    required: dict[str, Any],
) -> list[str]:
    failures: list[str] = []
    cases = batch.get("test_cases", {})
    assertions = batch.get("assertions", {})
    if not isinstance(cases, dict):
        failures.append(f"candidate GPU batch {name} test_cases must be a JSON object")
        cases = {}
    if not isinstance(assertions, dict):
        failures.append(f"candidate GPU batch {name} assertions must be a JSON object")
        assertions = {}
    failures.extend(_candidate_gpu_batch_count_failures(name, cases, required))
    failures.extend(_candidate_gpu_batch_execution_failures(name, batch, cases, assertions, required))
    failures.extend(_candidate_gpu_batch_policy_failures(name, batch, cases, required))
    return failures


# Top-level RUN-VERDICT fields the supervisor writes into every report, each of
# which is a gate-failure reason in run_gpu_harness.main(). Consumed here by
# NAME and by the value the report actually carries -- never re-derived from the
# batch rows (#692 follow-up).
#
# Re-deriving would be strictly worse: this validator consumes a report produced
# by a different process on a different machine, so recomputing the verdict lets
# a stale or hand-edited report disagree with itself in silence, and the
# validator would "confirm" a conclusion the harness never reached. The report's
# own verdict is the evidence; our job is to refuse it when it says failure.
#
# Each entry is (field, human-readable reason). A non-empty list under any of
# these names means the harness FAILED the run for that reason.
_GPU_REPORT_SIGNAL_FIELDS: tuple[tuple[str, str], ...] = (
    (
        "zero_assertion_required_batches",
        "required batch(es) ran test cases but evaluated ZERO assertions -- the "
        "run verified nothing (#692)",
    ),
    (
        "hollow_required_cases",
        "required batch case(s) ran but evaluated ZERO assertions -- they "
        "early-returned past their checks and doctest counted them PASSED (#695)",
    ),
    (
        "case_audit_missing_batches",
        "required batch(es) finished without emitting the per-case assertion "
        "audit -- the harness binary predates it or the listener is gone (#695)",
    ),
    (
        "case_audit_mismatch_batches",
        "required batch(es) whose audit marker counted MORE (or fewer) hollow "
        "cases than the per-case NO-ASSERTS lines captured -- the names were "
        "trimmed off the harness's bounded stdout buffer or are malformed, so "
        "the report cannot show which cases verified nothing (Codex PR #696)",
    ),
    ("empty_required_batches", "required batch(es) matched zero test cases"),
    ("summary_parse_failures", "batch(es) whose doctest summary could not be parsed"),
    (
        "required_lifetime_failures",
        "required batch lifetime scenario(s) reported passed=false (skipped, failed, "
        "or exited without finalize)",
    ),
    ("timed_out_batches", "batch(es) hit their wall-clock timeout and never finished"),
)

# Scalar run-verdict fields: any non-zero value is a gate failure.
_GPU_REPORT_SCALAR_FIELDS: tuple[tuple[str, str], ...] = (
    ("max_batch_rc", "a batch returned a non-zero exit code"),
    ("parsed_failures", "the run recorded failed test cases or assertions"),
    ("total_rid_leak_bytes", "the run recorded leaked RID bytes"),
)


def _candidate_gpu_report_verdict_failures(
    report: dict[str, Any],
    gpu_report_path: Any,
) -> list[str]:
    """Reject a candidate GPU report whose own top-level verdict says FAILURE.

    Before this, `_validate_candidate_gpu_report` walked ONLY `report["batches"]`
    and re-checked per-batch counters for the required batches. Every top-level
    verdict the supervisor computes was ignored, so a report the harness had
    already failed could be handed to the release gate and pass. #692's
    `zero_assertion_required_batches` was the instance Codex caught, but it was
    not alone: `supervisor_exit`, `totals_authoritative`, `max_batch_rc`,
    `parsed_failures`, `total_rid_leak_bytes`, `summary_parse_failures`,
    `required_lifetime_failures` and `timed_out_batches` were all
    produced-but-unconsumed. That is the same defect shape as #692 itself -- a
    signal that exists and is not checked where it matters.

    `supervisor_exit` is REQUIRED to be present. It is the harness's own overall
    verdict, so requiring it (a) closes the laundering path where a field is
    simply deleted from the JSON to make the condition vanish, and (b) covers
    future gate reasons by construction, including ones added after this code is
    written. A report with no verdict is not evidence and is refused as such.

    Note this is value-level validation of a supplied artifact, not artifact
    integrity: binding the report to the run that produced it is the job of the
    `--artifact-sha` digest binding. These two layers are complementary.
    """
    failures: list[str] = []
    prefix = f"candidate GPU report {gpu_report_path}"

    if "supervisor_exit" not in report:
        failures.append(
            f"{prefix} is missing 'supervisor_exit'. The harness writes its own "
            "run verdict into every report; a report without one either predates "
            "the current schema or was stripped, and cannot be accepted as "
            "release evidence."
        )
    else:
        supervisor_exit = report.get("supervisor_exit")
        if not _is_json_number(supervisor_exit):
            failures.append(f"{prefix} supervisor_exit must be numeric")
        elif supervisor_exit != 0:
            failures.append(
                f"{prefix} was FAILED by the harness itself "
                f"(supervisor_exit={supervisor_exit}). A run the harness rejected "
                "cannot be release evidence."
            )

    for field, reason in _GPU_REPORT_SIGNAL_FIELDS:
        value = report.get(field)
        if value is None:
            continue
        if not isinstance(value, list):
            failures.append(f"{prefix} {field} must be a list")
            continue
        if value:
            failures.append(f"{prefix} reports {field}={value}: {reason}")

    for field, reason in _GPU_REPORT_SCALAR_FIELDS:
        value = report.get(field)
        if value is None:
            continue
        if not _is_json_number(value):
            failures.append(f"{prefix} {field} must be numeric")
        elif value != 0:
            failures.append(f"{prefix} reports {field}={value}: {reason}")

    # totals_authoritative=False means at least one batch timed out, so `totals`
    # sums only the batches that finished and UNDERSTATES both coverage and
    # leaks (#677). Those partial numbers must never back a release claim.
    totals_authoritative = report.get("totals_authoritative")
    if totals_authoritative is not None and totals_authoritative is not True:
        failures.append(
            f"{prefix} reports totals_authoritative={totals_authoritative}: the run "
            "totals are incomplete and understate both coverage and leaks."
        )

    return failures


def _validate_candidate_gpu_report(root: Path, manifest: dict[str, Any], evidence: dict[str, Any]) -> list[str]:
    gpu_report_path = evidence.get("gpu_harness_report")
    report, load_failures = _load_candidate_json(root, gpu_report_path, "gpu_harness_report")
    if load_failures:
        return load_failures
    if not isinstance(report, dict):
        return [f"candidate gpu_harness_report must be a JSON object: {gpu_report_path}"]

    failures: list[str] = []
    # Consume the report's own run verdict BEFORE walking batch rows: if the
    # harness already failed this run, no amount of per-batch counter agreement
    # makes it acceptable evidence (#692 follow-up).
    failures.extend(_candidate_gpu_report_verdict_failures(report, gpu_report_path))
    batch_rows = report.get("batches", [])
    if not isinstance(batch_rows, list):
        failures.append(f"candidate GPU report batches must be a list: {gpu_report_path}")
        batch_rows = []

    batches: dict[Any, dict[str, Any]] = {}
    for index, batch in enumerate(batch_rows):
        if not isinstance(batch, dict):
            failures.append(f"candidate GPU report batch at index {index} must be a JSON object: {gpu_report_path}")
            continue
        batch_name = batch.get("name")
        if not isinstance(batch_name, str):
            failures.append(f"candidate GPU report batch at index {index} name must be a string: {gpu_report_path}")
            continue
        batches[batch_name] = batch
    for required in manifest.get("gpu_harness_policy", {}).get("required_batches", []):
        name = required.get("name")
        batch = batches.get(name)
        if not batch:
            failures.append(f"candidate GPU report missing required batch: {name}")
            continue
        failures.extend(_validate_candidate_gpu_batch(name, batch, required))
    return failures


def _candidate_lane_timeout_failures(lane_id: str, row: dict[str, Any]) -> list[str]:
    if row.get("timed_out"):
        return [f"candidate benchmark lane timed out: {lane_id}"]
    return []


def _candidate_lane_required_field_failures(
    lane_id: str,
    row: dict[str, Any],
    required_non_null: Iterable[str],
) -> list[str]:
    failures: list[str] = []
    for field in required_non_null:
        if row.get(field) is None:
            failures.append(f"candidate benchmark lane {lane_id} has null/missing {field}")
    return failures


BENCHMARK_ASSET_MANIFEST_REL = "tests/fixtures/benchmark_asset_manifest.json"
_ACCEPTED_PROOF_STATUSES = frozenset({"pass", "warn"})


def _lane_declares_proof_evidence_by_policy(lane_id: str) -> tuple[bool | None, str]:
    """Whether the REPOSITORY's asset manifest says this lane claims streaming proof.

    Read from this checkout, never from the candidate row: a row's own `evidence_role`
    is part of the evidence under audit, and a stale or hand-authored row could simply
    declare itself a non-streaming lane. The proof-role predicate is run_benchmark.py's
    own `_lane_declares_proof_evidence`, so producer and gate select the same lanes.
    Returns (None, reason) when the policy cannot be read, which callers fail closed on.
    """
    try:
        manifest = json.loads((ROOT / BENCHMARK_ASSET_MANIFEST_REL).read_text(encoding="utf-8"))
        runner = _load_benchmark_runner()
    except Exception as exc:  # noqa: BLE001 - any failure must fail closed
        return None, f"could not read {BENCHMARK_ASSET_MANIFEST_REL} or run_benchmark.py: {exc}"
    metadata = manifest.get("lane_metadata", {}) if isinstance(manifest, dict) else {}
    entry = metadata.get(lane_id) if isinstance(metadata, dict) else None
    role = entry.get("evidence_role") if isinstance(entry, dict) else None
    if not isinstance(role, str) or not role.strip():
        return None, f"{BENCHMARK_ASSET_MANIFEST_REL} declares no lane_metadata.{lane_id}.evidence_role"
    return bool(runner._lane_declares_proof_evidence(role)), role


def _candidate_lane_streaming_evidence_failures(lane_id: str, row: dict[str, Any]) -> list[str]:
    """Consume the streaming evidence by meaning, not merely by non-null-ness.

    `required_fields_non_null` accepts `queue_pressure: {}` and
    `proof_status: "not_applicable"` -- exactly the structural placeholders that
    run_benchmark.py's `_streaming_evidence_fail_closed` exists to keep out of
    streaming-proof lanes. Relying on the producer alone lets a stale or hand-authored
    row bypass it (Codex review on #1046), so for every lane whose repository policy
    claims streaming proof the gate itself requires: a measured streaming-state flag, a
    `queue_pressure` object sourced from streaming state with a finite non-negative
    frame count, and a proof_status the harness scores as valid (pass or warn).
    Lanes whose policy makes no streaming claim are unaffected.
    """
    declares_proof, detail = _lane_declares_proof_evidence_by_policy(lane_id)
    if declares_proof is None:
        return [
            f"candidate benchmark lane {lane_id}: cannot tell whether it must carry "
            f"streaming evidence ({detail}); refusing rather than assuming it need not"
        ]
    if not declares_proof:
        return []
    failures: list[str] = []
    if row.get("streaming_telemetry_measured") is not True:
        failures.append(
            f"candidate benchmark lane {lane_id} (evidence_role={detail}) has "
            f"streaming_telemetry_measured={row.get('streaming_telemetry_measured')!r}, not "
            "true: no streaming state was measured for a lane that claims streaming proof"
        )
    queue_pressure = row.get("queue_pressure")
    if not isinstance(queue_pressure, dict):
        failures.append(
            f"candidate benchmark lane {lane_id} queue_pressure must be an object, "
            f"got {queue_pressure!r}"
        )
    else:
        if queue_pressure.get("source") != "streaming_state":
            failures.append(
                f"candidate benchmark lane {lane_id} queue_pressure.source is "
                f"{queue_pressure.get('source')!r}, not 'streaming_state': the pressure figure "
                "was not measured from streaming telemetry"
            )
        frames = queue_pressure.get("frames")
        if not _is_json_number(frames) or frames < 0:
            failures.append(
                f"candidate benchmark lane {lane_id} queue_pressure.frames is {frames!r}, "
                "not a finite non-negative measurement"
            )
    proof_status = row.get("proof_status")
    if proof_status not in _ACCEPTED_PROOF_STATUSES:
        failures.append(
            f"candidate benchmark lane {lane_id} proof_status is {proof_status!r}; a lane "
            f"that claims streaming proof needs one of {sorted(_ACCEPTED_PROOF_STATUSES)} "
            "(not_applicable, fail and missing_telemetry prove nothing)"
        )
    failures.extend(_candidate_lane_proof_contract_failures(lane_id, row))
    return failures


def _candidate_lane_proof_contract_failures(lane_id: str, row: dict[str, Any]) -> list[str]:
    """Re-score the row against the harness's own contract; never trust its proof_status.

    A literal ``proof_status: "pass"`` is part of the evidence under audit (Codex review
    on #1046). A lane with no entry in ``LARGE_WORLD_PROOF_CONTRACTS`` cannot have been
    scored at all -- the harness emits ``not_applicable``, which
    ``_streaming_evidence_fail_closed`` turns into null -- so any accepted status on such
    a row did not come from the harness and is refused. A lane that has a contract is
    re-evaluated from its nested ``report`` with the harness's own function, exactly as
    ``_corridor_proof_contract_failures`` does for the open_world_proof artifact.
    """
    try:
        runner = _load_benchmark_runner()
    except Exception as exc:  # noqa: BLE001 - any import failure must fail closed
        return [
            f"candidate benchmark lane {lane_id} proof_status could not be re-scored because "
            f"tests/runtime/run_benchmark.py failed to load: {exc}"
        ]
    if lane_id not in runner.LARGE_WORLD_PROOF_CONTRACTS:
        return [
            f"candidate benchmark lane {lane_id} claims streaming proof but has no large-world "
            "proof contract in tests/runtime/run_benchmark.py, so nothing can have scored it; "
            f"its proof_status={row.get('proof_status')!r} is not evidence"
        ]
    outcome = runner._evaluate_large_world_proof_contract(lane_id, row.get("report"))
    if outcome.get("proof_valid") is True and outcome.get("proof_status") in _ACCEPTED_PROOF_STATUSES:
        return []
    return [
        f"candidate benchmark lane {lane_id} fails its proof contract when re-scored from its "
        f"report (proof_status={outcome.get('proof_status')!r}, row claimed "
        f"{row.get('proof_status')!r}): " + _proof_outcome_detail(outcome)
    ]


def _candidate_lane_visual_failures(
    lane_id: str,
    row: dict[str, Any],
    visual_rules: dict[str, Any],
) -> list[str]:
    failures: list[str] = []
    capture_count = row.get("capture_count", 0)
    capture_reference_match_count = row.get("capture_reference_match_count")
    capture_count_valid = _is_json_number(capture_count)
    capture_match_valid = _is_json_number(capture_reference_match_count)
    if not capture_count_valid:
        failures.append(f"candidate benchmark lane {lane_id} capture_count must be numeric")
    elif capture_count < visual_rules.get("capture_count_min", 1):
        failures.append(f"candidate benchmark lane {lane_id} has no visual captures")
    if not capture_match_valid:
        failures.append(f"candidate benchmark lane {lane_id} capture_reference_match_count must be numeric")
    elif capture_count_valid and capture_reference_match_count != capture_count:
        failures.append(f"candidate benchmark lane {lane_id} did not match all references")
    if row.get("capture_ssim_min") is None:
        failures.append(f"candidate benchmark lane {lane_id} has null capture_ssim_min")
    if row.get("capture_psnr_min") is None:
        failures.append(f"candidate benchmark lane {lane_id} has null capture_psnr_min")
    capture_threshold_pass_count = row.get("capture_threshold_pass_count")
    if capture_count_valid and capture_threshold_pass_count is not None:
        if not _is_json_number(capture_threshold_pass_count):
            failures.append(f"candidate benchmark lane {lane_id} capture_threshold_pass_count must be numeric")
        elif capture_threshold_pass_count != capture_count:
            failures.append(f"candidate benchmark lane {lane_id} did not pass all visual thresholds")
    if row.get("visual_reference_match") is False:
        failures.append(f"candidate benchmark lane {lane_id} failed visual reference match")
    return failures


def _candidate_lane_identity_failures(lane_id: str, row: dict[str, Any], commit: Any) -> list[str]:
    failures: list[str] = []
    if commit:
        if row.get("commit_sha") != commit:
            failures.append(f"candidate benchmark lane {lane_id} commit_sha does not match candidate commit")
        if row.get("godot_binary_commit") != commit:
            failures.append(f"candidate benchmark lane {lane_id} godot_binary_commit does not match candidate commit")
    return failures


def _candidate_lane_execution_status_failures(lane_id: str, row: dict[str, Any]) -> list[str]:
    failures: list[str] = []
    exit_code = row.get("exit_code")
    if exit_code is not None:
        if not _is_json_number(exit_code):
            failures.append(f"candidate benchmark lane {lane_id} exit_code must be numeric")
        elif exit_code != 0:
            failures.append(f"candidate benchmark lane {lane_id} exited with {exit_code}")
    for field in ("report_valid", "visible_output_valid", "proof_valid", "lane_valid"):
        if row.get(field) is False:
            failures.append(f"candidate benchmark lane {lane_id} has {field}=false")
    return failures


def _candidate_lane_gpu_timing_failures(lane_id: str, row: dict[str, Any]) -> list[str]:
    failures: list[str] = []
    gpu_time = row.get("gpu_time_frame_ms")
    gpu_available = row.get("gpu_timing_available")
    if gpu_available is True and (not _is_json_number(gpu_time) or gpu_time <= 0):
        failures.append(f"candidate benchmark lane {lane_id} has invalid GPU time")
    # The selected-route runner (run_benchmark.py) emits the timing source as
    # "gpu_frame_time_source"; the in-engine benchmark suite's overall block emits the same
    # value as "gpu_time_frame_source" (overall-schema naming, see benchmark_suite_lane.gd /
    # benchmark_suite_report.json). Accept either spelling so a produced report's explicit
    # "unavailable" marker is honoured regardless of which producer shaped the row.
    gpu_timing_source = row.get("gpu_frame_time_source")
    if gpu_timing_source is None:
        gpu_timing_source = row.get("gpu_time_frame_source")
    if gpu_available is not True and gpu_timing_source != "unavailable":
        failures.append(f"candidate benchmark lane {lane_id} lacks explicit GPU timing unavailability")
    return failures


def _candidate_lane_route_failures(lane_id: str, row: dict[str, Any]) -> list[str]:
    failures: list[str] = []
    if row.get("cpu_fallback_route") and not row.get("fallback_route_allowed"):
        failures.append(f"candidate benchmark lane {lane_id} used unallowed CPU/fallback route")
    if row.get("cpu_sort_route_detected") and not row.get("fallback_route_allowed"):
        route_uid = row.get("cpu_sort_route_uid")
        failures.append(f"candidate benchmark lane {lane_id} used forbidden CPU sort route {route_uid!r}")
    fallback_count = row.get("sort_total_route_fallback_count")
    if fallback_count is not None:
        if not _is_json_number(fallback_count):
            failures.append(f"candidate benchmark lane {lane_id} sort_total_route_fallback_count must be numeric")
        elif fallback_count > 0 and not row.get("fallback_route_allowed"):
            failures.append(f"candidate benchmark lane {lane_id} used unallowed sort fallback routes")
    return failures


def _validate_candidate_benchmark_lane(
    lane_id: str,
    row: dict[str, Any],
    required_non_null: Iterable[str],
    visual_rules: dict[str, Any],
    commit: Any,
) -> list[str]:
    failures: list[str] = []
    failures.extend(_candidate_lane_timeout_failures(lane_id, row))
    failures.extend(_candidate_lane_identity_failures(lane_id, row, commit))
    failures.extend(_candidate_lane_execution_status_failures(lane_id, row))
    failures.extend(_candidate_lane_required_field_failures(lane_id, row, required_non_null))
    failures.extend(_candidate_lane_streaming_evidence_failures(lane_id, row))
    failures.extend(_candidate_lane_visual_failures(lane_id, row, visual_rules))
    failures.extend(_candidate_lane_gpu_timing_failures(lane_id, row))
    failures.extend(_candidate_lane_route_failures(lane_id, row))
    return failures


def _validate_candidate_benchmark_report(root: Path, manifest: dict[str, Any], evidence: dict[str, Any]) -> list[str]:
    benchmark_report_path = evidence.get("benchmark_report")
    report, load_failures = _load_candidate_json(root, benchmark_report_path, "benchmark_report")
    if load_failures:
        return load_failures

    failures: list[str] = []
    rows = _rows_from_report(report)
    required_non_null = manifest.get("benchmark_acceptance", {}).get("required_fields_non_null", [])
    visual_rules = manifest.get("visual_acceptance", {}).get("candidate_rules", {})
    commit = evidence.get("commit")
    for lane_id in manifest.get("benchmark_acceptance", {}).get("candidate_required_lanes", []):
        row = _find_lane(rows, lane_id)
        if row is None:
            failures.append(f"candidate benchmark lane missing: {lane_id}")
            continue
        failures.extend(_validate_candidate_benchmark_lane(lane_id, row, required_non_null, visual_rules, commit))
    return failures


def _candidate_issue_rows(issues: Any | None) -> list[dict[str, Any]] | None:
    """Return only the independently supplied issue snapshot.

    The candidate evidence bundle is the artifact under audit, so an issue
    snapshot embedded in that same bundle cannot independently prove the live
    blocker set. Candidate mode therefore accepts issue rows only from the
    separate `--issues-json` input.
    """
    return _issue_rows_from_snapshot(issues)


def _candidate_resolved_manifest_issue_rows(evidence: dict[str, Any]) -> list[dict[str, Any]] | None:
    if "resolved_manifest_issues" not in evidence:
        return []
    return _issue_rows_from_snapshot(evidence.get("resolved_manifest_issues"))


def _candidate_issue_label_names(issue: dict[str, Any]) -> set[Any]:
    return {
        label.get("name", label) if isinstance(label, dict) else label
        for label in issue.get("labels", [])
    }


def _candidate_issue_is_open(issue: dict[str, Any]) -> bool:
    return str(issue.get("state", "OPEN")).upper() == "OPEN"


def _candidate_issue_is_closed(issue: dict[str, Any]) -> bool:
    return str(issue.get("state", "")).upper() == "CLOSED"


def _candidate_issue_is_relevant(policy: dict[str, Any], labels: set[Any]) -> bool:
    classification_any = set(policy.get("classification_labels_any", []))
    if classification_any:
        return bool(classification_any.intersection(labels))
    blocking_any = set(policy.get("blocking_labels_any", []))
    alpha_p1_all = set(policy.get("alpha_relevant_p1_labels_all", []))
    return bool(blocking_any.intersection(labels)) or alpha_p1_all.issubset(labels)


def _validate_candidate_issue_classification(
    root: Path,
    manifest: dict[str, Any],
    number: str,
    classification: Any,
) -> list[str]:
    if not classification:
        return [f"candidate issue #{number} missing alpha classification"]
    if not isinstance(classification, dict):
        return [f"candidate issue #{number} alpha classification must be a JSON object"]

    status = classification.get("status")
    handlers = {
        "blocking": _candidate_issue_blocking_failures,
        "accepted_alpha_limitation": _candidate_issue_accepted_limitation_failures,
        "deferred": _candidate_issue_deferred_failures,
    }
    handler = handlers.get(status)
    if handler:
        return handler(root, manifest, number, classification)
    return [f"candidate issue #{number} has invalid classification {status!r}"]


def _candidate_issue_blocking_failures(
    _root: Path,
    _manifest: dict[str, Any],
    number: str,
    _classification: dict[str, Any],
) -> list[str]:
    return [f"candidate issue #{number} is still blocking"]


def _candidate_issue_accepted_limitation_failures(
    root: Path,
    manifest: dict[str, Any],
    number: str,
    classification: dict[str, Any],
) -> list[str]:
    failures = _validate_issue_evidence_requirements(number, classification)
    docs_path = classification.get("docs_path")
    known_limitations = manifest.get("known_limitations_page")
    if not docs_path:
        failures.append(f"candidate issue #{number} accepted limitation missing docs_path")
        return failures
    docs_path_failures = _repo_relative_path_exists(
        root,
        docs_path,
        f"candidate issue #{number} accepted limitation docs_path",
    )
    if docs_path_failures:
        failures.extend(docs_path_failures)
        return failures
    if docs_path != known_limitations:
        failures.append(
            f"candidate issue #{number} accepted limitation must use known_limitations_page "
            f"{known_limitations!r}, got {docs_path!r}"
        )
        return failures
    return failures


def _candidate_issue_deferred_failures(
    _root: Path,
    _manifest: dict[str, Any],
    number: str,
    classification: dict[str, Any],
) -> list[str]:
    failures = _validate_issue_evidence_requirements(number, classification)
    if not classification.get("rationale"):
        failures.append(f"candidate issue #{number} deferred classification missing rationale")
    return failures


def _candidate_issue_is_manifest_resolved(
    number: str,
    issue: dict[str, Any],
    classification: dict[str, Any],
) -> bool:
    return str(issue.get("number")) == number and _candidate_issue_is_closed(issue) and classification.get("status") == "blocking"


def _validate_omitted_manifest_blockers(
    manifest_classifications: dict[str, dict[str, Any]],
    issue_rows: list[dict[str, Any]],
    resolved_rows: list[dict[str, Any]],
) -> list[str]:
    snapshot_issue_numbers = {
        str(issue.get("number"))
        for issue in issue_rows
        if issue.get("number") is not None
    }
    resolved_by_number = {
        str(issue.get("number")): issue
        for issue in resolved_rows
        if issue.get("number") is not None
    }

    failures: list[str] = []
    for number, classification in sorted(manifest_classifications.items()):
        if number in snapshot_issue_numbers or classification.get("status") != "blocking":
            continue
        proof = resolved_by_number.get(number)
        if proof is None:
            failures.append(
                f"candidate issue snapshot missing manifest-tracked blocking issue #{number}; "
                "include it in issue_snapshot or resolved_manifest_issues"
            )
            continue
        if not _candidate_issue_is_closed(proof):
            failures.append(f"candidate resolved_manifest_issues issue #{number} must have state CLOSED")
    return failures


def _validate_candidate_issues(
    root: Path,
    manifest: dict[str, Any],
    evidence: dict[str, Any],
    issues: Any | None,
) -> list[str]:
    issue_rows = _candidate_issue_rows(issues)
    if issue_rows is None:
        return [
            "candidate independent issue snapshot missing: pass --issues-json; "
            "an issue_snapshot embedded in the evidence bundle is not independent proof"
        ]

    failures: list[str] = []
    policy = manifest.get("public_alpha_predicate", {}).get("required_issue_query", {})
    classifications = evidence.get("issue_classifications", {})
    if not isinstance(classifications, dict):
        return ["candidate issue_classifications must be a JSON object"]
    manifest_classifications = _manifest_issue_classifications(manifest)
    resolved_rows = _candidate_resolved_manifest_issue_rows(evidence)
    if resolved_rows is None:
        failures.append("candidate resolved_manifest_issues must be an issue snapshot object or list")
        resolved_rows = []
    failures.extend(_validate_omitted_manifest_blockers(manifest_classifications, issue_rows, resolved_rows))

    for issue in issue_rows:
        number = str(issue.get("number"))
        manifest_classification = manifest_classifications.get(number)
        if manifest_classification and _candidate_issue_is_manifest_resolved(number, issue, manifest_classification):
            continue
        if not _candidate_issue_is_open(issue):
            continue
        labels = _candidate_issue_label_names(issue)
        if not _candidate_issue_is_relevant(policy, labels) and manifest_classification is None:
            continue
        classification = manifest_classification or classifications.get(number)
        if isinstance(classification, dict):
            status = classification.get("status")
            if status in {"accepted_alpha_limitation", "deferred"} and number not in manifest_classifications:
                failures.append(
                    f"candidate issue #{number} {status} classification must be tracked in public_alpha_issue_ledger"
                )
                continue
        failures.extend(_validate_candidate_issue_classification(root, manifest, number, classification))
    return failures


def validate_candidate(
    root: Path,
    manifest: dict[str, Any],
    evidence: dict[str, Any],
    issues: Any | None = None,
    expected_commit: str | None = None,
    expected_artifact_shas: dict[str, str] | None = None,
) -> list[str]:
    failures = validate_contract(root, manifest)
    if not isinstance(evidence, dict):
        failures.append("candidate evidence must be a JSON object")
        return failures

    failures.extend(_candidate_selector_failures(manifest, evidence))
    failures.extend(_candidate_commit_metadata_failures(evidence))
    failures.extend(_candidate_expected_commit_failures(evidence, expected_commit))
    failures.extend(_candidate_expected_artifact_sha_failures(evidence, expected_artifact_shas))

    known_limitations = manifest.get("known_limitations_page")
    if known_limitations:
        known_limitations_failures = _repo_relative_path_exists(
            root,
            known_limitations,
            "candidate known limitations page",
        )
        if known_limitations_failures:
            failures.append("candidate known limitations page is missing")
            failures.extend(known_limitations_failures)

    tests = _extract_requires_gpu_tests(root)
    failures.extend(_validate_candidate_deferred_waivers(manifest, tests))
    failures.extend(_validate_candidate_artifacts(root, manifest, evidence))
    failures.extend(_validate_candidate_gpu_report(root, manifest, evidence))
    failures.extend(_validate_candidate_benchmark_report(root, manifest, evidence))
    failures.extend(_validate_candidate_issues(root, manifest, evidence, issues))

    return failures


def _coerce_lifetime_stdout_lines(stdout_artifact_or_path: Any) -> list[str]:
    if stdout_artifact_or_path is None:
        return []
    if isinstance(stdout_artifact_or_path, (list, tuple)):
        return [str(line) for line in stdout_artifact_or_path]
    if isinstance(stdout_artifact_or_path, Path):
        try:
            return stdout_artifact_or_path.read_text(encoding="utf-8", errors="ignore").splitlines()
        except OSError as exc:
            raise RuntimeError(f"lifetime stdout artifact unreadable: {stdout_artifact_or_path} ({exc})") from exc
    if isinstance(stdout_artifact_or_path, str):
        # A file path cannot contain newlines and cannot have a component
        # longer than NAME_MAX (255 on Linux); strings that violate either
        # are definitely raw content. Skip the path probe in those cases so
        # we don't trip OSError [Errno 36] ENAMETOOLONG on Linux, which is
        # what Path.exists() does when the argument is too long to stat
        # (Windows tolerates this silently, masking the bug locally).
        looks_like_path = (
            "\n" not in stdout_artifact_or_path
            and all(len(part) <= 255 for part in stdout_artifact_or_path.split("/"))
            and all(len(part) <= 255 for part in stdout_artifact_or_path.split("\\"))
        )
        if looks_like_path:
            try:
                candidate = Path(stdout_artifact_or_path)
                if candidate.exists() and candidate.is_file():
                    try:
                        return candidate.read_text(encoding="utf-8", errors="ignore").splitlines()
                    except OSError as exc:
                        raise RuntimeError(f"lifetime stdout artifact unreadable: {candidate} ({exc})") from exc
            except OSError:
                # Defensive: any other path-probe error (permissions,
                # weird filesystem state) — treat as content rather than
                # surfacing a confusing path-related error for raw stdout.
                pass
        return stdout_artifact_or_path.splitlines()
    raise RuntimeError(f"lifetime stdout artifact has unsupported type: {type(stdout_artifact_or_path).__name__}")


def _parse_lifetime_lines(marker: str, lines: Iterable[str]) -> tuple[list[dict[str, Any]], list[str]]:
    entries: list[dict[str, Any]] = []
    failures: list[str] = []
    for raw_line in lines:
        if not raw_line.startswith(marker):
            continue
        payload_text = raw_line[len(marker) :].strip()
        if not payload_text:
            continue
        try:
            payload = json.loads(payload_text)
        except json.JSONDecodeError as exc:
            failures.append(f"lifetime line is not valid JSON: {payload_text!r} ({exc})")
            continue
        if not isinstance(payload, dict):
            failures.append(f"lifetime line payload must be a JSON object: {payload_text!r}")
            continue
        entries.append(payload)
    return entries, failures


def validate_lifetime_accounting_proof(
    manifest_section: dict[str, Any],
    stdout_artifact_or_path: Any,
) -> tuple[bool, list[str]]:
    """Validate [GS-LIFETIME] JSON lines emitted by the lifetime-proof fixture.

    `manifest_section` is the `lifetime_accounting_proof` block from the manifest.
    `stdout_artifact_or_path` may be a `Path`, a string containing either a
    filesystem path or raw stdout, or an iterable of lines.

    Returns `(passed, reasons)` where `reasons` is the list of human-readable
    failure descriptions (empty when `passed=True`).
    """
    reasons: list[str] = []
    if not isinstance(manifest_section, dict):
        return False, ["lifetime_accounting_proof manifest section must be a JSON object"]

    marker = manifest_section.get("stdout_marker")
    if not isinstance(marker, str) or not marker:
        return False, ["lifetime_accounting_proof.stdout_marker must be a non-empty string"]

    required_scenarios = manifest_section.get("required_scenarios", [])
    if not isinstance(required_scenarios, list) or not required_scenarios:
        return False, ["lifetime_accounting_proof.required_scenarios must be a non-empty list"]

    metric_fields = manifest_section.get("scenario_metric_fields", {}) or {}
    thresholds_bytes = manifest_section.get("thresholds_bytes", {}) or {}
    thresholds_counts = manifest_section.get("thresholds_counts", {}) or {}
    advisory_fields = manifest_section.get("advisory_fields", []) or []
    advisory_sentinel = manifest_section.get("advisory_sentinel_value")
    # advisory_fields_strict_for maps scenario -> [advisory_field, ...] for
    # scenarios where the advisory field MUST be present in the entry. The
    # sentinel value remains a tolerated "not measured this run" signal in
    # strict scenarios (it is the absence of the field, not the sentinel,
    # that masks regressions like the orphan threshold never being enforced).
    advisory_fields_strict_for = manifest_section.get("advisory_fields_strict_for", {}) or {}

    try:
        lines = _coerce_lifetime_stdout_lines(stdout_artifact_or_path)
    except RuntimeError as exc:
        return False, [str(exc)]

    entries, parse_failures = _parse_lifetime_lines(marker, lines)
    reasons.extend(parse_failures)

    by_scenario: dict[str, list[dict[str, Any]]] = {}
    for entry in entries:
        scenario = entry.get("scenario")
        if not isinstance(scenario, str) or not scenario:
            reasons.append(f"lifetime entry missing scenario name: {entry!r}")
            continue
        by_scenario.setdefault(scenario, []).append(entry)

    for scenario in required_scenarios:
        scenario_entries = by_scenario.get(scenario, [])
        count = len(scenario_entries)
        if count == 0:
            reasons.append(f"lifetime scenario missing from stdout: {scenario}")
        elif count > 1:
            # Codex P1 review on PR #390: required scenarios must appear
            # EXACTLY once. Concatenated or stale logs can otherwise
            # contribute entries that satisfy required coverage even
            # when the latest run omitted scenarios. Any duplicate (any
            # mix of passed=true/false) is treated as suspect.
            reasons.append(
                f"lifetime scenario {scenario} reported {count} entries; "
                f"expected exactly one (duplicate lifetime entry -- "
                f"concatenated or stale logs)"
            )

    for scenario, scenario_entries in by_scenario.items():
        for entry in scenario_entries:
            if entry.get("passed") is not True:
                fail_reason = entry.get("fail_reason") or "no fail_reason reported"
                reasons.append(f"lifetime scenario {scenario} reported passed=false: {fail_reason}")
                # Continue with other checks so the failure surface is complete.

            # Byte-threshold check using the scenario-specific metric field.
            byte_threshold = thresholds_bytes.get(scenario)
            metric_field = metric_fields.get(scenario)
            if byte_threshold is not None:
                if not metric_field:
                    reasons.append(
                        f"lifetime scenario {scenario} has bytes threshold but no scenario_metric_fields entry"
                    )
                else:
                    metric_value = entry.get(metric_field)
                    if metric_value is None:
                        reasons.append(
                            f"lifetime scenario {scenario} missing metric field {metric_field!r}"
                        )
                    elif not _is_json_number(metric_value):
                        reasons.append(
                            f"lifetime scenario {scenario} metric {metric_field} must be numeric, got {metric_value!r}"
                        )
                    elif metric_value > byte_threshold:
                        reasons.append(
                            f"lifetime scenario {scenario} {metric_field}={metric_value} exceeds threshold {byte_threshold}"
                        )
            elif metric_field:
                # Codex P2 review on PR #390: defense-in-depth. When the
                # scenario declares a metric field (via
                # scenario_metric_fields) but no corresponding
                # thresholds_bytes entry, the original code silently
                # skipped the byte check entirely -- a manifest typo or
                # accidental key removal could disable the byte guard
                # while still letting the runtime pass arbitrarily large
                # rd_bytes_leaked values. The schema validator normally
                # rejects this at contract time, but if someone edits the
                # schema check out the runtime must still refuse to
                # silently accept entries that report a real numeric
                # value in the metric field with no threshold.
                metric_value = entry.get(metric_field)
                if metric_value is not None and _is_json_number(metric_value):
                    reasons.append(
                        f"lifetime scenario {scenario} {metric_field}={metric_value} "
                        f"cannot be enforced because thresholds_bytes.{scenario} is not "
                        f"declared (byte threshold not declared (manifest invariant); the "
                        f"schema check should have rejected this)"
                    )

            # Strict-required advisory fields: scenarios listed in
            # advisory_fields_strict_for MUST report each named field, even if
            # the value is the sentinel. A silently missing field would
            # otherwise let the count threshold go unenforced (e.g.
            # stringname_orphans dropping stringname_orphan_delta entirely).
            strict_required_for_scenario = advisory_fields_strict_for.get(scenario, []) or []
            for required_field in strict_required_for_scenario:
                if required_field not in entry:
                    reasons.append(
                        f"lifetime scenario {scenario} missing required advisory field {required_field!r} "
                        f"(advisory_fields_strict_for requires it; sentinel {advisory_sentinel!r} is tolerated)"
                    )

            # Advisory-field checks. -1 sentinel means "not measured this run".
            for advisory_field in advisory_fields:
                if advisory_field not in entry:
                    # Absent fields are tolerated for non-strict scenarios.
                    # Strict-required scenarios already failed above.
                    continue
                value = entry.get(advisory_field)
                if advisory_sentinel is not None and value == advisory_sentinel:
                    continue
                # Map advisory field to a thresholds_counts key via the
                # shared ADVISORY_FIELD_STRICT_BINDINGS table. Fall back to
                # the advisory field name itself when no explicit binding
                # is declared (legacy behaviour).
                binding = ADVISORY_FIELD_STRICT_BINDINGS.get(advisory_field)
                if binding is not None:
                    _, count_threshold_key = binding
                else:
                    count_threshold_key = advisory_field
                count_threshold = thresholds_counts.get(count_threshold_key)
                if count_threshold is None:
                    if binding is not None:
                        # Codex P2 review on PR #390: defense-in-depth.
                        # When the manifest binds this advisory field to a
                        # count threshold key but the threshold is missing,
                        # never silently skip enforcement -- the schema
                        # check normally rejects this at contract time,
                        # but if someone edits the schema check out the
                        # runtime must still refuse to pass arbitrarily
                        # large deltas.
                        reasons.append(
                            f"lifetime scenario {scenario} advisory field "
                            f"{advisory_field}={value} cannot be enforced "
                            f"because thresholds_counts.{count_threshold_key} "
                            f"is not declared (manifest invariant; the schema "
                            f"check should have rejected this)"
                        )
                    continue
                if not _is_json_number(value):
                    reasons.append(
                        f"lifetime scenario {scenario} advisory field {advisory_field} must be numeric, got {value!r}"
                    )
                    continue
                if value > count_threshold:
                    reasons.append(
                        f"lifetime scenario {scenario} {advisory_field}={value} exceeds threshold {count_threshold}"
                    )

    return (not reasons), reasons


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=("contract", "candidate", "lifetime"), default="contract")
    parser.add_argument(
        "--write-requires-gpu-rows",
        action="store_true",
        help="write the manifest's requires_gpu_test_snapshot.rows_file from the tree and exit (review the diff)",
    )
    parser.add_argument("--manifest", default=str(DEFAULT_MANIFEST))
    parser.add_argument("--candidate-evidence", default=None)
    parser.add_argument("--issues-json", default=None)
    parser.add_argument(
        "--expected-commit",
        default=None,
        help=(
            "Commit SHA the release is publishing (candidate mode). The evidence bundle's "
            "'commit' must equal it exactly, so a stale-but-internally-consistent bundle "
            "cannot authorize publishing a different commit's binaries."
        ),
    )
    parser.add_argument(
        "--artifact-sha",
        action="append",
        default=[],
        metavar="GROUP=SHA256",
        type=_parse_artifact_sha_arg,
        help=(
            "Bind an evidence artifact group to the sha256 of the archive actually built for "
            "this release (candidate mode, repeatable). The bundle must record exactly this "
            "digest for that group."
        ),
    )
    parser.add_argument(
        "--lifetime-stdout",
        default=None,
        help="Path to stdout artifact containing [GS-LIFETIME] JSON lines (required for --mode lifetime).",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    args = _build_parser().parse_args(argv)
    manifest_path = Path(args.manifest).resolve()
    root = manifest_path.parents[2]
    manifest = _load_json(manifest_path)

    if args.write_requires_gpu_rows:
        rows_rel = manifest.get("requires_gpu_test_snapshot", {}).get("rows_file")
        rows_path, path_failures = _repo_relative_path(root, rows_rel, "requires_gpu_test_snapshot.rows_file")
        if path_failures or rows_path is None:
            print("; ".join(path_failures) or "requires_gpu_test_snapshot.rows_file missing", file=sys.stderr)
            return 2
        rows = _requires_gpu_rows(_extract_requires_gpu_tests(root))
        rows_path.write_text(_render_requires_gpu_rows(rows), encoding="utf-8", newline="\n")
        print(f"wrote {len(rows)} RequiresGPU cases to {rows_rel}")
        return 0

    if args.mode == "contract":
        failures = validate_contract(root, manifest)
    elif args.mode == "lifetime":
        if not args.lifetime_stdout:
            print("--lifetime-stdout is required in lifetime mode", file=sys.stderr)
            return 2
        # Codex P2 review on PR #390 (comment #3294976919): run the schema
        # validator BEFORE invoking validate_lifetime_accounting_proof so
        # standalone lifetime runs cannot silently accept a malformed
        # manifest. Without this, e.g. removing advisory_fields_strict_for
        # or thresholds_counts.stringname_orphans_max would slip past the
        # lifetime gate because the runtime treats the bound advisory
        # field as optional. The strictest interpretation -- no opt-out
        # flag -- is intentional: any workflow that invokes lifetime mode
        # by itself (local checks, CI lifetime jobs) must satisfy the
        # same schema invariants that contract mode enforces.
        schema_failures = _validate_lifetime_accounting_proof_schema(manifest)
        if schema_failures:
            print("Renderer release gate lifetime schema check failed:")
            for failure in schema_failures:
                print(f" - {failure}")
            return 1
        section = manifest.get("lifetime_accounting_proof")
        if not isinstance(section, dict):
            print("manifest is missing lifetime_accounting_proof section", file=sys.stderr)
            return 2
        passed, reasons = validate_lifetime_accounting_proof(section, Path(args.lifetime_stdout))
        failures = reasons if not passed else []
    else:
        if not args.candidate_evidence:
            print("--candidate-evidence is required in candidate mode", file=sys.stderr)
            return 2
        if not args.issues_json:
            print(
                "--issues-json is required in candidate mode; an issue snapshot embedded "
                "in the candidate evidence cannot certify its own blocker set",
                file=sys.stderr,
            )
            return 2
        evidence_path = Path(args.candidate_evidence).resolve()
        issues_path = Path(args.issues_json).resolve()
        if evidence_path == issues_path or evidence_path.samefile(issues_path):
            print(
                "--candidate-evidence and --issues-json must identify different files; "
                "the evidence bundle cannot certify its own blocker set",
                file=sys.stderr,
            )
            return 2
        evidence = _load_json(evidence_path)
        issues = _load_json(issues_path)
        artifact_shas: dict[str, str] = {}
        for group, digest in args.artifact_sha:
            previous = artifact_shas.get(group)
            if previous is not None and previous != digest:
                print(
                    f"--artifact-sha specified twice for {group} with different digests "
                    f"({previous} vs {digest})",
                    file=sys.stderr,
                )
                return 2
            artifact_shas[group] = digest
        failures = validate_candidate(
            root,
            manifest,
            evidence,
            issues,
            expected_commit=args.expected_commit,
            expected_artifact_shas=artifact_shas,
        )

    if failures:
        print("Renderer release gate check failed:")
        for failure in failures:
            print(f" - {failure}")
        return 1

    print(f"Renderer release gate {args.mode} check passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
