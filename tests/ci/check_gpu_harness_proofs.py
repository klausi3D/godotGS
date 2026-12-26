#!/usr/bin/env python3
"""Guard: two proofs cannot drop out of the GPU harness unnoticed (#622, #54).

A `[RequiresGPU]` case only runs when a batch in `tests/ci/run_gpu_harness.py` selects it by
name. A retag, a narrower filter or a new exclude takes it out without anything going red, and
a case that lost its discriminating assertion stays green. This guard pins both, for the sort
ORDER oracles and for the overlap-record DROP proof. It reads source only: no GPU, no binary.

## 1. Sort order (#622)

The batch `GpuSorting` was REQUIRED, but its filter `*Sort*][RequiresGPU]*` matched no case that
checks the order of a GPU sort: those cases said "sort" only after `][RequiresGPU]`. Checked:

  1. `GpuSorting` exists and is in `REQUIRED_BATCHES`, so a failing order oracle reds CI.
  2. Every oracle in `REQUIRED_ORDER_ORACLES` exists exactly once in `test_gpu_sorting.h`,
     carries `[RequiresGPU]`, and is SELECTED by that batch.
  3. Every oracle still contains its order assertion (GPU output against an ascending or a
     CPU-reference order). Without it a wrong sort would pass (#690/#692 shape).

## 2. Overlap-record drop (#54)

`test_overflow_drop_telemetry` (`modules/gaussian_splatting/tests/tile_renderer_regression_test.cpp`)
is the module's ONLY on-GPU proof that a real binning overlap-record drop raises the always-on
C4b drop telemetry, and that it does NOT fire without a drop. Its batch `TileRenderer` is
ADVISORY, and there `0 tests matched` counts as success. Checked:

  1. The batch that is this case's home EXISTS in `run_gpu_harness.py`.
  2. The case exists exactly ONCE, found by its human-readable name suffix (so the guard
     survives a tag change it is meant to catch, rather than failing to find the case at all).
  3. The case still carries `[RequiresGPU]`, without which the harness never runs it.
  4. The case is SELECTED by that batch: matched by one of its filters AND not subtracted by
     any of its `excludes`.
  5. The case's body actually CALLS the drop-telemetry method -- a case that kept the name but
     stopped invoking the real test would be hollow. The call's return is bound to `result`,
     followed by a bare `CHECK(result.passed);` (or REQUIRE), and the case never writes
     `result.passed` itself -- otherwise a failing proof would pass the doctest.
  6. The method body still contains the three things that make it discriminate:
     the forced-low overlap budget that provokes the drop (every write of it a plain integer
     literal <= 1,000,000; a non-literal value fails closed), the CONTROL assertion (a
     non-overflowing scene must NOT move the counter), and the OVERFLOW assertion (a dense
     overflowing scene MUST move it). A body that lost the control assertion would pass on a
     counter that ticks unconditionally; one that lost the overflow assertion proves nothing.
  7. The workloads are real: `g_gpu_sorting_config.load_from_project_settings()` runs between
     the low write and the first render (the renderer reads the cached config); all four
     counter values are assigned once, from `tile_renderer->get_overflow_drop_events()`, in
     baseline/run/after order per phase; the CONTROL run uses a literal splat count <= 2048 and
     the OVERFLOW run uses `OVERFLOW_TEST_SPLAT_COUNT`, itself a literal >= the forced budget;
     both frame counts are literals >= 1. Readback latency (how many frames are ENOUGH) is not
     modelled -- that limit is declared, not closed.

`TileRenderer` is advisory. This guard makes the proof impossible to lose SILENTLY -- a
de-selected or hollowed case now reds the guard lane, which is required. It does not make a
FAILING case red the GPU gate; that needs the batch promoted to `REQUIRED_BATCHES`, which ADR
`docs/architecture/adr-phase1-guard-hardening.md` section 5.5 gates on promotion evidence recorded on
the runner (the #643 exclusion that also blocked it was retired by #1165). Stated
here rather than left implicit.

## Selection and failure

Selection uses the port of doctest's own `wildcmp` from check_test_lane_coverage.py
(case-insensitive, `[`/`]` literal), not `fnmatch`, which would read `[...]` as a character
class. Comments are blanked first, so a commented-out call or assertion is not live code.
Anything missing, renamed or found twice FAILS; it is never skipped. `--self-test` runs the
guard's own discrimination cases, so a parser regression that made it vacuous is caught even
when the tree is clean.
"""

from __future__ import annotations

import argparse
import importlib.util
import re
import sys
from pathlib import Path

from check_test_lane_coverage import _doctest_wildcmp as doctest_wildcmp

ROOT = Path(__file__).resolve().parents[2]
HARNESS_PATH = ROOT / "tests" / "ci" / "run_gpu_harness.py"
PROOF_SOURCE = (
    ROOT / "modules" / "gaussian_splatting" / "tests" / "tile_renderer_regression_test.cpp"
)
ORACLE_SOURCE = ROOT / "modules" / "gaussian_splatting" / "tests" / "test_gpu_sorting.h"

# The batch that must gate sort-order correctness. It must exist AND be required.
SORT_BATCH_NAME = "GpuSorting"

# The sort-ORDER oracles that must run in the GpuSorting batch, keyed by the
# case-name SUFFIX (the human phrase after the tag block, unchanged by the
# [GpuSort] retag). The value is a regex that MUST appear inside that case's
# body: its discriminating order/reference assertion. If a wrong sort could not
# fail this assertion, the oracle is not an oracle -- so the guard requires it.
REQUIRED_ORDER_ORACLES: dict[str, str] = {
    # #539: real probe/factory/init under reduced device limits, with 64-bit order proof.
    "Radix device adaptation preserves indirect64 sorting (#539)":
        r"actual\[\s*i\s*\]\s*==\s*expected\[\s*i\s*\]",
    # Actual count-X boundary admission plus complete direct/indirect64 output.
    "Radix capacity respects dispatch X after device adaptation (#539)":
        r"actual\s*==\s*expected\[\s*i\s*\]",
    # Ascending order of the sorted depth buffer (BitonicSort).
    "GPU Bitonic Sorting": r"depth_ptr\[\s*i\s*\]\s*>=\s*depth_ptr\[\s*i\s*-\s*1\s*\]",
    # Exact key order against a hand-computed reference (32-bit radix).
    "Radix sort factory honors 32-bit key layout":
        r"sorted_keys\[\s*i\s*\]\s*==\s*expected_keys\[\s*i\s*\]",
    # Exact key order against a CPU-sorted reference at every workgroup size (8-bit radix).
    "Radix sort 8-bit is correct at all workgroup sizes":
        r"sorted_keys\[\s*i\s*\]\s*==\s*expected_keys\[\s*i\s*\]",
    # The 64-bit block path (and its serial scatter) bit-identical to the legacy kernels and to a stable CPU order.
    "Radix block path sorts 64-bit keys bit-identically to the legacy kernels":
        r"sorted_keys\[\s*i\s*\]\s*!=\s*keys\[\s*order\[\s*i\s*\]\s*\]",
    # Devices without room for the block path (or with partial scatter subgroups) sort with the legacy kernels.
    "Radix sort without room for the block path sorts with the legacy kernels":
        r"sorted_keys\[\s*i\s*\]\s*!=\s*keys\[\s*order\[\s*i\s*\]\s*\]",
}

# The batch that is the overflow-drop case's home. Pinned by name: if the case migrates to
# another batch that is a deliberate decision to record here, not a drift to tolerate silently.
DROP_BATCH_NAME = "TileRenderer"

# The case is located by its human-readable suffix (everything after the tag block), because
# the TAG is exactly what may drift and what this guard must catch. Keying on the full name
# would make a retag look like a deleted case rather than a de-selected one.
CASE_SUFFIX = "Overflow-record drop raises the C4b telemetry counter"

# The C++ method the case must call, and the discriminating content that method must keep.
PROOF_METHOD = "test_overflow_drop_telemetry"
REQUIRED_METHOD_CONTENT: dict[str, str] = {
    # The forced-low global overlap budget is what provokes a real drop. Without it the dense
    # scene fits and the case proves nothing (it would pass on a renderer that never drops).
    # The set_setting CALL, not the path token (the restoring ProjectSettingGuard names it too).
    "forced-low overlap-record budget":
        r"set_setting\(\s*(?:GPUSortingConfig::)?MAX_OVERLAP_RECORDS_PATH\s*,",
    # CONTROL phase: a non-overflowing scene must leave the counter alone. This is what makes
    # the proof discriminate rather than pass on a counter that ticks every frame.
    "control-phase assertion (counter must NOT move without a drop)":
        r"control_after\s*!=\s*control_baseline",
    # OVERFLOW phase: the dense scene must move the counter above its baseline.
    "overflow-phase assertion (counter MUST move on a drop)":
        r"drop_events\s*<=\s*baseline_drop_events",
}

# The two conditions above are the failure TESTS, and a text-presence check on them is not
# enough on its own: keeping `if (control_after != control_baseline)` while turning its body
# into `r.passed = true;` satisfies the regex and inverts the proof. So each condition's
# braced block must also REPORT (assign `r.error_message`) and must not declare success, and
# the method as a whole must contain exactly one `r.passed = true` -- the one at the end,
# reached only when both phases behaved. Cheap structural facts, not semantics.
REQUIRED_FAILURE_BRANCH_CONDITIONS: tuple[str, ...] = (
    r"control_after\s*!=\s*control_baseline",
    r"drop_events\s*<=\s*baseline_drop_events",
)
EXPECTED_PASSED_ASSIGNMENTS = 1
_PASSED_ASSIGN_RE = re.compile(r"\br\.passed\s*=\s*true\s*;")
# A failure branch that reports but does not return falls through to the final success.
_RETURN_R_RE = re.compile(r"\breturn\s+r\s*;")

# The forced-low budget itself, not merely the setting's name: the ProjectSettingGuard that
# restores the setting also names MAX_OVERLAP_RECORDS_PATH, so deleting only the set_setting
# call would leave the name present while the case runs at the 100M default and never drops.
_FORCED_LOW_SET_RE = re.compile(
    r"set_setting\(\s*(?:GPUSortingConfig::)?MAX_OVERLAP_RECORDS_PATH\s*,\s*(\d[\d']*)u?\s*\)"
)
# "Low" = far below the 100,000,000 default. The case uses 100,000 (MIN_OVERLAP_RECORDS).
FORCED_LOW_MAX = 1_000_000

# The two workloads: the CONTROL run (must not drop) and the OVERFLOW run (must drop). Each
# counter read must follow its own run; with a run deleted the two reads sit back to back and
# the phase they belong to proves nothing. `auto render_scene = [&](` is the lambda's
# definition and does not match (no `(` directly after the name).
_RENDER_CALL_RE = re.compile(r"\brender_scene\s*\(")
_CONTROL_READ_RE = re.compile(r"\bcontrol_after\s*=")
_OVERFLOW_READ_RE = re.compile(r"\bdrop_events\s*=")
EXPECTED_RENDER_CALLS = 2

# Every set_setting of the budget (the presence pattern above, without requiring the value to
# parse). Each one must carry a plain integer literal the value check can read: an expression
# such as `200000000 + 0` would otherwise slip past the numeric check, and a second call later
# in the method could raise the budget again after the low one.
_ANY_BUDGET_SET_RE = re.compile(REQUIRED_METHOD_CONTENT["forced-low overlap-record budget"])

# The case's VERDICT. Calling the method is not enough: with `CHECK(result.passed)` deleted or
# replaced by `CHECK(true)`, a failing TestResult no longer fails the doctest, and because the
# batch is advisory nothing else gates it. So the call's result must be bound to `result`, a
# bare `CHECK(result.passed)` / `REQUIRE(result.passed)` must follow the call, and the case must
# not overwrite `result.passed` itself.
_RESULT_BINDING_RE = re.compile(r"\bresult\s*=\s*[^;]*\b" + re.escape(PROOF_METHOD) + r"\s*\(")
_VERDICT_ASSERT_RE = re.compile(r"\b(?:CHECK|REQUIRE)\s*\(\s*result\.passed\s*\)\s*;")
_CASE_PASSED_WRITE_RE = re.compile(r"\bresult\.passed\s*=(?!=)")


def _verdict_problems(case_name: str, live_case_body: str) -> list[str]:
    """The case must assert the proof's verdict (strings and comments already blanked)."""
    problems: list[str] = []
    binding = _RESULT_BINDING_RE.search(live_case_body)
    if binding is None:
        problems.append(
            f"case {case_name!r} does not bind the return of {PROOF_METHOD}() to `result`, so "
            "the proof's verdict is not what the case asserts."
        )
        return problems
    if _VERDICT_ASSERT_RE.search(live_case_body, binding.end()) is None:
        problems.append(
            f"case {case_name!r} no longer asserts `CHECK(result.passed);` (or REQUIRE) after "
            f"calling {PROOF_METHOD}(). A failing proof would then pass the doctest, and the "
            "advisory batch gates nothing else."
        )
    if _CASE_PASSED_WRITE_RE.search(live_case_body) is not None:
        problems.append(
            f"case {case_name!r} assigns `result.passed` itself, overriding the proof's verdict."
        )
    return problems


def _forced_low_problems(method_body: str) -> list[str]:
    """Every budget set_setting must be a readable literal no greater than FORCED_LOW_MAX."""
    problems: list[str] = []
    for match in _ANY_BUDGET_SET_RE.finditer(method_body):
        literal = _FORCED_LOW_SET_RE.match(method_body, match.start())
        if literal is None:
            problems.append(
                f"{PROOF_METHOD} sets max_overlap_records to a value that is not a plain integer "
                "literal, so the guard cannot confirm it stays low. Keep the forced-low budget a "
                f"literal <= {FORCED_LOW_MAX:,}."
            )
        elif int(literal.group(1).replace("'", "")) > FORCED_LOW_MAX:
            problems.append(
                f"{PROOF_METHOD} forces max_overlap_records to {literal.group(1)}, above "
                f"{FORCED_LOW_MAX:,}. The budget must stay far below the 100M default or the "
                "dense scene fits and nothing is dropped."
            )
    return problems


# Review round 4 (#1042). `set_setting` only changes ProjectSettings; the renderer reads the
# CACHED `g_gpu_sorting_config` (tile_renderer.cpp get_overlap_records_hard_cap()). Without the
# reload between the low write and the first workload the 100M default stays in force and the
# dense scene need not overflow.
_CONFIG_RELOAD_RE = re.compile(r"\bg_gpu_sorting_config\s*\.\s*load_from_project_settings\s*\(\s*\)\s*;")

# The four counter reads, each of which must come from the renderer's telemetry getter. A
# fabricated value (`drop_events = baseline_drop_events + 1;`) would make the proof pass
# whatever the renderer does. Order in the method: baseline, CONTROL run, after, baseline,
# OVERFLOW run, after.
_COUNTER_VARS: tuple[str, ...] = (
    "control_baseline", "control_after", "baseline_drop_events", "drop_events",
)
_GETTER_READ = r"\s*=\s*tile_renderer\s*->\s*get_overflow_drop_events\s*\(\s*\)\s*;"

# The discriminating workload arguments. The CONTROL run must be small (a literal splat count
# <= CONTROL_MAX_SPLATS) and the OVERFLOW run must use OVERFLOW_TEST_SPLAT_COUNT, whose value
# must be at least the forced-low budget. Swapping either argument keeps the count and order of
# calls while erasing the no-overflow / overflow contrast. Frame counts are pinned only as
# literals >= 1 (a zero-frame run renders nothing); readback latency is NOT modelled.
CONTROL_MAX_SPLATS = 2048
OVERFLOW_COUNT_NAME = "OVERFLOW_TEST_SPLAT_COUNT"
_RENDER_ARGS_RE = re.compile(r"\brender_scene\s*\(\s*([^,()]+?)\s*,\s*([^,()]+?)\s*,")
_INT_LITERAL_RE = re.compile(r"(\d[\d']*)u?")
_OVERFLOW_COUNT_DEF_RE = re.compile(
    r"\bstatic\s+constexpr\s+uint32_t\s+" + OVERFLOW_COUNT_NAME + r"\s*=\s*([^;]+?)\s*;"
)


def _literal(token: str) -> int | None:
    m = _INT_LITERAL_RE.fullmatch(token.strip())
    return None if m is None else int(m.group(1).replace("'", ""))


def _workload_problems(method_body: str) -> list[str]:
    """Reload after the low write, getter-backed counter reads, discriminating arguments."""
    problems: list[str] = []
    calls = list(_RENDER_CALL_RE.finditer(method_body))
    first_set = _ANY_BUDGET_SET_RE.search(method_body)
    first_call = calls[0].start() if calls else len(method_body)
    if first_set is not None:
        reload = _CONFIG_RELOAD_RE.search(method_body, first_set.end())
        if reload is None or reload.start() > first_call:
            problems.append(
                f"{PROOF_METHOD} no longer calls `g_gpu_sorting_config.load_from_project_settings();` "
                "between the forced-low set_setting and the first render_scene(). The renderer reads "
                "the cached config, so the 100M default would stay in force and nothing overflows."
            )

    positions: dict[str, int] = {}
    for var in _COUNTER_VARS:
        writes = list(re.finditer(r"\b" + var + r"\s*=(?!=)", method_body))
        backed = re.search(r"\b" + var + _GETTER_READ, method_body)
        if len(writes) != 1 or backed is None or backed.start() != writes[0].start():
            problems.append(
                f"{PROOF_METHOD}: `{var}` must be assigned exactly once, from "
                "`tile_renderer->get_overflow_drop_events()`. A fabricated or overwritten value "
                "makes the phase pass regardless of the renderer's telemetry."
            )
        else:
            positions[var] = backed.start()
    if len(positions) == len(_COUNTER_VARS) and len(calls) == EXPECTED_RENDER_CALLS:
        order = [positions["control_baseline"], calls[0].start(), positions["control_after"],
                 positions["baseline_drop_events"], calls[1].start(), positions["drop_events"]]
        if order != sorted(order):
            problems.append(
                f"{PROOF_METHOD}: each baseline read must precede its render_scene() run and each "
                "after-read must follow it (control_baseline, CONTROL run, control_after, "
                "baseline_drop_events, OVERFLOW run, drop_events)."
            )

    if len(calls) != EXPECTED_RENDER_CALLS:
        return problems  # the workload-order check in analyze() already reports this
    parsed = [_RENDER_ARGS_RE.match(method_body, c.start()) for c in calls]
    if any(p is None for p in parsed):
        problems.append(
            f"{PROOF_METHOD}: a render_scene() call's splat-count and frame arguments cannot be "
            "read (nested call or expression); keep them plain so the guard can pin them."
        )
        return problems
    calls = parsed
    control_count = _literal(calls[0].group(1))
    if control_count is None or control_count > CONTROL_MAX_SPLATS:
        problems.append(
            f"{PROOF_METHOD}: the CONTROL render_scene() splat count is `{calls[0].group(1)}`, "
            f"expected an integer literal <= {CONTROL_MAX_SPLATS}. A large control scene can "
            "overflow, so the control phase no longer shows the counter stays put without a drop."
        )
    if calls[1].group(1) != OVERFLOW_COUNT_NAME:
        problems.append(
            f"{PROOF_METHOD}: the OVERFLOW render_scene() splat count is `{calls[1].group(1)}`, "
            f"expected `{OVERFLOW_COUNT_NAME}`. A small overflow scene fits the budget and never "
            "drops."
        )
    for label, call in (("CONTROL", calls[0]), ("OVERFLOW", calls[1])):
        frames = _literal(call.group(2))
        if frames is None or frames < 1:
            problems.append(
                f"{PROOF_METHOD}: the {label} render_scene() frame count is `{call.group(2)}`, "
                "expected an integer literal >= 1. A run with no frames renders nothing."
            )
    return problems


def _overflow_count_problems(text: str, method_body: str) -> list[str]:
    """OVERFLOW_TEST_SPLAT_COUNT must be a literal no smaller than the forced-low budget."""
    defs = list(_OVERFLOW_COUNT_DEF_RE.finditer(text))
    budgets = [
        int(m.group(1).replace("'", ""))
        for m in (_FORCED_LOW_SET_RE.match(method_body, s.start())
                  for s in _ANY_BUDGET_SET_RE.finditer(method_body))
        if m is not None
    ]
    value = _literal(defs[0].group(1)) if len(defs) == 1 else None
    floor = max(budgets) if budgets else None
    if value is None or (floor is not None and value < floor):
        return [
            f"`static constexpr uint32_t {OVERFLOW_COUNT_NAME}` must be defined once as an integer "
            f"literal >= the forced-low budget ({floor}); found {[d.group(1) for d in defs]}. Fewer "
            "splats than budgeted records cannot be relied on to overflow."
        ]
    return []

_STRING_LITERAL_RE = re.compile(r'"(?:[^"\\\n]|\\.)*"')


def _blank_strings(text: str) -> str:
    """Blank string-literal contents (length-preserving) so a quoted name is not a call."""
    return _STRING_LITERAL_RE.sub(lambda m: '"' + " " * (len(m.group(0)) - 2) + '"', text)


def _call_re(name: str) -> re.Pattern[str]:
    return re.compile(r"\b" + re.escape(name) + r"\s*\(")

_CASE_RE = re.compile(r'TEST_CASE\(\s*"((?:[^"\\]|\\.)*)"\s*\)\s*\{')
_METHOD_RE_TEMPLATE = r"TileRendererRegressionTest::TestResult\s+TileRendererRegressionTest::{name}\s*\("
_LINE_COMMENT_RE = re.compile(r"//[^\n]*")
_BLOCK_COMMENT_RE = re.compile(r"/\*.*?\*/", re.DOTALL)


def _blank_comments(text: str) -> str:
    """Replace every comment's characters with spaces, preserving length and newlines.

    Without this, commenting out the call to the proof method --

        result.passed = true;  // regression_test->test_overflow_drop_telemetry(local_device);

    -- would still satisfy a substring check for the method name, and the guard would report
    a case that exercises nothing. Offsets are preserved so positions stay meaningful."""

    def blank(match: re.Match[str]) -> str:
        return "".join("\n" if ch == "\n" else " " for ch in match.group(0))

    return _LINE_COMMENT_RE.sub(blank, _BLOCK_COMMENT_RE.sub(blank, text))


def _braced_block_after(text: str, index: int) -> str | None:
    """Return the brace-matched `{ ... }` that starts at or after `index`, or None."""
    open_brace = text.find("{", index)
    if open_brace == -1:
        return None
    depth = 1
    i = open_brace + 1
    n = len(text)
    while i < n and depth > 0:
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
        i += 1
    return text[open_brace + 1 : i]


def _load_harness():
    spec = importlib.util.spec_from_file_location("gs_gpu_harness_proofs", HARNESS_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot import {HARNESS_PATH}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def _iter_cases(text: str) -> list[tuple[str, str]]:
    """Return (case_name, case_body) for each TEST_CASE, body via brace matching."""
    cases: list[tuple[str, str]] = []
    for match in _CASE_RE.finditer(text):
        depth = 1
        i = match.end()
        n = len(text)
        while i < n and depth > 0:
            ch = text[i]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
            i += 1
        cases.append((match.group(1), text[match.end() : i]))
    return cases


def _extract_method_body(text: str, method_name: str) -> str | None:
    """Return the brace-matched body of a TileRendererRegressionTest method DEFINITION, or
    None when the definition is absent (the declaration alone is not enough)."""
    match = re.search(_METHOD_RE_TEMPLATE.format(name=re.escape(method_name)), text)
    if match is None:
        return None
    open_brace = text.find("{", match.end())
    if open_brace == -1:
        return None
    depth = 1
    i = open_brace + 1
    n = len(text)
    while i < n and depth > 0:
        ch = text[i]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
        i += 1
    return text[open_brace + 1 : i]


def _selection(harness, batch_name: str, case_name: str) -> tuple[bool, list[str], list[str]]:
    """Return (batch_exists, matching_filters, swallowing_excludes) for `batch_name`."""
    spec = next((b for b in harness.BATCHES if b.name == batch_name), None)
    if spec is None:
        return False, [], []
    matched = [f for f in spec.filters if doctest_wildcmp(case_name, f)]
    swallowed = [e for e in spec.excludes if doctest_wildcmp(case_name, e)]
    return True, matched, swallowed


def analyze_sort_order(harness) -> list[str]:
    """Section 1: the required GpuSorting batch really checks the order of a GPU sort."""
    if not ORACLE_SOURCE.is_file():
        return [f"missing sort-order oracle source: {ORACLE_SOURCE.relative_to(ROOT)}"]

    problems: list[str] = []
    if SORT_BATCH_NAME not in {b.name for b in harness.BATCHES}:
        return [
            f"run_gpu_harness.py has no batch named {SORT_BATCH_NAME!r}; the sort-order oracles "
            "have no required home."
        ]
    if SORT_BATCH_NAME not in set(harness.REQUIRED_BATCHES):
        problems.append(
            f"batch {SORT_BATCH_NAME!r} is not in REQUIRED_BATCHES. Sort-order oracles that only "
            "run in an advisory batch cannot fail CI. Keep GpuSorting required."
        )

    text = _blank_comments(ORACLE_SOURCE.read_text(encoding="utf-8", errors="replace"))
    cases = _iter_cases(text)
    for suffix, assertion_re in REQUIRED_ORDER_ORACLES.items():
        matches = [(name, body) for (name, body) in cases if name.endswith(suffix)]
        if len(matches) != 1:
            problems.append(
                f"sort-order oracle suffix {suffix!r} matched {len(matches)} TEST_CASE(s) in "
                f"{ORACLE_SOURCE.name} (expected exactly 1). A renamed or duplicated oracle must "
                "be reconciled, not silently tolerated."
            )
            continue
        name, body = matches[0]
        if "[RequiresGPU]" not in name:
            problems.append(
                f"oracle {name!r} lost its [RequiresGPU] tag; the GPU harness would never run it."
            )
        _, matched_filters, swallowing_excludes = _selection(harness, SORT_BATCH_NAME, name)
        if not matched_filters or swallowing_excludes:
            problems.append(
                f"oracle {name!r} is NOT selected by the {SORT_BATCH_NAME} batch (filters matched: "
                f"{matched_filters}, excludes matched: {swallowing_excludes}), so no required batch "
                "checks the sort order. Give it a Sort-bearing tag before [RequiresGPU] (e.g. "
                "[GpuSort]). This is the #622 defect."
            )
        if re.search(assertion_re, body) is None:
            problems.append(
                f"oracle {name!r} no longer contains its discriminating order assertion "
                f"(/{assertion_re}/). Without it a wrong sort would not turn the batch RED "
                "(#690/#692 shape)."
            )
    return problems


def analyze_overflow_drop(harness) -> list[str]:
    """Section 2: the overlap-record drop proof still runs and still discriminates."""
    problems: list[str] = []

    if not PROOF_SOURCE.is_file():
        return [f"missing overflow-drop proof source: {PROOF_SOURCE.relative_to(ROOT)}"]

    # Comments blanked before any parsing: a commented-out call or assertion must not be
    # credited as live code (see _blank_comments).
    text = _blank_comments(PROOF_SOURCE.read_text(encoding="utf-8", errors="replace"))
    cases = _iter_cases(text)

    matches = [(name, body) for (name, body) in cases if name.endswith(CASE_SUFFIX)]
    if len(matches) != 1:
        return problems + [
            f"case suffix {CASE_SUFFIX!r} matched {len(matches)} TEST_CASE(s) in "
            f"{PROOF_SOURCE.name} (expected exactly 1). A renamed, deleted or duplicated "
            "overflow-drop proof must be reconciled, not silently tolerated."
        ]
    case_name, case_body = matches[0]

    if "[RequiresGPU]" not in case_name:
        problems.append(
            f"case {case_name!r} lost its [RequiresGPU] tag; the GPU harness would never run it."
        )

    batch_exists, matched_filters, swallowing_excludes = _selection(harness, DROP_BATCH_NAME, case_name)
    if not batch_exists:
        problems.append(
            f"run_gpu_harness.py has no batch named {DROP_BATCH_NAME!r}. The overflow-drop proof has "
            "no home batch, and an advisory batch that matches nothing is reported as SUCCESS, "
            "so the proof would be gone with the gate still green."
        )
    else:
        if not matched_filters:
            problems.append(
                f"case {case_name!r} is NOT selected by any {DROP_BATCH_NAME} batch filter. It "
                "therefore executes in NO harness batch, and because that batch is advisory the "
                "harness counts `0 tests matched` as success -- the overflow-drop proof would "
                "vanish with nothing going red. Restore a tag the filter matches, or move the "
                "case to a batch and update DROP_BATCH_NAME here."
            )
        if swallowing_excludes:
            problems.append(
                f"case {case_name!r} is subtracted from the {DROP_BATCH_NAME} batch by "
                f"exclude(s) {swallowing_excludes}. An exclude may only carve out a case with a "
                "declared waiver in docs/reference/renderer_release_gate_manifest.json; it must "
                "not be used to drop the module's only on-GPU overlap-record drop proof."
            )

    live_case_body = _blank_strings(case_body)
    if _call_re(PROOF_METHOD).search(live_case_body) is None:
        problems.append(
            f"case {case_name!r} no longer calls {PROOF_METHOD}(). The case would run, pass, and "
            "prove nothing about overlap-record drops."
        )
    else:
        problems.extend(_verdict_problems(case_name, live_case_body))

    method_body = _extract_method_body(text, PROOF_METHOD)
    if method_body is None:
        problems.append(
            f"no definition of TileRendererRegressionTest::{PROOF_METHOD} found in "
            f"{PROOF_SOURCE.name}; the proof the case names does not exist."
        )
    else:
        for label, pattern in REQUIRED_METHOD_CONTENT.items():
            if re.search(pattern, method_body) is None:
                problems.append(
                    f"{PROOF_METHOD} no longer contains its {label} (/{pattern}/). Without it the "
                    "case cannot discriminate a real overlap-record drop from no drop at all, and "
                    "passes vacuously."
                )

        # Each discriminating condition must still guard a FAILURE branch. Keeping the `if` and
        # replacing its body with `r.passed = true;` satisfies the presence checks above while
        # inverting the proof, so require the block to report and not to declare success.
        for condition in REQUIRED_FAILURE_BRANCH_CONDITIONS:
            match = re.search(condition, method_body)
            if match is None:
                continue  # already reported by the presence check above
            block = _braced_block_after(method_body, match.end())
            if block is None:
                problems.append(
                    f"{PROOF_METHOD}: the `{condition}` check is no longer followed by a braced "
                    "block, so what it does on failure cannot be read."
                )
                continue
            if "r.error_message" not in block:
                problems.append(
                    f"{PROOF_METHOD}: the branch taken when `{condition}` holds no longer sets "
                    "`r.error_message`. That branch is the FAILURE path; a branch that reports "
                    "nothing turns the discriminating check into a no-op."
                )
            if _PASSED_ASSIGN_RE.search(block) is not None:
                problems.append(
                    f"{PROOF_METHOD}: the branch taken when `{condition}` holds sets "
                    "`r.passed = true`. That condition is the FAILURE condition; passing there "
                    "inverts the proof while every presence check still matches."
                )
            if _RETURN_R_RE.search(block) is None:
                problems.append(
                    f"{PROOF_METHOD}: the branch taken when `{condition}` holds no longer "
                    "`return r;`. It would record the error and fall through to the final "
                    "`r.passed = true`, so the failure would be reported as a pass."
                )

        problems.extend(_forced_low_problems(method_body))
        problems.extend(_workload_problems(method_body))
        problems.extend(_overflow_count_problems(text, method_body))

        calls = [m.start() for m in _RENDER_CALL_RE.finditer(method_body)]
        control_read = _CONTROL_READ_RE.search(method_body)
        overflow_read = _OVERFLOW_READ_RE.search(method_body)
        ordered = (
            len(calls) == EXPECTED_RENDER_CALLS
            and control_read is not None
            and overflow_read is not None
            and calls[0] < control_read.start() < calls[1] < overflow_read.start()
        )
        if not ordered:
            problems.append(
                f"{PROOF_METHOD} must run exactly {EXPECTED_RENDER_CALLS} workloads, the CONTROL "
                "`render_scene(...)` before `control_after` is read and the OVERFLOW "
                f"`render_scene(...)` before `drop_events` is read; found {len(calls)} call(s) "
                "in a different arrangement. A missing run leaves its phase measuring nothing."
            )

        passed_assignments = len(_PASSED_ASSIGN_RE.findall(method_body))
        if passed_assignments != EXPECTED_PASSED_ASSIGNMENTS:
            problems.append(
                f"{PROOF_METHOD} contains {passed_assignments} `r.passed = true` assignment(s), "
                f"expected exactly {EXPECTED_PASSED_ASSIGNMENTS}. The single one is the final "
                "success, reached only when the control phase did NOT move the counter and the "
                "overflow phase DID. An extra one is an early success that skips a phase."
            )

    return problems


def _self_test_sort_order() -> list[str]:
    """Pin the discrimination section 1 depends on, independent of the real tree."""
    problems: list[str] = []
    order_filter = "*Sort*][RequiresGPU]*"

    # (a) A base-style name (no Sort-bearing tag) must NOT be selected -- this is
    #     exactly the pre-#622 state the guard must fail on.
    base_name = "[GaussianSplatting][RequiresGPU] GPU Bitonic Sorting"
    if doctest_wildcmp(base_name, order_filter):
        problems.append(
            "self-test: base-tagged oracle unexpectedly matched the GpuSorting filter; "
            "the guard could not discriminate the #622 defect."
        )

    # (b) The retagged name MUST be selected.
    fixed_name = "[GaussianSplatting][GpuSort][RequiresGPU] GPU Bitonic Sorting"
    if not doctest_wildcmp(fixed_name, order_filter):
        problems.append(
            "self-test: [GpuSort]-retagged oracle failed to match the GpuSorting filter; "
            "the fix would not actually select it."
        )

    # (c) The pipeline sticky-overflow case must also still match (regression fence).
    sticky = ("[GaussianSplatting][GPUSortPipeline][RequiresGPU] Instance-count "
              "overflow_flag is sticky across a skipped async readback (C4b/G4 miss-fix)")
    if not doctest_wildcmp(sticky, order_filter):
        problems.append("self-test: the #508 sticky-overflow case no longer matches the filter.")

    # (d) The order-assertion detector must REJECT a body missing the assertion and
    #     ACCEPT one containing it, or check (4) would be vacuous.
    have = "for (uint32_t i = 1; i < count; i++) { CHECK(depth_ptr[i] >= depth_ptr[i - 1]); }"
    missing = "for (uint32_t i = 1; i < count; i++) { CHECK(err == OK); }"
    rx = REQUIRED_ORDER_ORACLES["GPU Bitonic Sorting"]
    if re.search(rx, have) is None:
        problems.append("self-test: order-assertion detector rejected a body that DOES assert order.")
    if re.search(rx, missing) is not None:
        problems.append("self-test: order-assertion detector accepted a body with NO order assertion.")

    return problems


def _self_test_overflow_drop() -> list[str]:
    """Pin the discrimination section 2 depends on, independent of the real tree."""
    problems: list[str] = []
    tile_filter = "*TileRenderer*][RequiresGPU]*"
    real_name = (
        "[GaussianSplatting][TileRenderer][RequiresGPU] "
        "Overflow-record drop raises the C4b telemetry counter"
    )

    # (a) The shipped name must be selected by the TileRenderer filter.
    if not doctest_wildcmp(real_name, tile_filter):
        problems.append(
            "self-test: the shipped overflow-drop case name does not match the TileRenderer "
            "filter; the guard's selection model is wrong."
        )

    # (b) A retag away from [TileRenderer] must NOT be selected -- this is the wiring defect the
    #     guard exists to catch, and if the model could not see it the guard is decorative.
    retagged = (
        "[GaussianSplatting][TileRasterizer][RequiresGPU] "
        "Overflow-record drop raises the C4b telemetry counter"
    )
    if doctest_wildcmp(retagged, tile_filter):
        problems.append(
            "self-test: a case retagged away from [TileRenderer] still matched the TileRenderer "
            "filter; the guard could not discriminate a de-selecting retag."
        )

    # (c) Dropping [RequiresGPU] must also de-select it.
    no_gpu = "[GaussianSplatting][TileRenderer] Overflow-record drop raises the C4b telemetry counter"
    if doctest_wildcmp(no_gpu, tile_filter):
        problems.append(
            "self-test: a case without [RequiresGPU] still matched the TileRenderer filter."
        )

    # (d) The #643 exclude must NOT swallow this case (a false positive here would make the
    #     guard red on a clean tree), while an exclude aimed at it MUST be seen.
    waiver = "*Output format coercion keeps deterministic defaults*"
    if doctest_wildcmp(real_name, waiver):
        problems.append("self-test: the #643 waiver exclude wrongly matched the overflow-drop case.")
    if not doctest_wildcmp(real_name, "*Overflow-record drop*"):
        problems.append(
            "self-test: an exclude aimed directly at the overflow-drop case was not detected; "
            "check (4)'s exclude arm is blind."
        )

    # (e) Every discriminating-content detector must REJECT a body missing it and ACCEPT one
    #     containing it, or check (6) is vacuous.
    have = (
        "ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 100000);\n"
        "if (control_after != control_baseline) { return r; }\n"
        "if (drop_events <= baseline_drop_events) { return r; }\n"
    )
    missing = "Error err = tile_renderer->initialize(p_rd, size, tile);\nreturn r;\n"
    for label, pattern in REQUIRED_METHOD_CONTENT.items():
        if re.search(pattern, have) is None:
            problems.append(f"self-test: detector for {label!r} rejected a body that HAS it.")
        if re.search(pattern, missing) is not None:
            problems.append(f"self-test: detector for {label!r} accepted a body that LACKS it.")

    # (f) The brace-matched extractors must isolate bodies so one case's or method's content is
    #     not credited to another. The case BEFORE the call is the one that sees a body running on.
    sample = (
        'TEST_CASE("[X] before") { CHECK(true); }\n'
        'TEST_CASE("[X] call") { regression_test->test_overflow_drop_telemetry(rd); }\n'
        'TEST_CASE("[X] after") { CHECK(true); }\n'
    )
    holders = [name for name, body in _iter_cases(sample) if "test_overflow_drop_telemetry" in body]
    if holders != ["[X] call"]:
        problems.append("self-test: case-body extractor leaked content across TEST_CASE boundaries.")

    method_sample = (
        "TileRendererRegressionTest::TestResult TileRendererRegressionTest::test_overflow_drop_telemetry"
        "(RenderingDevice *p_rd) {\n    if (a) { b(); }\n    MARKER_INSIDE;\n}\n"
        "TileRendererRegressionTest::TestResult TileRendererRegressionTest::other(RenderingDevice *p) {\n"
        "    MARKER_OUTSIDE;\n}\n"
    )
    body = _extract_method_body(method_sample, "test_overflow_drop_telemetry")
    if body is None or "MARKER_INSIDE" not in body or "MARKER_OUTSIDE" in body:
        problems.append(
            "self-test: method-body extractor did not isolate the method (nested braces or the "
            "following definition leaked in)."
        )
    if _extract_method_body("int unrelated() { return 0; }", "test_overflow_drop_telemetry") is not None:
        problems.append("self-test: method-body extractor invented a body for an absent method.")

    # (g) Comment blanking must hide commented-out code from every check, and only that.
    commented = 'CHECK(x);  // regression_test->test_overflow_drop_telemetry(rd);\nCHECK(y);\n'
    blanked = _blank_comments(commented)
    if "test_overflow_drop_telemetry" in blanked:
        problems.append(
            "self-test: comment blanking left a commented-out method call visible; a case could "
            "satisfy the call check while exercising nothing."
        )
    if len(blanked) != len(commented) or blanked.count("\n") != commented.count("\n"):
        problems.append("self-test: comment blanking changed the text length or line count.")
    if "CHECK(x);" not in blanked or "CHECK(y);" not in blanked:
        problems.append("self-test: comment blanking destroyed live code.")
    if "keep" not in _blank_comments("/* drop */ keep"):
        problems.append("self-test: block-comment blanking destroyed live code.")
    if "drop" in _blank_comments("/* drop */ keep"):
        problems.append("self-test: block-comment blanking left the comment visible.")

    # (h) The failure-branch arms must reject an inverted proof and accept the real shape.
    good_branch = (
        "if (control_after != control_baseline) {\n"
        "    r.error_message = vformat(\"control moved\");\n    return r;\n}\n"
        "if (drop_events <= baseline_drop_events) {\n"
        "    r.error_message = vformat(\"no drop\");\n    return r;\n}\n"
        "r.passed = true;\n"
    )
    inverted_branch = (
        "if (control_after != control_baseline) {\n    r.passed = true;\n    return r;\n}\n"
        "if (drop_events <= baseline_drop_events) {\n"
        "    r.error_message = vformat(\"no drop\");\n    return r;\n}\n"
        "r.passed = true;\n"
    )
    silent_branch = (
        "if (control_after != control_baseline) {\n    return r;\n}\n"
        "if (drop_events <= baseline_drop_events) {\n"
        "    r.error_message = vformat(\"no drop\");\n    return r;\n}\n"
        "r.passed = true;\n"
    )
    first = REQUIRED_FAILURE_BRANCH_CONDITIONS[0]
    good_block = _braced_block_after(good_branch, re.search(first, good_branch).end())
    inverted_block = _braced_block_after(inverted_branch, re.search(first, inverted_branch).end())
    silent_block = _braced_block_after(silent_branch, re.search(first, silent_branch).end())
    if good_block is None or "r.error_message" not in good_block or _PASSED_ASSIGN_RE.search(good_block):
        problems.append("self-test: the real failure-branch shape was rejected by the branch arms.")
    if inverted_block is None or _PASSED_ASSIGN_RE.search(inverted_block) is None:
        problems.append(
            "self-test: an inverted failure branch (`r.passed = true` on the failure condition) "
            "was not detected; the branch arm is blind."
        )
    if silent_block is None or "r.error_message" in silent_block:
        problems.append("self-test: a failure branch that reports nothing was not detected.")
    if len(_PASSED_ASSIGN_RE.findall(inverted_branch)) == EXPECTED_PASSED_ASSIGNMENTS:
        problems.append(
            "self-test: the `r.passed = true` counter did not notice an extra early success."
        )
    if len(_PASSED_ASSIGN_RE.findall(good_branch)) != EXPECTED_PASSED_ASSIGNMENTS:
        problems.append(
            "self-test: the `r.passed = true` counter miscounts the real shape, so it would be "
            "red on a clean tree."
        )

    # (i) Review round 2 (#1042): four ways the proof could go vacuous with every earlier
    #     presence check still matching. Each detector must accept the real shape and reject
    #     the mutation.
    guard_only = (
        "ProjectSettingGuard overlap_guard(ps, GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH);\n"
    )
    forced_pattern = REQUIRED_METHOD_CONTENT["forced-low overlap-record budget"]
    if re.search(forced_pattern, guard_only) is not None:
        problems.append(
            "self-test: the forced-low detector accepted a body that only names the setting in "
            "its restoring ProjectSettingGuard (the set_setting call deleted)."
        )
    forced_real = _FORCED_LOW_SET_RE.search(
        "ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 100000);")
    forced_high = _FORCED_LOW_SET_RE.search(
        "ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 100000000);")
    if forced_real is None or int(forced_real.group(1)) > FORCED_LOW_MAX:
        problems.append("self-test: the forced-low value check rejects the real 100000 budget.")
    if forced_high is None or int(forced_high.group(1)) <= FORCED_LOW_MAX:
        problems.append("self-test: the forced-low value check accepts the 100M default.")

    fallthrough_branch = (
        "if (control_after != control_baseline) {\n"
        "    r.error_message = vformat(\"control moved\");\n}\n"
        "r.passed = true;\n"
    )
    ft_block = _braced_block_after(fallthrough_branch, re.search(first, fallthrough_branch).end())
    if good_block is None or _RETURN_R_RE.search(good_block) is None:
        problems.append("self-test: the return check rejects the real failure branch.")
    if ft_block is None or _RETURN_R_RE.search(ft_block) is not None:
        problems.append(
            "self-test: a failure branch that reports but falls through to success was not detected."
        )

    def _ordered(body: str) -> bool:
        calls = [m.start() for m in _RENDER_CALL_RE.finditer(body)]
        c = _CONTROL_READ_RE.search(body)
        o = _OVERFLOW_READ_RE.search(body)
        return (len(calls) == EXPECTED_RENDER_CALLS and c is not None and o is not None
                and calls[0] < c.start() < calls[1] < o.start())

    workloads = (
        "auto render_scene = [&](uint32_t n, int f) { return true; };\n"
        "if (!render_scene(512u, 8)) { return r; }\n"
        "const uint32_t control_after = tile_renderer->get_overflow_drop_events();\n"
        "if (!render_scene(OVERFLOW_TEST_SPLAT_COUNT, 24)) { return r; }\n"
        "const uint32_t baseline_drop_events = 0;\n"
        "const uint32_t drop_events = tile_renderer->get_overflow_drop_events();\n"
    )
    no_control = workloads.replace("if (!render_scene(512u, 8)) { return r; }\n", "")
    no_overflow = workloads.replace("if (!render_scene(OVERFLOW_TEST_SPLAT_COUNT, 24)) { return r; }\n", "")
    if not _ordered(workloads):
        problems.append("self-test: the workload check rejects the real control-then-overflow shape.")
    if _ordered(no_control):
        problems.append("self-test: a deleted CONTROL render_scene() call was not detected.")
    if _ordered(no_overflow):
        problems.append("self-test: a deleted OVERFLOW render_scene() call was not detected.")

    live_call = 'TileRendererRegressionTest::TestResult result = regression_test->test_overflow_drop_telemetry(rd);'
    quoted_only = 'MESSAGE("test_overflow_drop_telemetry(rd) was removed");'
    reference_only = "auto fn = &TileRendererRegressionTest::test_overflow_drop_telemetry;"
    call = _call_re(PROOF_METHOD)
    if call.search(_blank_strings(live_call)) is None:
        problems.append("self-test: the live-call check rejects the real call.")
    if call.search(_blank_strings(quoted_only)) is not None:
        problems.append("self-test: a method name inside a string literal was accepted as a call.")
    if call.search(_blank_strings(reference_only)) is not None:
        problems.append("self-test: a function reference without a call was accepted as a call.")

    # (j) Review round 3 (#1042): the case must assert the verdict, and every budget write must
    #     be a readable low literal.
    case_real = (
        "TileRendererRegressionTest::TestResult result = "
        "regression_test->test_overflow_drop_telemetry(local_device);\n"
        "regression_test.unref();\n"
        "if (!result.passed) {\n    MESSAGE(result.error_message.utf8().get_data());\n}\n"
        "CHECK(result.passed);\n"
    )
    verdict_mutants = {
        "CHECK(result.passed) deleted": case_real.replace("CHECK(result.passed);\n", ""),
        "CHECK(result.passed) -> CHECK(true)": case_real.replace(
            "CHECK(result.passed);", "CHECK(true);"),
        "CHECK(result.passed || true)": case_real.replace(
            "CHECK(result.passed);", "CHECK(result.passed || true);"),
        "result.passed overwritten": case_real.replace(
            "CHECK(result.passed);", "result.passed = true;\nCHECK(result.passed);"),
        "return value discarded": case_real.replace(
            "TileRendererRegressionTest::TestResult result = ",
            "TileRendererRegressionTest::TestResult result;\n"),
        "assertion before the call": (
            "TestResult result;\nCHECK(result.passed);\n"
            "result = regression_test->test_overflow_drop_telemetry(local_device);\n"),
    }
    if _verdict_problems("x", _blank_strings(case_real)):
        problems.append("self-test: the verdict check rejects the real case body.")
    for label, mutant in verdict_mutants.items():
        if not _verdict_problems("x", _blank_strings(mutant)):
            problems.append(f"self-test: the verdict check accepted a case with {label}.")

    budget_real = "ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 100000); // MIN\n"
    budget_mutants = {
        "a non-literal high value": budget_real.replace("100000", "200000000 + 0"),
        "a named high constant": budget_real.replace("100000", "DEFAULT_MAX_OVERLAP_RECORDS"),
        "a second call raising it again": budget_real
            + "ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 200000000);\n",
    }
    if _forced_low_problems(budget_real):
        problems.append("self-test: the forced-low check rejects the real 100000 budget.")
    for label, mutant in budget_mutants.items():
        if not _forced_low_problems(mutant):
            problems.append(f"self-test: the forced-low check accepted {label}.")

    # (k) Review round 4 (#1042): config reload, getter-backed reads, discriminating arguments,
    #     and the overflow splat-count constant.
    method_real = (
        "ps->set_setting(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 100000);\n"
        "g_gpu_sorting_config.load_from_project_settings();\n"
        "auto render_scene = [&](uint32_t p_splat_count, int p_frames, uint32_t &c, String &e) -> bool {\n"
        "    const uint32_t drop_events_before = tile_renderer->get_overflow_drop_events();\n"
        "    return true;\n};\n"
        "const uint32_t control_baseline = tile_renderer->get_overflow_drop_events();\n"
        "if (!render_scene(512u, 8, control_clamped, control_error)) { return r; }\n"
        "const uint32_t control_after = tile_renderer->get_overflow_drop_events();\n"
        "const uint32_t baseline_drop_events = tile_renderer->get_overflow_drop_events();\n"
        "if (!render_scene(OVERFLOW_TEST_SPLAT_COUNT, 24, clamped_seen, overflow_error)) { return r; }\n"
        "const uint32_t drop_events = tile_renderer->get_overflow_drop_events();\n"
    )
    reload_line = "g_gpu_sorting_config.load_from_project_settings();\n"
    workload_mutants = {
        "the config reload deleted": method_real.replace(reload_line, ""),
        "the config reload moved after the first run": method_real.replace(reload_line, "").replace(
            "const uint32_t control_after", reload_line + "const uint32_t control_after"),
        "a fabricated overflow read": method_real.replace(
            "const uint32_t drop_events = tile_renderer->get_overflow_drop_events();",
            "const uint32_t drop_events = baseline_drop_events + 1;"),
        "a fabricated control read": method_real.replace(
            "control_after = tile_renderer->get_overflow_drop_events();",
            "control_after = control_baseline;"),
        "a fabricated overflow baseline": method_real.replace(
            "baseline_drop_events = tile_renderer->get_overflow_drop_events();",
            "baseline_drop_events = 0;"),
        "an overwritten overflow read": method_real + "drop_events = 99;\n",
        "a baseline read after its run": method_real.replace(
            "const uint32_t baseline_drop_events = tile_renderer->get_overflow_drop_events();\n", "").replace(
            "const uint32_t drop_events =",
            "const uint32_t baseline_drop_events = tile_renderer->get_overflow_drop_events();\n"
            "const uint32_t drop_events ="),
        "the control run at the overflow size": method_real.replace(
            "render_scene(512u,", "render_scene(OVERFLOW_TEST_SPLAT_COUNT,"),
        "the overflow run at the control size": method_real.replace(
            "render_scene(OVERFLOW_TEST_SPLAT_COUNT,", "render_scene(512u,"),
        "a zero-frame control run": method_real.replace("render_scene(512u, 8,", "render_scene(512u, 0,"),
        "an unreadable splat-count argument": method_real.replace(
            "render_scene(512u,", "render_scene(pick(512u),"),
    }
    if _workload_problems(method_real):
        problems.append(
            "self-test: the workload check rejects the real method shape: "
            f"{_workload_problems(method_real)}"
        )
    for label, mutant in workload_mutants.items():
        if not _workload_problems(mutant):
            problems.append(f"self-test: the workload check accepted {label}.")

    const_real = "static constexpr uint32_t OVERFLOW_TEST_SPLAT_COUNT = 100000;\n"
    if _overflow_count_problems(const_real, method_real):
        problems.append("self-test: the overflow-count check rejects the real 100000 constant.")
    for label, const_text in {
        "a count below the budget": const_real.replace("100000", "512"),
        "a non-literal count": const_real.replace("100000", "pick_count()"),
        "a missing definition": "",
    }.items():
        if not _overflow_count_problems(const_text, method_real):
            problems.append(f"self-test: the overflow-count check accepted {label}.")

    return problems


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--self-test",
        action="store_true",
        help="Run the guard's own discrimination cases instead of scanning the tree.",
    )
    args = parser.parse_args()

    if args.self_test:
        problems = _self_test_sort_order() + _self_test_overflow_drop()
        label = "self-test"
    else:
        harness = _load_harness()
        problems = analyze_sort_order(harness) + analyze_overflow_drop(harness)
        label = "guard"

    if problems:
        print(f"[gpu-harness-proofs] FAIL ({label}) {len(problems)} problem(s):")
        for problem in problems:
            print(f"  - {problem}")
        return 1

    if args.self_test:
        print("[gpu-harness-proofs] PASSED self-test discrimination cases.")
    else:
        print(
            f"[gpu-harness-proofs] PASSED - the required {SORT_BATCH_NAME} batch selects "
            f"{len(REQUIRED_ORDER_ORACLES)} sort-order oracle(s) with their order assertions; the "
            f"{DROP_BATCH_NAME} batch selects the overflow-drop proof, which still calls "
            f"{PROOF_METHOD}() with all {len(REQUIRED_METHOD_CONTENT)} discriminating elements."
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
