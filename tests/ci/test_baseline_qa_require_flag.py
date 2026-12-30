#!/usr/bin/env python3
"""Regression test for the QA-baseline enforcement switch (#596 follow-up).

BaselineQARunner._record_qa_baseline_skipped() - the path main() takes when
the "QA Scene Suite" test itself was skipped (e.g. no RenderingDevice in a
headless environment) - returned True unconditionally and never even accepted
a require_baseline argument. So --require-qa-baseline /
GS_CI_REQUIRE_QA_BASELINE had zero effect on that path: turning the switch on
could never fail a run, even with the baseline file completely absent.

HISTORY, kept because the corrections are the point. An early revision said
that skip path is "exactly the code path production CI takes"; that was
overstated and was corrected to "the path NO current CI run takes", because
main() only reaches it when the ``qa`` category is selected and, at the time,
no workflow selected ``qa``.

UPDATED BY #522: a workflow selects ``qa`` now. baseline_qa.yml's GPU job runs
``--categories qa --qa-require-capture --require-qa-baseline`` on the
fork-guarded self-hosted runner, so the QA-skip path IS reachable from CI --
and on that lane a skip is a hard failure rather than a legitimate skip,
because the lane promised a GPU. WorkflowCategorySelectionTest below is
inverted accordingly: it used to assert no lane selects ``qa``; it now asserts
exactly one does, so the gate cannot be silently removed again.

The underlying defect was real regardless of which lane hits it: the switch
was inert wherever that path *is* reached (local/manual ``--category qa``
runs, and the command documented in docs/testing/setup-guide.md).

This test locks in the contract:
  - "legitimately not applicable" (no RenderingDevice, capture not required)
    is still allowed to skip - no environment variable makes a GPU appear.
  - "baseline missing" is what --require-qa-baseline polices, and it fails
    closed on this path too, not just inside compare_qa_baseline().
  - "captured nothing on a lane that promised a GPU" is what
    --qa-require-capture polices, and it fails closed even when a baseline
    exists (QaRequireCaptureTest).
  - The switches' pre-existing off-by-default behavior is unchanged.
  - Requesting --require-qa-baseline on an invocation that never runs ``qa``
    is a hard failure, not a silent no-op (RequireBaselineAppliesTest).
  - Nothing that failed to render may become the golden baseline
    (BaselineCandidateValidationTest), and the blocking lane may not compare
    machine-dependent metrics (NonDeterministicMetricStrippingTest).
  - The QA suite loads a corpus no producer choice can change, and each route
    pair's PLY, world bake and committed baseline agree on its size
    (QaCorpusIsPinnedTest).
"""

from __future__ import annotations

import importlib.util
import json
import re
import shutil
import struct
import sys
import tempfile
import unittest
from unittest import mock
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tests" / "ci" / "run_baseline_qa.py"
spec = importlib.util.spec_from_file_location("run_baseline_qa", SCRIPT)
assert spec and spec.loader
run_baseline_qa = importlib.util.module_from_spec(spec)
spec.loader.exec_module(run_baseline_qa)

QA_SCENE_PATH_RE = re.compile(
    r'^[ \t]*"(res://scenes/qa/[^"\n]+\.tscn)"',
    re.MULTILINE,
)


def _qa_inventory_failures(scene_files, runner_text, baseline_payload):
    """Compare disk, runner enrollment, quarantine, and baseline from sources."""
    failures = []
    active_match = re.search(
        r"var test_scenes:.*?=\s*\[(.*?)^\]",
        runner_text,
        re.DOTALL | re.MULTILINE,
    )
    quarantine_match = re.search(
        r"const QUARANTINED_SCENES\s*:=\s*\{(.*?)^\}",
        runner_text,
        re.DOTALL | re.MULTILINE,
    )
    if active_match is None or quarantine_match is None:
        return ["Could not derive active and quarantined QA scene blocks from qa_test_runner.gd."]

    active_list = QA_SCENE_PATH_RE.findall(active_match.group(1))
    quarantine_list = QA_SCENE_PATH_RE.findall(quarantine_match.group(1))
    declarations = Counter(active_list + quarantine_list)
    duplicate_declarations = sorted(path for path, count in declarations.items() if count != 1)
    if duplicate_declarations:
        failures.append(f"QA scenes declared other than exactly once: {duplicate_declarations}")

    active = set(active_list)
    quarantine = set(quarantine_list)
    disk = set(scene_files)
    if active & quarantine:
        failures.append(f"QA scenes both active and quarantined: {sorted(active & quarantine)}")
    if disk - (active | quarantine):
        failures.append(f"QA scene files neither active nor quarantined: {sorted(disk - (active | quarantine))}")
    if (active | quarantine) - disk:
        failures.append(f"Runner declares missing QA scene files: {sorted((active | quarantine) - disk)}")

    baseline_active = {
        entry.get("scene")
        for entry in baseline_payload.get("results", [])
        if isinstance(entry, dict) and entry.get("scene")
    }
    baseline_quarantine = set((baseline_payload.get("quarantined") or {}).keys())
    if baseline_active != active:
        failures.append(
            "Committed baseline active scenes differ from the runner: "
            f"missing={sorted(active - baseline_active)} extra={sorted(baseline_active - active)}"
        )
    if baseline_quarantine != quarantine:
        failures.append(
            "Committed baseline quarantine differs from the runner: "
            f"missing={sorted(quarantine - baseline_quarantine)} "
            f"extra={sorted(baseline_quarantine - quarantine)}"
        )
    return failures


def _production_evidence_streaming_count_failures(script_text):
    """Ensure evidence counts executed results, never path strings in source."""
    match = re.search(
        r"\$qaStreamingSceneCount\s*=\s*0(.*?)\$issue897Ready",
        script_text,
        re.DOTALL,
    )
    if match is None:
        return ["Could not locate the QA streaming-count block."]
    block = match.group(1)
    failures = []
    for required in ("$qaSummary.results", "Where-Object", "$_.scene", "res://scenes/qa/qa_stream*"):
        if required not in block:
            failures.append(f"Streaming-count block does not use executed-result signal {required!r}.")
    for forbidden in ("Select-String", "qa_test_runner.gd"):
        if forbidden in block:
            failures.append(f"Streaming-count block still derives enabled scenes from source text: {forbidden!r}.")
    return failures


class RecordQaBaselineSkippedTest(unittest.TestCase):
    """Exercises the exact call main() makes on the QA-scene-skip branch."""

    def _invoke(self, *, require_baseline: bool, baseline_present: bool):
        with tempfile.TemporaryDirectory() as raw_td:
            td = Path(raw_td)
            qa_results_path = td / "qa_results.json"  # never produced: suite didn't run
            baseline_path = td / "baselines" / "qa_results.json"
            if baseline_present:
                baseline_path.parent.mkdir(parents=True, exist_ok=True)
                baseline_path.write_text(json.dumps({"results": []}), encoding="utf-8")

            runner = run_baseline_qa.BaselineQARunner(godot_binary="unused")
            qa_ok = runner._record_qa_baseline_skipped(
                qa_results_path=qa_results_path,
                baseline_path=baseline_path,
                report_path=None,
                summary_path=None,
                reason="QA Scene Suite requires local RenderingDevice when run with current headless configuration.",
                require_baseline=require_baseline,
            )
            comparison = runner.test_results["summary"]["qa_baseline"]
            return qa_ok, comparison

    def test_switch_on_missing_baseline_fails_closed(self):
        """The defect: switch ON + baseline absent must FAIL, not silently pass."""
        qa_ok, comparison = self._invoke(require_baseline=True, baseline_present=False)
        self.assertFalse(qa_ok, "require_baseline=True with no baseline must fail the run.")
        self.assertEqual(comparison["status"], "failed")
        self.assertTrue(comparison["coverage_gap"])
        self.assertTrue(comparison["require_baseline"])
        self.assertFalse(comparison["baseline_exists"])

    def test_switch_on_present_baseline_still_allows_legitimate_skip(self):
        """A GPU-unavailable skip is orthogonal to baseline enforcement: if a
        baseline is committed, the switch must not punish an environment that
        simply couldn't produce current results to compare."""
        qa_ok, comparison = self._invoke(require_baseline=True, baseline_present=True)
        self.assertTrue(qa_ok, "A present baseline must not be penalized by an unrelated GPU skip.")
        self.assertEqual(comparison["status"], "skipped")
        self.assertTrue(comparison["coverage_gap"])
        self.assertTrue(comparison["require_baseline"])
        self.assertTrue(comparison["baseline_exists"])

    def test_switch_off_missing_baseline_keeps_prior_default_behavior(self):
        """Default (switch untouched) behavior must be unchanged: warn + skip,
        never a hard failure - the whole reason this switch exists opt-in."""
        qa_ok, comparison = self._invoke(require_baseline=False, baseline_present=False)
        self.assertTrue(qa_ok)
        self.assertEqual(comparison["status"], "skipped")
        self.assertTrue(comparison["coverage_gap"])
        self.assertFalse(comparison["require_baseline"])

    def test_failed_status_renders_as_fail_not_coverage_gap_in_markdown(self):
        """A hard failure must show as [FAIL] in the human-readable summary,
        not be swallowed under the softer "[NO BASELINE - COVERAGE GAP]"
        label just because coverage_gap is also true for that comparison.
        (This precedence bug becomes reachable only once _record_qa_baseline_
        skipped can itself set status="failed", which is exactly what this
        fix introduces.)"""
        _qa_ok, comparison = self._invoke(require_baseline=True, baseline_present=False)
        self.assertEqual(comparison["status"], "failed")
        self.assertTrue(comparison["coverage_gap"])

        runner = run_baseline_qa.BaselineQARunner(godot_binary="unused")
        markdown = runner._build_baseline_summary_markdown(comparison)
        self.assertIn("[FAIL]", markdown.splitlines()[2])
        self.assertNotIn("[NO BASELINE - COVERAGE GAP]", markdown)


class RequireBaselineAppliesTest(unittest.TestCase):
    """The second laundering path: enforcement requested where it cannot act.

    Every QA-baseline check in main() is gated on qa_ran. Before this fix,
    setting the switch on a non-``qa`` job meant the request evaporated with
    no warning and the run still exited 0.
    """

    def test_requested_on_non_qa_invocation_is_a_failure(self):
        self.assertFalse(
            run_baseline_qa.require_baseline_applies(True, qa_ran=False),
            "Requesting enforcement where it cannot apply must fail, not no-op.",
        )

    def test_requested_on_qa_invocation_is_fine(self):
        self.assertTrue(run_baseline_qa.require_baseline_applies(True, qa_ran=True))

    def test_not_requested_is_always_fine(self):
        """Off-by-default behavior is untouched on both kinds of invocation."""
        self.assertTrue(run_baseline_qa.require_baseline_applies(False, qa_ran=False))
        self.assertTrue(run_baseline_qa.require_baseline_applies(False, qa_ran=True))

    def test_inert_message_names_the_switch_and_the_remedy(self):
        message = run_baseline_qa.REQUIRE_QA_BASELINE_INERT_MESSAGE
        self.assertIn("--require-qa-baseline", message)
        self.assertIn(run_baseline_qa.REQUIRE_QA_BASELINE_ENV, message)
        self.assertIn("qa", message)


class ResolveQaRanTest(unittest.TestCase):
    """qa_ran is the single fact the whole enforcement surface hangs on."""

    def test_explicit_qa_category_runs_qa(self):
        self.assertTrue(run_baseline_qa.resolve_qa_ran(category="qa", categories=None, quick=False))

    def test_other_single_category_does_not_run_qa(self):
        for category in ("ply", "pipeline", "sorting", "runtime", "module"):
            with self.subTest(category=category):
                self.assertFalse(
                    run_baseline_qa.resolve_qa_ran(category=category, categories=None, quick=False)
                )

    def test_categories_list_runs_qa_only_when_it_contains_qa(self):
        self.assertTrue(run_baseline_qa.resolve_qa_ran(category=None, categories={"qa", "ply"}, quick=False))
        self.assertFalse(
            run_baseline_qa.resolve_qa_ran(
                category=None, categories={"ply", "pipeline", "runtime", "module"}, quick=False
            )
        )

    def test_all_alias_normalizes_to_none_and_runs_qa(self):
        """'all' normalizes to None inside the set, which means every category."""
        self.assertIsNone(run_baseline_qa.normalize_test_category("all"))
        self.assertTrue(run_baseline_qa.resolve_qa_ran(category=None, categories={None}, quick=False))

    def test_quick_skips_qa_but_full_default_run_includes_it(self):
        self.assertFalse(run_baseline_qa.resolve_qa_ran(category=None, categories=None, quick=True))
        self.assertTrue(run_baseline_qa.resolve_qa_ran(category=None, categories=None, quick=False))


def qa_lane_command(text):
    """The full `run_baseline_qa.py --categories qa` command of a bash `run:` block.

    A bash command can continue over lines with a trailing backslash, so the
    command is the logical line: continuation lines are joined BEFORE matching.
    Matching only the physical line that names `qa` let
    `--update-qa-baseline` ride in on the next line unseen.
    """
    joined = re.sub(r"\\[ \t]*\r?\n[ \t]*", " ", text)
    match = re.search(
        r"^[ \t]*python3?[ \t]+tests/ci/run_baseline_qa\.py[ \t]+[^\n]*?--categories[ \t]+qa(?:[ \t][^\n]*)?$",
        joined,
        re.MULTILINE,
    )
    return match.group(0) if match else None


def _extract_baseline_qa_invocations(workflows_dir: Path | None = None):
    """Every run_baseline_qa.py invocation in .github/workflows, with the
    category selector each one passes.

    ``workflows_dir`` defaults to the repo's real workflow directory and is
    overridable so the parser's own behaviour can be tested against fixtures
    instead of only against whatever the repo happens to contain today.

    Fail closed: an invocation whose selector cannot be parsed is reported as
    an unparsed entry rather than being quietly dropped, because a dropped
    invocation is exactly how a claim about which lanes run what would rot
    into a false statement.

    Comment lines are excluded. They are not invocations - nothing a comment
    says is ever executed - and counting them made the guard fail on prose
    that merely NAMES the script, which is the one thing a step explaining
    itself is most likely to do. Excluding them narrows what the guard looks
    at without letting any executable invocation through: a selector hidden
    behind a `#` does not run either.
    """
    workflows_dir = workflows_dir or (ROOT / ".github" / "workflows")
    selector_re = re.compile(r"--categor(?:y|ies)\"?,?\s+\"?([A-Za-z][A-Za-z,]*)")
    invocations = []
    for workflow in sorted(workflows_dir.glob("*.yml")):
        lines = workflow.read_text(encoding="utf-8").splitlines()
        for index, line in enumerate(lines):
            if "run_baseline_qa.py" not in line:
                continue
            if line.lstrip().startswith("#"):
                continue
            location = f"{workflow.name}:{index + 1}"
            match = selector_re.search(line)
            if match:
                invocations.append((location, frozenset(match.group(1).split(","))))
                continue
            if "@args" in line:
                # PowerShell splatting: the selector lives in the preceding
                # `$args = @( ... )` block.
                block = []
                for previous in reversed(lines[:index]):
                    block.append(previous)
                    if "$args" in previous and "@(" in previous:
                        break
                else:
                    invocations.append((location, None))
                    continue
                block_match = selector_re.search("\n".join(reversed(block)))
                invocations.append(
                    (location, frozenset(block_match.group(1).split(",")) if block_match else None)
                )
                continue
            invocations.append((location, None))
    return invocations


class WorkflowCategorySelectionTest(unittest.TestCase):
    """Pins the corrected premise to ground truth.

    The PR body and the docstrings above state that no CI workflow selects
    the ``qa`` category, and therefore that the QA-skip path is taken by no
    CI run today. That is a claim about repository state, so it is checked
    here rather than merely asserted in prose. If someone adds a QA lane,
    this test fails and the prose must be corrected with it.
    """

    # Keyed by workflow file + selector, not by line number: a line-number pin
    # would break on any unrelated edit above the invocation and train people
    # to update it mechanically, which is how a pin stops meaning anything.
    EXPECTED = sorted(
        [
            # #104: the GPU lane gained the render-thread dispatch characterization
            # (category "renderer"), a deliberate lane addition pinned here.
            ("baseline_qa.yml", frozenset({"sorting", "renderer"})),
            # #522: the GPU job also selects `qa`, which is what makes the
            # QA-skip path reachable from CI at all.
            ("baseline_qa.yml", frozenset({"qa"})),
            # CI diet (2026-11-07): the hosted cpu-tests job runs on every PR now.
            # `module` left this selector because the job calls
            # run_module_tests.py directly (with --skip-guards on PRs); the
            # Production Gates `pipeline` invocation moved into this one.
            ("baseline_qa.yml", frozenset({"ply", "pipeline", "runtime"})),
        ],
        key=lambda entry: (entry[0], sorted(entry[1])),
    )

    def test_every_invocation_has_a_parsed_selector(self):
        unparsed = [location for location, selector in _extract_baseline_qa_invocations() if selector is None]
        self.assertEqual(
            unparsed,
            [],
            "A run_baseline_qa.py invocation has no parseable category selector. "
            "With no selector the runner defaults to the full suite, which DOES "
            "include 'qa' - so this must be classified, not ignored.",
        )

    def test_invocation_inventory_is_pinned(self):
        """Count/shape pin: adding or changing a lane must be deliberate."""
        actual = sorted(
            [
                (location.split(":")[0], selector)
                for location, selector in _extract_baseline_qa_invocations()
            ],
            key=lambda entry: (entry[0], sorted(entry[1]) if entry[1] else []),
        )
        self.assertEqual(actual, self.EXPECTED)

    def test_the_qa_category_is_selected_by_exactly_one_lane(self):
        """Inverted by #522. This assertion used to read "no workflow selects
        the qa category" and was TRUE: the SSIM scene suite ran nowhere, so the
        renderer had no rendered-output gate at all. Activating the lane is the
        fix, so the guard now polices the opposite fact - that the lane exists
        and has not silently been dropped again.

        Pinned to exactly one lane on purpose. The suite renders and reads back
        viewports, so it only produces signal on a GPU runner; a second
        invocation would almost certainly be a CPU lane that can only skip.
        """
        selecting = [
            location
            for location, selector in _extract_baseline_qa_invocations()
            if selector is not None and "qa" in selector
        ]
        self.assertEqual(
            len(selecting),
            1,
            "Exactly one lane must select the 'qa' category (found: "
            f"{selecting}). If this dropped to zero the visual gate was removed; "
            "if it grew, a second lane is running the suite - confirm it has a "
            "real display, because --headless cannot capture anything.",
        )
        self.assertTrue(
            selecting[0].startswith("baseline_qa.yml"),
            f"The qa lane moved out of baseline_qa.yml (now {selecting[0]}); "
            "update this pin and confirm the new home is fork-guarded and GPU-backed.",
        )

    def test_comment_lines_are_not_counted_as_invocations(self):
        """Prose that names the script is not a lane.

        The extractor scans every line mentioning run_baseline_qa.py, so a
        step whose comment explains what the script does was reported as an
        unparsed invocation and failed the fail-closed check - punishing the
        documentation this repo asks for. Narrowing to non-comment lines must
        not, however, let a real invocation escape.
        """
        with tempfile.TemporaryDirectory() as raw_td:
            fake = Path(raw_td) / "workflows"
            fake.mkdir(parents=True)
            (fake / "sample.yml").write_text(
                "jobs:\n"
                "  a:\n"
                "    steps:\n"
                "    - name: Explain\n"
                "      # run_baseline_qa.py launders a headless run into a skip\n"
                "      run: |\n"
                "        python tests/ci/run_baseline_qa.py --categories qa\n",
                encoding="utf-8",
            )
            found = _extract_baseline_qa_invocations(fake)
        self.assertEqual(len(found), 1, f"Expected exactly one real invocation, got {found}")
        self.assertEqual(found[0][1], frozenset({"qa"}))

    def test_a_commented_out_selector_does_not_satisfy_the_pin(self):
        """The narrowing must not become a hiding place: a lane that is
        commented out is not a lane, and the guard must report zero, not one."""
        with tempfile.TemporaryDirectory() as raw_td:
            fake = Path(raw_td) / "workflows"
            fake.mkdir(parents=True)
            (fake / "sample.yml").write_text(
                "      run: |\n"
                "        # python tests/ci/run_baseline_qa.py --categories qa\n",
                encoding="utf-8",
            )
            self.assertEqual(_extract_baseline_qa_invocations(fake), [])

    def test_the_qa_lane_demands_capture_and_a_baseline(self):
        """The lane selecting 'qa' is worthless without both switches.

        Without --qa-require-capture the suite runs --headless, captures
        nothing, and is laundered into a skip. Without --require-qa-baseline a
        missing baseline downgrades to a warning. Either omission turns a
        blocking gate back into theatre, and neither is visible in the category
        selector this class otherwise pins.
        """
        workflow = ROOT / ".github" / "workflows" / "baseline_qa.yml"
        text = workflow.read_text(encoding="utf-8")
        # The Linux GPU runner invokes the script as one bash command line
        # (`python tests/ci/run_baseline_qa.py --categories qa ... --godot "$GODOT_BINARY"`),
        # so the argv block is that line. The flags must be on the line that
        # selects `qa`, or they are not part of the invocation.
        block = qa_lane_command(text)
        self.assertIsNotNone(block, "Could not locate the qa lane's argv block in baseline_qa.yml.")
        self.assertIn("--qa-require-capture", block, "The qa lane must require real capture.")
        self.assertIn("--require-qa-baseline", block, "The qa lane must require a committed baseline.")
        self.assertNotIn(
            "--update-qa-baseline",
            block,
            "The qa lane must never rewrite its own baseline: a job that updates "
            "its expectations absorbs regressions instead of detecting them.",
        )

    def test_documented_strict_qa_commands_require_real_capture(self):
        """Every advertised QA compare/update command must request capture.

        Derive the command set from the documentation instead of pinning row
        names: any current or future run_baseline_qa.py command that selects QA
        and either enforces or updates the baseline promises real measurements.
        Without --qa-require-capture it launches headless and can compare none.
        """
        guide = ROOT / "docs" / "testing" / "setup-guide.md"
        rows = [
            line
            for line in guide.read_text(encoding="utf-8").splitlines()
            if "run_baseline_qa.py" in line
            and re.search(r"--categor(?:y|ies)\s+qa(?:\b|,)", line)
            and ("--require-qa-baseline" in line or "--update-qa-baseline" in line)
        ]
        self.assertGreater(
            len(rows), 0,
            "No documented strict/update QA command was found; this guard asserted nothing.",
        )
        missing = [line for line in rows if "--qa-require-capture" not in line]
        self.assertEqual(
            missing, [],
            "Documented QA commands that can certify or rewrite the baseline "
            "must require real capture:\n  " + "\n  ".join(missing),
        )


class QaLaneContinuationBypassTest(unittest.TestCase):
    """`--update-qa-baseline` on a backslash-continued line must be seen (review P2-1)."""

    BYPASS = (
        "      run: |\n"
        "        python tests/ci/run_baseline_qa.py --categories qa --qa-require-capture \\\n"
        "          --require-qa-baseline \\\n"
        "          --update-qa-baseline --godot \"$GODOT_BINARY\"\n"
    )
    CLEAN = (
        "      run: |\n"
        "        python tests/ci/run_baseline_qa.py --categories qa --qa-require-capture \\\n"
        "          --require-qa-baseline --godot \"$GODOT_BINARY\"\n"
    )

    def test_a_flag_on_a_continuation_line_is_part_of_the_command(self):
        block = qa_lane_command(self.BYPASS)
        self.assertIsNotNone(block)
        self.assertIn("--update-qa-baseline", block)

    def test_flags_split_over_continuation_lines_are_still_found(self):
        block = qa_lane_command(self.CLEAN)
        self.assertIn("--qa-require-capture", block)
        self.assertIn("--require-qa-baseline", block)
        self.assertNotIn("--update-qa-baseline", block)

    def test_the_old_first_line_only_match_would_have_missed_the_bypass(self):
        # Mutant: the physical-line regex this guard used before the fix.
        old = re.search(
            r"^[ \t]*python3?[ \t]+tests/ci/run_baseline_qa\.py[ \t]+[^\n]*?--categories[ \t]+qa(?:[ \t][^\n]*)?$",
            self.BYPASS,
            re.MULTILINE,
        )
        self.assertNotIn("--update-qa-baseline", old.group(0))
        self.assertNotIn("--require-qa-baseline", old.group(0))
        # ...and the fixed helper does not.
        self.assertIn("--update-qa-baseline", qa_lane_command(self.BYPASS))

    def test_the_shipped_workflow_still_passes_the_fixed_helper(self):
        text = (ROOT / ".github" / "workflows" / "baseline_qa.yml").read_text(encoding="utf-8")
        block = qa_lane_command(text)
        self.assertIsNotNone(block)
        self.assertNotIn("--update-qa-baseline", block)



class QaInventoryAndEvidenceContractTest(unittest.TestCase):
    """QA enrollment and evidence must be derived from executed ground truth."""

    def test_every_committed_qa_scene_is_enrolled_exactly_once_and_baselined(self):
        scene_dir = ROOT / "tests" / "examples" / "godot" / "test_project" / "scenes" / "qa"
        scene_files = {f"res://scenes/qa/{path.name}" for path in scene_dir.glob("*.tscn")}
        self.assertTrue(scene_files, "No QA scene files were discovered; this guard asserted nothing.")

        runner = (
            ROOT / "tests" / "examples" / "godot" / "test_project" / "scripts" / "qa_test_runner.gd"
        ).read_text(encoding="utf-8")
        baseline = json.loads(
            (ROOT / "tests" / "ci" / "baselines" / "qa_results.json").read_text(encoding="utf-8")
        )
        self.assertEqual(
            _qa_inventory_failures(scene_files, runner, baseline),
            [],
            "QA scene enrollment drifted across disk, runner, quarantine, or baseline.",
        )

    def test_inventory_guard_discriminates_on_an_unenrolled_scene(self):
        runner = (
            'var test_scenes: Array[String] = [\n'
            '\t"res://scenes/qa/active.tscn",\n'
            ']\n'
            'const QUARANTINED_SCENES := {\n'
            '}\n'
        )
        baseline = {
            "results": [{"scene": "res://scenes/qa/active.tscn"}],
            "quarantined": {},
        }
        failures = _qa_inventory_failures(
            {"res://scenes/qa/active.tscn", "res://scenes/qa/forgotten.tscn"},
            runner,
            baseline,
        )
        self.assertEqual(
            failures,
            ["QA scene files neither active nor quarantined: ['res://scenes/qa/forgotten.tscn']"],
        )

    def test_inventory_guard_does_not_enroll_a_commented_out_scene(self):
        runner = (
            'var test_scenes: Array[String] = [\n'
            '\t"res://scenes/qa/active.tscn",\n'
            '\t# "res://scenes/qa/commented.tscn",\n'
            ']\n'
            'const QUARANTINED_SCENES := {\n'
            '}\n'
        )
        baseline = {
            "results": [
                {"scene": "res://scenes/qa/active.tscn"},
                {"scene": "res://scenes/qa/commented.tscn"},
            ],
            "quarantined": {},
        }
        failures = _qa_inventory_failures(
            {
                "res://scenes/qa/active.tscn",
                "res://scenes/qa/commented.tscn",
            },
            runner,
            baseline,
        )
        self.assertEqual(
            failures,
            [
                "QA scene files neither active nor quarantined: "
                "['res://scenes/qa/commented.tscn']",
                "Committed baseline active scenes differ from the runner: "
                "missing=[] extra=['res://scenes/qa/commented.tscn']",
            ],
        )

    def test_production_evidence_counts_executed_streaming_results(self):
        script = (ROOT / "tests" / "ci" / "collect_production_evidence.ps1").read_text(encoding="utf-8")
        self.assertEqual(
            _production_evidence_streaming_count_failures(script),
            [],
            "Production evidence must not count quarantined source strings as enabled scenes.",
        )

    def test_tie_break_classifier_does_not_call_exact_equality_red(self):
        scene = (
            ROOT
            / "tests"
            / "examples"
            / "godot"
            / "test_project"
            / "scenes"
            / "qa"
            / "qa_sort_tie_breaker.gd"
        ).read_text(encoding="utf-8")
        classifier = re.search(
            r"var channel_delta :=.*?result_metrics\[\"tie_break_margin\"\] = tie_break_margin",
            scene,
            re.DOTALL,
        )
        self.assertIsNotNone(classifier, "Could not locate the tie-break winner classifier.")
        block = classifier.group(0)
        self.assertIn('var winner := "tie"', block)
        self.assertIn('winner = "green"', block)
        self.assertIn('winner = "red"', block)
        self.assertIn("elif channel_delta < 0.0", block)

    def test_tie_break_fixture_asserts_approved_order_with_explicit_opacity(self):
        scene = (
            ROOT
            / "tests"
            / "examples"
            / "godot"
            / "test_project"
            / "scenes"
            / "qa"
            / "qa_sort_tie_breaker.gd"
        ).read_text(encoding="utf-8")
        setup = re.search(r"func _on_test_start\(\):(?P<body>.*?)(?=\nfunc )", scene, re.DOTALL)
        completion = re.search(r"func _on_test_complete\(\):(?P<body>.*)\Z", scene, re.DOTALL)
        self.assertIsNotNone(setup, "Could not locate the effective tie-break fixture setup.")
        self.assertIsNotNone(completion, "Could not locate the effective tie-break verdict.")
        setup_body = setup.group("body")
        completion_body = completion.group("body")

        self.assertIn('const EXPECTED_TIE_BREAK_WINNER := "red"', scene)
        self.assertIn("const OPAQUE_LOGIT := 8.0", scene)
        self.assertIn("const MINIMUM_TIE_BREAK_MARGIN := 5.0 / 255.0", scene)
        self.assertIn(
            "asset.set_opacity_logits(opacity_logits)",
            setup_body,
            "Color.a is shadowed by the allocated opacity-logit lane; the fixture must set that lane explicitly.",
        )
        self.assertLess(
            setup_body.index("asset.set_opacity_logits(opacity_logits)"),
            setup_body.index("splat_node.splat_asset = asset"),
            "The explicit opacity lane must be populated before the asset is attached to the live scene.",
        )
        self.assertIn("var ordering_matches := winner == EXPECTED_TIE_BREAK_WINNER", completion_body)
        self.assertIn(
            "var margin_sufficient := tie_break_margin >= MINIMUM_TIE_BREAK_MARGIN",
            completion_body,
        )
        self.assertIn(
            "_test_result = min_ssim >= ssim_stability_threshold and ordering_matches and margin_sufficient",
            completion_body,
            "A stable but reversed or weak tie-break must fail inside the scene, before baseline comparison.",
        )

    def test_evidence_source_guard_rejects_the_legacy_regex(self):
        legacy = (
            '$qaStreamingSceneCount = 0\n'
            '$qaRunnerScript = "qa_test_runner.gd"\n'
            '$qaStreamingSceneMatches = @(Select-String -Path $qaRunnerScript)\n'
            '$qaStreamingSceneCount = $qaStreamingSceneMatches.Count\n'
            '$issue897Ready = $false\n'
        )
        failures = _production_evidence_streaming_count_failures(legacy)
        self.assertIn(
            "Streaming-count block still derives enabled scenes from source text: 'Select-String'.",
            failures,
        )
        self.assertTrue(any("$qaSummary.results" in failure for failure in failures), failures)


DEPTH_OCCLUSION_SCENE = "res://scenes/qa/qa_composite_depth_occlusion.tscn"

#: JSON keeps 15 significant digits, so a value that round-tripped through the
#: baseline file can differ from the recomputed one by an ULP. This is a
#: serialization allowance, NOT a drift tolerance: the identities below are exact
#: in the producer, and anything looser would start hiding real staleness.
_ROUND_TRIP_EPSILON = 1e-12


def _depth_occlusion_identity_failures(metrics: dict) -> list:
    """Ways the depth-occlusion entry contradicts its own recorded inputs.

    `mesh_contrast` is a DERIVED value: the scene computes each configuration's
    contrast as background_warmth - mesh_only_warmth and reports the weaker of
    the two. Those are arithmetic identities over numbers the same entry already
    records, so a violation needs no tolerance judgement to detect -- the entry
    is simply inconsistent with itself.

    That is what makes this checkable at all. `mesh_contrast` carries no
    comparison rule in `_metric_rule()`, so the comparator can never fail on its
    value; the committed entry was 0.9456 (the depth_true contrast alone) for a
    scene that had reported min() since 46cf0209cf2, and nothing noticed. An
    identity is falsifiable without anyone having to decide what drift counts as
    a regression.
    """
    failures = []
    required = (
        "mesh_contrast",
        "mesh_contrast_depth_true",
        "mesh_contrast_depth_false",
        "depth_true_background_warmth",
        "depth_true_mesh_only_warmth",
        "depth_false_background_warmth",
        "depth_false_mesh_only_warmth",
    )
    missing = [name for name in required if name not in metrics]
    if missing:
        # The two per-configuration metrics were absent from the committed entry,
        # which is precisely why the stale aggregate had nothing to contradict.
        return [f"metrics absent from the entry: {', '.join(missing)}"]

    for config in ("true", "false"):
        recomputed = (
            metrics[f"depth_{config}_background_warmth"]
            - metrics[f"depth_{config}_mesh_only_warmth"]
        )
        recorded = metrics[f"mesh_contrast_depth_{config}"]
        if abs(recorded - recomputed) > _ROUND_TRIP_EPSILON:
            failures.append(
                f"mesh_contrast_depth_{config}={recorded!r} but "
                f"background - mesh_only = {recomputed!r}"
            )

    weaker = min(metrics["mesh_contrast_depth_true"], metrics["mesh_contrast_depth_false"])
    if abs(metrics["mesh_contrast"] - weaker) > _ROUND_TRIP_EPSILON:
        failures.append(
            f"mesh_contrast={metrics['mesh_contrast']!r} but the weaker configuration "
            f"is {weaker!r}"
        )
    return failures


class DepthOcclusionBaselineIsSelfConsistentTest(unittest.TestCase):
    """A derived baseline value must agree with the inputs recorded beside it."""

    def _entry(self) -> dict:
        baseline = json.loads(
            (ROOT / "tests" / "ci" / "baselines" / "qa_results.json").read_text(encoding="utf-8")
        )
        entries = [r for r in baseline["results"] if r["scene"] == DEPTH_OCCLUSION_SCENE]
        self.assertEqual(len(entries), 1, "the depth-occlusion entry is not in the baseline once")
        return entries[0]["metrics"]

    def test_the_committed_entry_agrees_with_its_own_recorded_warmths(self):
        self.assertEqual(_depth_occlusion_identity_failures(self._entry()), [])

    DEPTH_OCCLUSION_SCENE = (
        ROOT / "tests" / "examples" / "godot" / "test_project" / "scenes" / "qa"
        / "qa_composite_depth_occlusion.gd"
    )

    @staticmethod
    def _code_lines(source: str) -> list:
        """Source lines with GDScript comments removed, so a comment cannot satisfy a check."""
        return [line.split("#", 1)[0].rstrip() for line in source.splitlines()]

    @classmethod
    def _assignments(cls, source: str) -> dict:
        """metric name -> every right-hand side assigned to result_metrics[name]."""
        found: dict = {}
        for line in cls._code_lines(source):
            match = re.fullmatch(r'\s*result_metrics\["([A-Za-z0-9_]+)"\]\s*=\s*(.+?)\s*', line)
            if match:
                found.setdefault(match.group(1), []).append(match.group(2))
        return found

    @classmethod
    def _definition(cls, source: str, name: str) -> list:
        """Every `var <name>` definition's right-hand side, parentheses followed across lines."""
        lines = cls._code_lines(source)
        definitions = []
        for index, line in enumerate(lines):
            match = re.fullmatch(rf"\s*var {re.escape(name)}(?:\s*:\s*\w+)?\s*=\s*(.+)", line)
            if not match:
                continue
            text = match.group(1)
            depth = text.count("(") - text.count(")")
            cursor = index
            while depth > 0 and cursor + 1 < len(lines):
                cursor += 1
                text += " " + lines[cursor].strip()
                depth += lines[cursor].count("(") - lines[cursor].count(")")
            definitions.append(" ".join(text.split()))
        return definitions

    @classmethod
    def _reassignments(cls, source: str, name: str) -> list:
        """Plain `name = ...` statements after the definition -- each one can undo it."""
        return [
            line.strip()
            for line in cls._code_lines(source)
            if re.fullmatch(rf"\s*{re.escape(name)}\s*[-+*/]?=\s*.+", line)
        ]

    def test_the_producer_still_defines_the_metric_this_way(self):
        """The identity is only the right one while the scene computes it this way.

        Bound to the statements, not to tokens (#968 review). The first version
        asserted that `min(mesh_contrast_true, mesh_contrast_false)` and the metric
        name literals appeared SOMEWHERE in the scene, so emitting
        `result_metrics["mesh_contrast"] = mesh_contrast_true`, or swapping the two
        per-configuration right-hand sides, kept every token present and passed --
        while the committed-JSON check above cannot see the producer at all and
        the comparator leaves these metrics unruled. Every guard would have stayed
        green over a producer that no longer honours the identity.

        So each metric must be assigned exactly once from exactly the right local,
        each local must be defined exactly once with exactly the right expression,
        and none may be reassigned afterwards.
        """
        source = self.DEPTH_OCCLUSION_SCENE.read_text(encoding="utf-8")

        expected_assignments = {
            "mesh_contrast": "mesh_contrast",
            "mesh_contrast_depth_true": "mesh_contrast_true",
            "mesh_contrast_depth_false": "mesh_contrast_false",
        }
        assignments = self._assignments(source)
        for metric, local in expected_assignments.items():
            with self.subTest(metric=metric):
                self.assertEqual(
                    assignments.get(metric),
                    [local],
                    f"result_metrics[{metric!r}] must be assigned exactly once, from {local}",
                )

        expected_definitions = {
            "mesh_contrast_true": (
                '( float(depth_true["background"]["warmth"]) - '
                'float(depth_true["mesh_only"]["warmth"]) )'
            ),
            "mesh_contrast_false": (
                '( float(depth_false["background"]["warmth"]) - '
                'float(depth_false["mesh_only"]["warmth"]) )'
            ),
        }
        for local, expression in expected_definitions.items():
            with self.subTest(local=local):
                self.assertEqual(
                    self._definition(source, local),
                    [expression],
                    f"{local} must be defined exactly once as background - mesh_only "
                    "for its own configuration",
                )
                self.assertEqual(self._reassignments(source, local), [])

        aggregate = self._definition(source, "mesh_contrast")
        self.assertIn(
            aggregate,
            (
                ["min(mesh_contrast_true, mesh_contrast_false)"],
                ["min(mesh_contrast_false, mesh_contrast_true)"],
            ),
            "mesh_contrast must be defined exactly once as the min() of the two configurations",
        )
        self.assertEqual(self._reassignments(source, "mesh_contrast"), [])

    def test_the_stale_entry_this_replaced_is_rejected(self):
        """Mutation: the exact metrics committed before ee1e09b3606 must fail.

        Without this the guard could be vacuously true -- and this is the shape it
        has to catch, because the comparator passed that entry every time.
        """
        stale = {
            "depth_false_background_warmth": 0.0475291196320556,
            "depth_false_mesh_only_warmth": -0.755912930350325,
            "depth_true_background_warmth": 0.0475291196320556,
            "depth_true_mesh_only_warmth": -0.898039221763611,
            "mesh_contrast": 0.945568341395666,
        }
        failures = _depth_occlusion_identity_failures(stale)
        self.assertTrue(failures, "the stale entry was accepted as self-consistent")
        self.assertIn("mesh_contrast_depth_true", failures[0])

        # And with the per-configuration metrics present but the aggregate stale,
        # the arithmetic itself is what rejects it.
        stale_with_configs = dict(stale)
        stale_with_configs["mesh_contrast_depth_true"] = 0.9455683413956666
        stale_with_configs["mesh_contrast_depth_false"] = 0.8034420499823807
        failures = _depth_occlusion_identity_failures(stale_with_configs)
        self.assertEqual(len(failures), 1, failures)
        self.assertIn("the weaker configuration", failures[0])


class RenderThreadSeparateNeedsAProjectTest(unittest.TestCase):
    """`--render-thread separate` is silently downgraded without a project (#104).

    An editor build that finds no project falls back to the project manager
    (main/main.cpp:2031-2034), and `if (editor || project_manager)
    separate_thread_render = 0` (main/main.cpp:2760-2763) then drops the mode
    the flag asked for -- with no warning and no non-zero exit. The
    characterization runs OFF the render thread by definition, so it asserted
    `not RenderingServer.is_on_render_thread()` and failed on every run: the
    CI red on this PR was the harness correctly reporting an impossible
    precondition, not flake.

    Measured on this machine with the same binary and flags, differing only in
    whether a project was loaded:
        no --path : on_render_thread=true   <- what CI ran
        --path <test project> : on_render_thread=false
    """

    def _runner(self):
        return run_baseline_qa.BaselineQARunner(godot_binary="godot")

    def test_every_separate_render_thread_test_declares_a_project(self):
        table = self._runner()._build_test_table()
        separate = [t for t in table if t.get("render_thread") == "separate"]
        self.assertTrue(
            separate,
            "no test requests render_thread='separate'; this guard would be vacuous",
        )
        for test in separate:
            with self.subTest(test=test["name"]):
                project_path = test.get("project_path")
                self.assertTrue(
                    project_path,
                    f"{test['name']} requests --render-thread separate without a "
                    "project_path; Godot downgrades the mode when no project is found",
                )
                self.assertTrue(
                    (ROOT / project_path / "project.godot").is_file(),
                    f"{test['name']}: project_path {project_path!r} is not a Godot "
                    "project (no project.godot), so the downgrade would still apply",
                )
                script = test["script"]
                self.assertTrue(
                    script.startswith("res://"),
                    f"{test['name']}: with --path the script must be a res:// path "
                    f"inside the project, got {script!r}",
                )
                self.assertTrue(
                    (ROOT / project_path / script[len("res://"):]).is_file(),
                    f"{test['name']}: {script} does not exist inside {project_path}",
                )

    def test_the_project_path_reaches_argv(self):
        """A declaration that never reaches the command line changes nothing.

        Asserted at the real construction site (subprocess.run), because
        `_build_test_table()` entries do not carry the launch flags.
        """
        runner = self._runner()
        table = runner._build_test_table()
        separate = [t for t in table if t.get("render_thread") == "separate"]
        self.assertTrue(separate, "no separate-render-thread test; guard would be vacuous")

        captured = []

        class _Completed:
            returncode = 0
            stdout = "[GS-RTD] RESULT: PASS"
            stderr = ""

        def fake_run(command, *args, **kwargs):
            captured.append(list(command))
            return _Completed()

        for test in separate:
            captured.clear()
            with mock.patch.object(run_baseline_qa.subprocess, "run", side_effect=fake_run):
                runner.run_test(test)
            command = captured[0]
            self.assertIn("--path", command, f"{test['name']}: no --path in argv")
            self.assertEqual(
                command[command.index("--path") + 1],
                test["project_path"],
                f"{test['name']}: --path does not carry the declared project",
            )
            self.assertLess(
                command.index("--path"),
                command.index("--script"),
                f"{test['name']}: --path must precede --script",
            )

    def test_a_script_error_fails_a_marker_classified_test(self):
        """The script's own verdict is not the only way it can be wrong.

        A GDScript runtime error aborts the FUNCTION it occurs in, not the
        script. Run against a binary whose test hooks are absent, every case of
        this harness died on its first call, `_failures` stayed empty, and it
        printed `RESULT: PASS - 5 characterizations executed` with exit 0 --
        observed on this machine before the fix. Marker classification has to
        reject that output even though the pass marker is present.
        """
        runner = self._runner()
        table = runner._build_test_table()
        marker_tests = [t for t in table if t.get("classify_by_marker")]
        self.assertTrue(marker_tests, "no marker-classified test; guard would be vacuous")
        test = marker_tests[0]
        self.assertIn(
            "SCRIPT ERROR",
            test.get("fail_markers") or [],
            f"{test['name']}: SCRIPT ERROR is not a failure marker",
        )

        pass_marker = test["pass_marker"]

        class _Clean:
            returncode = 0
            stdout = pass_marker + "\n"
            stderr = ""

        class _Errored:
            returncode = 0
            stdout = pass_marker + "\n"
            stderr = "SCRIPT ERROR: Invalid call. Nonexistent function 'test_x'.\n"

        with mock.patch.object(run_baseline_qa.subprocess, "run", return_value=_Clean()):
            clean_success, _out, _details = runner.run_test(test)
        with mock.patch.object(run_baseline_qa.subprocess, "run", return_value=_Errored()):
            errored_success, _out, _details = runner.run_test(test)

        self.assertTrue(
            clean_success,
            "a run with the pass marker and no script error was not classified as a pass; "
            "this half must hold or the marker rule rejects everything",
        )
        self.assertFalse(
            errored_success,
            "a run whose every hook call raised a GDScript error was classified as a "
            "pass because it printed its own success marker",
        )


class EmptyCategorySelectionIsNotAPassTest(unittest.TestCase):
    """A requested category that selects nothing must fail (#104 lane).

    `--categories sorting,renderer` keeps reporting success if the renderer
    entry is renamed or dropped: the overall selection is still non-empty, so
    nothing notices that one of the two requested lanes contributed no tests.
    That is the catalogued-but-empty shape `REQUIRED_BATCHES` exists to stop in
    the GPU harness, and this lane exists precisely because the C++ cases it
    replaces could only ever skip.
    """

    def _runner(self):
        runner = run_baseline_qa.BaselineQARunner(godot_binary="godot")
        return runner

    def test_a_requested_category_that_matches_nothing_fails(self):
        runner = self._runner()
        table = [t for t in runner._build_test_table() if t.get("category") != "renderer"]
        with mock.patch.object(run_baseline_qa, "prepare_synthetic_assets", lambda: None), \
                mock.patch.object(runner, "_build_test_table", return_value=table), \
                mock.patch.object(run_baseline_qa.subprocess, "run") as run_mock:
            ok = runner.run_all_tests(categories={"renderer"})
        self.assertFalse(
            ok, "a lane whose category selected no tests reported success"
        )
        run_mock.assert_not_called()

    def test_a_populated_category_still_runs(self):
        """Discrimination: the guard must not reject a category that has tests."""
        runner = self._runner()
        table = runner._build_test_table()
        self.assertTrue(
            any(t.get("category") == "renderer" for t in table),
            "the renderer category has no entry at all; the lane is empty",
        )

        class _Completed:
            returncode = 0
            stdout = "[GS-RTD] RESULT: PASS"
            stderr = ""

        with mock.patch.object(run_baseline_qa, "prepare_synthetic_assets", lambda: None), \
                mock.patch.object(run_baseline_qa.subprocess, "run", return_value=_Completed()) as run_mock:
            ok = runner.run_all_tests(categories={"renderer"})
        self.assertTrue(ok, "the populated renderer category did not run/pass")
        self.assertEqual(run_mock.call_count, 1, "expected exactly one launch")


class QaImportPreparationTest(unittest.TestCase):
    def _run(self, result=None, category="qa", verification_result=0, marker=True):
        runner = run_baseline_qa.BaselineQARunner(godot_binary="tested-godot.exe")
        events = []

        def import_project(command, **kwargs):
            verifying = "--script" in command
            events.append("verify" if verifying else "import")
            self.assertEqual(command[0], runner.godot_binary)
            self.assertIn("--headless", command)
            if verifying:
                self.assertEqual(command[command.index("--script") + 1],
                                 str(ROOT / "tests/ci/verify_qa_imports.gd"))
            else:
                self.assertIn("--import", command)
            self.assertEqual(command[command.index("--path") + 1],
                             str(ROOT / "tests/examples/godot/test_project"))
            self.assertGreater(kwargs["timeout"], 0)
            self.assertEqual(kwargs["encoding"], "utf-8")
            self.assertEqual(kwargs["errors"], "replace")
            outcome = verification_result if verifying else result
            if isinstance(outcome, Exception):
                raise outcome
            stdout = "QA_IMPORTS_VERIFIED count=1 skipped=0" if verifying and marker else ""
            return run_baseline_qa.subprocess.CompletedProcess(command, outcome or 0, stdout, "")

        def execute(tests):
            events.append("scenes")
            return True

        with mock.patch.object(run_baseline_qa, "prepare_synthetic_assets",
                               side_effect=lambda: events.append("fixtures")), \
                mock.patch.object(run_baseline_qa.subprocess, "run", side_effect=import_project), \
                mock.patch.object(runner, "_execute_selected_tests", side_effect=execute):
            ok = runner.run_all_tests(categories={category})
        return ok, events

    def test_editor_import_runs_after_fixtures_before_qa(self):
        ok, events = self._run()
        self.assertTrue(ok)
        self.assertEqual(events, ["fixtures", "import", "verify", "scenes"])

    def test_invalid_import_artifacts_prevent_qa_even_after_import_exit_zero(self):
        ok, events = self._run(verification_result=1)
        self.assertFalse(ok)
        self.assertEqual(events, ["fixtures", "import", "verify"])

    def test_zero_exit_without_verification_marker_prevents_qa(self):
        ok, events = self._run(marker=False)
        self.assertFalse(ok)
        self.assertEqual(events, ["fixtures", "import", "verify"])

    def test_verification_timeout_prevents_qa(self):
        ok, events = self._run(verification_result=run_baseline_qa.subprocess.TimeoutExpired("verify", 120))
        self.assertFalse(ok)
        self.assertEqual(events, ["fixtures", "import", "verify"])

    def test_failed_import_prevents_qa_execution(self):
        ok, events = self._run(result=1)
        self.assertFalse(ok)
        self.assertEqual(events, ["fixtures", "import"])

    def test_import_timeout_prevents_qa_execution(self):
        ok, events = self._run(result=run_baseline_qa.subprocess.TimeoutExpired("godot", 120))
        self.assertFalse(ok)
        self.assertEqual(events, ["fixtures", "import"])

    def test_unlaunchable_import_prevents_qa_execution(self):
        ok, events = self._run(result=OSError("cannot launch tested binary"))
        self.assertFalse(ok)
        self.assertEqual(events, ["fixtures", "import"])

    def test_unselected_qa_does_not_import(self):
        ok, events = self._run(category="renderer")
        self.assertTrue(ok)
        self.assertEqual(events, ["fixtures", "scenes"])


class QaRequireCaptureTest(unittest.TestCase):
    """The third laundering path (#522): a lane that promised a GPU, skipped.

    --require-qa-baseline polices whether a baseline FILE exists.
    --qa-require-capture polices whether the suite actually RENDERED. Before
    #522 only the first existed, and the skip path's own docstring argued a
    skip was always "legitimately not applicable" because no switch can make
    a RenderingDevice appear. That reasoning held only while no lane promised
    one. baseline_qa.yml's qa-visual lane now runs on the self-hosted GPU
    runner, so a skip there means the GPU lane failed to render - and with a
    baseline committed, the old code would have returned True and reported a
    blocking lane green having compared nothing.
    """

    def _invoke(self, *, require_capture: bool, require_baseline: bool, baseline_present: bool):
        with tempfile.TemporaryDirectory() as raw_td:
            td = Path(raw_td)
            baseline_path = td / "baselines" / "qa_results.json"
            if baseline_present:
                baseline_path.parent.mkdir(parents=True, exist_ok=True)
                baseline_path.write_text(json.dumps({"results": []}), encoding="utf-8")

            runner = run_baseline_qa.BaselineQARunner(godot_binary="unused")
            qa_ok = runner._record_qa_baseline_skipped(
                qa_results_path=td / "qa_results.json",
                baseline_path=baseline_path,
                report_path=None,
                summary_path=None,
                reason="QA Scene Suite requires local RenderingDevice when run with current headless configuration.",
                require_baseline=require_baseline,
                require_capture=require_capture,
            )
            return qa_ok, runner.test_results["summary"]["qa_baseline"]

    def test_capture_required_skip_fails_even_with_a_baseline_present(self):
        """The precise hole: baseline present + suite skipped used to pass."""
        qa_ok, comparison = self._invoke(require_capture=True, require_baseline=True, baseline_present=True)
        self.assertFalse(qa_ok, "A GPU lane that captured nothing must fail, not skip.")
        self.assertEqual(comparison["status"], "failed")
        self.assertTrue(comparison["require_capture"])

    def test_capture_required_skip_fails_with_no_baseline_too(self):
        qa_ok, comparison = self._invoke(require_capture=True, require_baseline=False, baseline_present=False)
        self.assertFalse(qa_ok)
        self.assertEqual(comparison["status"], "failed")

    def test_capture_not_required_preserves_the_legitimate_skip(self):
        """Off-by-default behavior is untouched: local headless runs still skip."""
        qa_ok, comparison = self._invoke(require_capture=False, require_baseline=True, baseline_present=True)
        self.assertTrue(qa_ok)
        self.assertEqual(comparison["status"], "skipped")
        self.assertFalse(comparison["require_capture"])

    def test_qa_suite_argv_uses_the_real_display_only_when_capture_required(self):
        """--headless has no RenderingDevice, so the suite cannot capture under
        it. The flag must actually change how the suite is launched, not just
        how its result is judged."""
        headless_runner = run_baseline_qa.BaselineQARunner(godot_binary="godot", qa_require_capture=False)
        capture_runner = run_baseline_qa.BaselineQARunner(godot_binary="godot", qa_require_capture=True)

        def qa_command(runner):
            for test in runner._build_test_table():
                if test["name"] == "QA Scene Suite":
                    return test["command"]
            self.fail("QA Scene Suite entry not found in the test table.")

        headless_cmd = qa_command(headless_runner)
        capture_cmd = qa_command(capture_runner)

        self.assertIn("--headless", headless_cmd)
        self.assertNotIn("--headless", capture_cmd)
        for flag in run_baseline_qa.gpu_display_args():
            self.assertIn(flag, capture_cmd)
        self.assertNotIn("--display-driver", headless_cmd)

    def test_render_thread_override_reaches_argv_exactly_once(self):
        """#104's whole subject is running one test OFF the render thread, and
        until this test existed nothing asserted the override survived to argv.

        It must intercept the REAL construction site. `_build_test_table()`
        entries do NOT carry the display args -- run_test() appends them
        (run_baseline_qa.py:540-549) -- so a version of this test that inspected
        the table skipped every entry and passed against a deliberately broken
        implementation. Verified: with the duplicate-flag shape restored, the
        table-based form still reported OK. This form patches subprocess.run and
        asserts the argv actually launched.

        The duplicate-count assertion is the load-bearing half. Appending a
        second `--render-thread` after a constant that already carried one also
        "works" -- Godot assigns separate_thread_render on every occurrence with
        no already-specified check (main/main.cpp:1492-1518), so the last wins --
        but it makes behaviour depend on duplicate-option precedence.
        """
        runner = run_baseline_qa.BaselineQARunner(godot_binary="godot")
        table = runner._build_test_table()
        gpu_tests = [t for t in table if t.get("type", "godot") == "godot" and t.get("requires_gpu")]
        self.assertTrue(gpu_tests, "no GPU test entries; this assertion would be vacuous")
        self.assertTrue(
            any(t.get("render_thread") == "separate" for t in gpu_tests),
            "no GPU test declares render_thread='separate'; the #104 override is "
            "unexercised, so this assertion would be vacuous",
        )

        captured = []

        class _Completed:
            returncode = 0
            stdout = ""
            stderr = ""

        def fake_run(command, *args, **kwargs):
            captured.append(list(command))
            return _Completed()

        for test in gpu_tests:
            captured.clear()
            with mock.patch.object(run_baseline_qa.subprocess, "run", side_effect=fake_run):
                runner.run_test(test)
            self.assertEqual(len(captured), 1, f"{test['name']}: expected one launch")
            command = captured[0]
            self.assertEqual(
                command.count("--render-thread"),
                1,
                f"{test['name']}: expected exactly one --render-thread in argv, "
                f"got {command.count('--render-thread')} ({command})",
            )
            expected = test.get("render_thread", "safe")
            self.assertEqual(
                command[command.index("--render-thread") + 1],
                expected,
                f"{test['name']}: --render-thread value does not match the "
                f"test's declared render_thread ({expected})",
            )

    def test_gpu_display_args_rejects_an_unsupported_render_thread(self):
        """Godot aborts on an unknown mode (main/main.cpp:1504-1510). Failing in
        the harness names the offending value instead of leaving a dead GPU lane."""
        with self.assertRaises(ValueError):
            run_baseline_qa.gpu_display_args("sepatate")

    def test_headless_skip_laundering_cannot_fire_on_a_capture_run(self):
        """_is_expected_headless_qa_skip() converts a non-zero exit into a
        success. It keys off '--headless' being in the argv, so a capture run
        must be structurally out of its reach - otherwise a GPU lane whose
        RenderingDevice died would be laundered into a pass."""
        markers = (
            "Failed to create primary local RenderingDevice\n"
            "Failed to create shared local RenderingDevice\n"
        )
        capture_cmd = [
            "godot",
            *run_baseline_qa.gpu_display_args(),
            "--script",
            "res://scripts/qa_test_runner.gd",
        ]
        self.assertFalse(
            run_baseline_qa.BaselineQARunner._is_expected_headless_qa_skip(
                "QA Scene Suite", capture_cmd, markers, ""
            )
        )
        headless_cmd = ["godot", "--headless", "--script", "res://scripts/qa_test_runner.gd"]
        self.assertTrue(
            run_baseline_qa.BaselineQARunner._is_expected_headless_qa_skip(
                "QA Scene Suite", headless_cmd, markers, ""
            )
        )


class BaselineCandidateValidationTest(unittest.TestCase):
    """Nothing that did not render may become the golden baseline (#522).

    This is the highest-stakes guard in the lane. The comparator's SSIM rule
    is `current >= baseline - MINIMUM_SSIM_DROP`, so a baseline that recorded
    ssim 0.0 - the value calculate_ssim returned for a NULL capture before
    #522 made it NaN - can never fail again. Freezing one silently disarms a
    blocking gate forever, and nothing downstream would ever report it.
    """

    @staticmethod
    def _scene(name="res://scenes/qa/qa_visual_diff.tscn", **overrides):
        entry = {
            "scene": name,
            "passed": True,
            "skipped": False,
            "message": "SSIM: 0.9900 (threshold: 0.95)",
            "metrics": {"ssim": 0.99, "ssim_threshold": 0.95},
        }
        entry.update(overrides)
        return entry

    def test_a_healthy_run_is_accepted(self):
        self.assertEqual(run_baseline_qa.validate_baseline_candidate([self._scene()]), [])

    def test_empty_results_are_rejected(self):
        self.assertTrue(run_baseline_qa.validate_baseline_candidate([]))

    def test_zero_ssim_is_rejected(self):
        """The exact historical hazard: a null capture scored 0.0."""
        reasons = run_baseline_qa.validate_baseline_candidate(
            [self._scene(metrics={"ssim_min": 0.0, "ssim_threshold": 0.95})]
        )
        self.assertTrue(any("did not render" in reason for reason in reasons), reasons)

    def test_nan_ssim_is_rejected(self):
        reasons = run_baseline_qa.validate_baseline_candidate(
            [self._scene(metrics={"ssim": float("nan"), "ssim_threshold": 0.95})]
        )
        self.assertTrue(any("NaN" in reason for reason in reasons), reasons)

    def test_failing_scene_is_rejected(self):
        reasons = run_baseline_qa.validate_baseline_candidate([self._scene(passed=False)])
        self.assertTrue(any("FAILED" in reason for reason in reasons), reasons)

    def test_skipped_scene_is_rejected(self):
        reasons = run_baseline_qa.validate_baseline_candidate([self._scene(skipped=True)])
        self.assertTrue(any("SKIPPED" in reason for reason in reasons), reasons)

    def test_self_skip_marker_in_message_is_rejected(self):
        """Belt and braces: a scene predating the `skipped` field still says so
        in its message, and the old runner recorded that as passed=true."""
        reasons = run_baseline_qa.validate_baseline_candidate(
            [self._scene(message="[QA_SKIP] Requires non-headless viewport.")]
        )
        self.assertTrue(any("self-skipped" in reason for reason in reasons), reasons)

    def test_metricless_scene_is_rejected(self):
        reasons = run_baseline_qa.validate_baseline_candidate([self._scene(metrics={})])
        self.assertTrue(any("no metrics" in reason for reason in reasons), reasons)

    def test_validator_is_idempotent_over_its_own_sanitized_output(self):
        """A scene whose every metric is machine-dependent (qa_performance_budget
        reports only FPS/frame-time) is left with an empty metrics dict by
        stripping. Without already_sanitized the validator would reject the
        very baseline it had just approved."""
        run = {
            "results": [
                {
                    "scene": "res://scenes/qa/qa_performance_budget.tscn",
                    "passed": True,
                    "skipped": False,
                    "message": "FPS avg=1095.9",
                    "metrics": {"avg_fps": 1095.9, "p99_frame_time_ms": 1.4},
                }
            ]
        }
        self.assertEqual(run_baseline_qa.validate_baseline_candidate(run["results"]), [])
        sanitized, dropped = run_baseline_qa.strip_non_deterministic_metrics(run)
        self.assertEqual(sanitized["results"][0]["metrics"], {})
        self.assertEqual(len(dropped), 2)
        self.assertEqual(
            run_baseline_qa.validate_baseline_candidate(sanitized["results"], already_sanitized=True),
            [],
            "Stripping must not turn an approved run into an invalid baseline.",
        )

    def test_metricless_scene_is_still_rejected_on_a_raw_run(self):
        """already_sanitized relaxes exactly one rule and must not leak into
        raw-run validation, where no metrics means the scene captured nothing."""
        self.assertTrue(
            run_baseline_qa.validate_baseline_candidate([self._scene(metrics={})]),
            "A raw run with a metric-less scene must still be rejected.",
        )

    def test_committed_baseline_on_disk_is_valid(self):
        """The file the blocking lane actually compares against must satisfy
        the guard. A hand-edited or stale baseline is exactly the silent
        disarming this whole mechanism exists to prevent."""
        baseline = ROOT / "tests" / "ci" / "baselines" / "qa_results.json"
        self.assertTrue(baseline.exists(), f"Committed QA baseline missing at {baseline}")
        payload = json.loads(baseline.read_text(encoding="utf-8"))
        reasons = run_baseline_qa.validate_baseline_candidate(
            payload.get("results", []), already_sanitized=True
        )
        self.assertEqual(reasons, [], f"Committed QA baseline is not a valid baseline: {reasons}")

    def test_committed_baseline_holds_no_machine_dependent_metrics(self):
        """Re-stripping the committed baseline must be a no-op; if it drops
        anything, a machine-dependent metric got in and the blocking lane
        would fail on runner contention."""
        baseline = ROOT / "tests" / "ci" / "baselines" / "qa_results.json"
        payload = json.loads(baseline.read_text(encoding="utf-8"))
        _sanitized, dropped = run_baseline_qa.strip_non_deterministic_metrics(payload)
        self.assertEqual(dropped, [], f"Committed baseline still contains machine-dependent metrics: {dropped}")

    def test_ssim_threshold_alone_is_not_treated_as_a_measurement(self):
        """`ssim_threshold` is configuration, not a captured value; a scene
        reporting only the threshold captured nothing, and the 0.95 must not
        be mistaken for a healthy score."""
        reasons = run_baseline_qa.validate_baseline_candidate(
            [self._scene(metrics={"ssim_threshold": 0.95})]
        )
        self.assertEqual(len(reasons), 1, reasons)
        self.assertIn("no SSIM measurement", reasons[0])
        self.assertIn("ssim_threshold", reasons[0])

    def test_non_positive_tie_break_margin_cannot_be_frozen(self):
        """A zero baseline makes a minimum-ratio rule vacuous, while the binary
        winner can still report `red`; baseline refresh must reject that state."""
        for value in (0.0, -0.001, float("nan")):
            with self.subTest(value=value):
                reasons = run_baseline_qa.validate_baseline_candidate(
                    [
                        self._scene(
                            name="res://scenes/qa/qa_sort_tie_breaker.tscn",
                            metrics={
                                "ssim_min": 1.0,
                                "ssim_threshold": 0.98,
                                "tie_break_winner": "red",
                                "tie_break_margin": value,
                            },
                        )
                    ]
                )
                self.assertTrue(any("tie-break margin" in reason for reason in reasons), reasons)


class NonDeterministicMetricStrippingTest(unittest.TestCase):
    """A blocking gate must measure the renderer, not the runner (#522).

    qa_performance_budget reported avg_fps ~1100-1260 across runs on an idle
    RTX 3090. Pinned into a baseline compared at MINIMUM_FPS_RATIO=0.85, a
    contended CI runner would fail the gate for being busy - the same trap
    #630/#624 hit with the frame-time gate. The scenes keep asserting their
    own absolute budgets internally (min_fps=20), which is where a perf
    assertion belongs.
    """

    def test_fps_and_frame_time_metrics_are_classified_non_deterministic(self):
        for name in ("avg_fps", "min_fps", "p1_fps", "p99_frame_time_ms", "max_frame_time_ms",
                     "near_gpu_sorter_last_sort_ms", "far_gpu_sorter_last_sort_ms"):
            self.assertTrue(run_baseline_qa.is_non_deterministic_baseline_metric(name), name)

    def test_ssim_and_pixel_metrics_are_kept(self):
        for name in ("ssim", "ssim_min", "ssim_avg", "ssim_threshold", "red_minus_blue",
                     "visible_splats", "sorted_splats", "red_dominance_margin"):
            self.assertFalse(run_baseline_qa.is_non_deterministic_baseline_metric(name), name)

    def test_serialized_colors_are_classified_by_value_not_name(self):
        """A rendered pixel value is a measurement wearing a string's clothes.

        Found by CI, not by reasoning: the lane's first self-hosted run failed
        on qa_sort_depth_order.center_color, baseline '(1.0, 0.4976, 0.5603,
        1.0)' vs current '(1.0, 0.498, 0.5956, 1.0)'. Both runs were correct —
        the baseline came from an optimized editor build, CI builds -O0, and
        the rasterized blue channel differs ~6%. Name-based classification
        could not have caught this: nothing about 'center_color' says
        'float vector'.
        """
        colour = "(1.0, 0.4976, 0.5603, 1.0)"
        self.assertTrue(run_baseline_qa.is_serialized_numeric_tuple(colour))
        self.assertTrue(run_baseline_qa.is_non_deterministic_baseline_metric("center_color", colour))
        self.assertFalse(
            run_baseline_qa.is_non_deterministic_baseline_metric("center_color"),
            "Without the value there is nothing in the NAME to classify on - "
            "which is exactly why both call sites must pass the value.",
        )

    def test_path_identity_strings_are_not_mistaken_for_measurements(self):
        """The value-shape rule must not swallow the enum-like strings that are
        the whole point of the exact-match comparison."""
        for value in (
            "INSTANCE.RASTER.COMPUTE",
            "ResidentInstanceAtlas",
            "success",
            "compute",
            "COMMON.SKIP.RESIDENT_NOT_FEASIBLE.RESIDENT_NO_INSTANCES",
        ):
            self.assertFalse(run_baseline_qa.is_serialized_numeric_tuple(value), value)
            self.assertFalse(run_baseline_qa.is_non_deterministic_baseline_metric("route_uid", value), value)

    def test_tuple_detection_is_not_fooled_by_near_misses(self):
        for value in ("(a, b)", "(1.0", "1.0, 2.0", "(1.0,)", "", "()", "(v1.0, v2.0)"):
            self.assertFalse(run_baseline_qa.is_serialized_numeric_tuple(value), value)
        for value in ("(1, 2)", "(-1.5, 0.25, 3)", "( 1.0 , 2.0 )"):
            self.assertTrue(run_baseline_qa.is_serialized_numeric_tuple(value), value)

    def test_committed_baseline_pins_no_rendered_pixel_values(self):
        """The regression that produced this rule must not be able to return:
        no metric in the committed baseline may be a serialized numeric tuple."""
        baseline = ROOT / "tests" / "ci" / "baselines" / "qa_results.json"
        payload = json.loads(baseline.read_text(encoding="utf-8"))
        offenders = [
            f"{entry.get('scene')}.{name}"
            for entry in payload.get("results", [])
            for name, value in (entry.get("metrics") or {}).items()
            if run_baseline_qa.is_serialized_numeric_tuple(value)
        ]
        self.assertEqual(offenders, [], f"Baseline pins build-dependent pixel values: {offenders}")

    def test_prefixed_variants_are_caught_by_the_predicate(self):
        """qa_sort_multi_instance emits near_*/far_* copies of every metric, so
        a hardcoded name list would miss them. This is why the classifier is a
        predicate over markers rather than a frozen set."""
        self.assertTrue(run_baseline_qa.is_non_deterministic_baseline_metric("near_gpu_sorter_last_sort_ms"))
        self.assertTrue(run_baseline_qa.is_non_deterministic_baseline_metric("far_avg_fps"))

    def test_stripping_removes_only_machine_dependent_metrics_and_reports_them(self):
        payload = {
            "summary": {"total_tests": 1},
            "results": [
                {
                    "scene": "res://scenes/qa/qa_performance_budget.tscn",
                    "passed": True,
                    "metrics": {"avg_fps": 1095.8, "p99_frame_time_ms": 1.4, "ssim": 0.99},
                }
            ],
        }
        sanitized, dropped = run_baseline_qa.strip_non_deterministic_metrics(payload)
        metrics = sanitized["results"][0]["metrics"]
        self.assertEqual(metrics, {"ssim": 0.99})
        self.assertEqual(
            dropped,
            [
                "res://scenes/qa/qa_performance_budget.tscn.avg_fps",
                "res://scenes/qa/qa_performance_budget.tscn.p99_frame_time_ms",
            ],
        )

    def test_stripping_does_not_mutate_the_caller_payload(self):
        payload = {"results": [{"scene": "s", "metrics": {"avg_fps": 100.0, "ssim": 0.9}}]}
        run_baseline_qa.strip_non_deterministic_metrics(payload)
        self.assertIn("avg_fps", payload["results"][0]["metrics"])


class PathIdentityComparisonTest(unittest.TestCase):
    """Path-identity metrics are compared for exact equality (#522).

    route_uid / data_source / raster_path / stage_*_status name WHICH CODE
    PATH ran. Measured identical across four independent runs, so a tolerance
    is the wrong tool: a route silently degrading to a SKIP is precisely what
    let qa_visual_diff score a perfect 1.0 while rendering nothing (#785), and
    no numeric threshold can see that.
    """

    def _compare(self, baseline_metrics, current_metrics, *, additional_current_scenes=None):
        with tempfile.TemporaryDirectory() as raw_td:
            td = Path(raw_td)
            scene = "res://scenes/qa/qa_sort_depth_order.tscn"
            payload = lambda metrics: {  # noqa: E731
                "summary": {"total_tests": 1},
                "results": [{"scene": scene, "passed": True, "skipped": False, "message": "", "metrics": metrics}],
            }
            qa_results = td / "qa_results.json"
            baseline = td / "baselines" / "qa_results.json"
            baseline.parent.mkdir(parents=True, exist_ok=True)
            current_payload = payload(current_metrics)
            for scene_name, metrics in (additional_current_scenes or {}).items():
                current_payload["results"].append(
                    {
                        "scene": scene_name,
                        "passed": True,
                        "skipped": False,
                        "message": "",
                        "metrics": metrics,
                    }
                )
            current_payload["summary"]["total_tests"] = len(current_payload["results"])
            qa_results.write_text(json.dumps(current_payload), encoding="utf-8")
            baseline.write_text(json.dumps(payload(baseline_metrics)), encoding="utf-8")

            runner = run_baseline_qa.BaselineQARunner(godot_binary="unused")
            ok = runner.compare_qa_baseline(
                qa_results_path=qa_results,
                baseline_path=baseline,
                update_baseline=False,
                require_baseline=True,
                report_path=None,
                summary_path=None,
            )
            return ok, runner.test_results["summary"]["qa_baseline"]

    def test_identical_path_identity_passes_and_is_counted(self):
        metrics = {"route_uid": "INSTANCE.RASTER.COMPUTE", "stage_sort_status": "success"}
        ok, comparison = self._compare(metrics, dict(metrics))
        self.assertTrue(ok)
        self.assertEqual(comparison["regressions"], [])
        self.assertEqual(comparison["metrics_checked"], 2, "Exact-match metrics must be counted as checked.")

    def test_a_changed_route_is_a_regression(self):
        ok, comparison = self._compare(
            {"route_uid": "INSTANCE.RASTER.COMPUTE"},
            {"route_uid": "COMMON.SKIP.RESIDENT_NOT_FEASIBLE.RESIDENT_NO_INSTANCES"},
        )
        self.assertFalse(ok, "A route degrading to a SKIP must fail the lane.")
        self.assertEqual(len(comparison["regressions"]), 1)
        self.assertEqual(comparison["regressions"][0]["metric"], "route_uid")

    def test_a_new_current_scene_without_a_baseline_fails_closed(self):
        """Activating a quarantined or newly added scene requires a reviewed
        baseline refresh; merely listing it as informational is fail-open."""
        metrics = {"route_uid": "INSTANCE.RASTER.COMPUTE"}
        new_scene = "res://scenes/qa/qa_newly_activated.tscn"
        ok, comparison = self._compare(
            metrics,
            dict(metrics),
            additional_current_scenes={new_scene: {"ssim_min": 1.0}},
        )
        self.assertFalse(ok, "A scene with no committed baseline must block the compare lane.")
        self.assertEqual(comparison["new_scenes"], [new_scene])
        self.assertEqual(comparison["status"], "failed")

    def test_a_missing_metric_is_a_regression_not_a_silent_pass(self):
        """If a scene stops emitting a pinned metric entirely, current is None.
        Skipping the comparison there would let a scene quietly stop reporting
        the very fact the baseline pins."""
        ok, comparison = self._compare({"stage_raster_status": "success"}, {})
        self.assertFalse(ok)
        self.assertEqual(comparison["regressions"][0]["current"], None)

    def test_boolean_flags_compare_exactly(self):
        ok, _ = self._compare({"streaming_data_source_seen": True}, {"streaming_data_source_seen": False})
        self.assertFalse(ok)

    def test_boolean_flags_cannot_degrade_to_numeric_values(self):
        """Python equality treats True == 1 and False == 0, but JSON types are
        part of the pinned path contract and must not disappear silently."""
        for baseline, current in ((True, 1), (False, 0)):
            with self.subTest(baseline=baseline, current=current):
                ok, comparison = self._compare(
                    {"stage_metrics_valid": baseline},
                    {"stage_metrics_valid": current},
                )
                self.assertFalse(
                    ok,
                    f"A pinned boolean becoming numeric must fail despite {baseline} == {current}.",
                )
                self.assertEqual(comparison["regressions"][0]["current"], current)
                self.assertIn("type and value", comparison["regressions"][0]["rule"])

    def test_numeric_rules_are_unaffected(self):
        """bool is a subclass of int in Python, so the exact-match branch must
        come first without capturing genuine numeric metrics."""
        ok, comparison = self._compare({"ssim_min": 0.99}, {"ssim_min": 0.985})
        self.assertTrue(ok, "0.985 is within MINIMUM_SSIM_DROP of 0.99.")
        ok, _ = self._compare({"ssim_min": 0.99}, {"ssim_min": 0.50})
        self.assertFalse(ok, "A real SSIM collapse must still be caught by the tolerance rule.")


class DisappearingAndUnruledMetricTest(PathIdentityComparisonTest):
    """Review findings on the comparison's blind spots (#522 review round 1).

    Three separate ways a pinned metric could stop being checked without
    anything saying so. Each is the same underlying shape as the defect this
    whole lane exists to remove: coverage that silently evaporates while the
    gate keeps reporting green.
    """

    def test_a_numeric_metric_that_disappears_is_a_regression(self):
        """Raised in review: a scene that still exits 0 but stops emitting (or
        renames) `ssim_min` used to be skipped, so a refactor could delete the
        SSIM contract and the comparison would report passed having checked
        nothing."""
        ok, comparison = self._compare({"ssim_min": 0.99}, {})
        self.assertFalse(ok, "A vanished numeric metric must fail, not be skipped.")
        self.assertEqual(len(comparison["regressions"]), 1)
        self.assertIn("missing", comparison["regressions"][0]["rule"])

    def test_a_metric_that_changes_type_is_a_regression(self):
        ok, _ = self._compare({"ssim_min": 0.99}, {"ssim_min": "n/a"})
        self.assertFalse(ok)

    def test_acceptance_thresholds_are_pinned_exactly(self):
        """Raised in review: lowering a scene's own acceptance margin makes it
        assert less while still passing. A threshold is a contract value, so no
        tolerance applies to it."""
        ok, _ = self._compare({"red_dominance_margin": 0.15}, {"red_dominance_margin": 0.15})
        self.assertTrue(ok)
        ok, comparison = self._compare({"red_dominance_margin": 0.15}, {"red_dominance_margin": 0.05})
        self.assertFalse(ok, "A lowered acceptance margin must fail the gate.")
        self.assertIn("acceptance contract", comparison["regressions"][0]["rule"])
        ok, _ = self._compare({"ssim_threshold": 0.95}, {"ssim_threshold": 0.5})
        self.assertFalse(ok)

    def test_measured_dominance_has_a_tolerance_but_still_catches_collapse(self):
        """Raised in review: the sort-order signal itself was compared by
        nothing. It is a rendered value, so it moves with the build - hence a
        ratio - but a collapse must still fail."""
        ok, _ = self._compare({"red_minus_blue": 0.440}, {"red_minus_blue": 0.404})
        self.assertTrue(ok, "The measured local-vs-CI build spread must not fail the gate.")
        ok, _ = self._compare({"red_minus_blue": 0.440}, {"red_minus_blue": 0.10})
        self.assertFalse(ok, "A dominance collapse must fail the gate.")

    def test_tie_break_margin_is_compared_and_catches_signal_collapse(self):
        """The binary winner can remain `red` while its red/green margin tends
        toward zero, so the measured margin needs its own baseline rule."""
        baseline = 0.00784314423799515
        observed_ci = 0.00784313678741455
        ok, comparison = self._compare({"tie_break_margin": baseline}, {"tie_break_margin": observed_ci})
        self.assertTrue(ok, "The observed optimized-vs-CI spread must stay green.")
        self.assertEqual(comparison["metrics_checked"], 1)
        self.assertEqual(comparison.get("unchecked_metrics", []), [])

        one_channel_lsb = 1.0 / 255.0
        ok, comparison = self._compare(
            {"tie_break_margin": baseline},
            {"tie_break_margin": one_channel_lsb},
        )
        self.assertFalse(ok, "A one-channel-LSB margin must fail even if tie_break_winner is unchanged.")
        self.assertEqual(comparison["regressions"][0]["metric"], "tie_break_margin")
        self.assertIn("baseline *", comparison["regressions"][0]["rule"])

    def test_the_dominance_floor_is_stricter_than_the_scene_s_own_gate(self):
        """The rule only adds value if it fires before the scene's own 0.15
        acceptance gate would. Otherwise it is decoration."""
        baseline = 0.404
        derived_floor = baseline * run_baseline_qa.MINIMUM_DOMINANCE_RATIO
        self.assertGreater(
            derived_floor, 0.15,
            f"Derived floor {derived_floor:.3f} must exceed the scenes' own 0.15 gate.",
        )

    def test_ssim_threshold_is_a_contract_not_a_measurement(self):
        """Review round 2: `ssim_threshold` contains "ssim", so consulting the
        generic measurement rule first gave it SSIM's 0.02 tolerance and a
        0.98 -> 0.97 weakening slipped through — silently defeating the
        exact-contract rule added in round 1. Classification order is the fix."""
        self.assertEqual(
            run_baseline_qa.BaselineQARunner(godot_binary="unused")._metric_rule("ssim_threshold")["kind"],
            "exact_contract",
        )
        ok, comparison = self._compare({"ssim_threshold": 0.98}, {"ssim_threshold": 0.97})
        self.assertFalse(ok, "A weakened SSIM acceptance threshold must fail the gate.")
        self.assertIn("acceptance contract", comparison["regressions"][0]["rule"])
        # The measurement itself keeps its tolerance.
        self.assertEqual(
            run_baseline_qa.BaselineQARunner(godot_binary="unused")._metric_rule("ssim_min")["kind"],
            "minimum_delta",
        )

    def test_a_numeric_metric_degrading_to_a_boolean_is_a_regression(self):
        """Review round 2: bool is a subclass of int, so `ssim_min` changing
        from 1.0 to `true` passed the numeric check and float(True) == 1.0 then
        satisfied the SSIM comparison — the type contract vanishing silently."""
        ok, comparison = self._compare({"ssim_min": 1.0}, {"ssim_min": True})
        self.assertFalse(ok, "A numeric metric that becomes a boolean must fail.")
        self.assertIn("missing or no longer numeric", comparison["regressions"][0]["rule"])

    def test_list_metrics_compare_by_equality(self):
        """`warnings` and `sorted_indices_preview` are deterministic
        collections; treating them as uncomparable made identical values fail."""
        ok, _ = self._compare({"warnings": ["Non-uniform scale detected."]},
                              {"warnings": ["Non-uniform scale detected."]})
        self.assertTrue(ok, "Identical lists must compare equal, not fail as uncomparable.")
        ok, _ = self._compare({"warnings": ["Non-uniform scale detected."]}, {"warnings": []})
        self.assertFalse(ok, "A vanished warning must fail.")

    def test_unruled_metrics_are_recorded_not_silently_dropped(self):
        """A numeric metric nobody knows how to compare is a coverage gap. An
        unrecorded gap reads as 'checked and fine' to anyone looking at
        metrics_checked."""
        ok, comparison = self._compare({"sort_cache_hits": 3}, {"sort_cache_hits": 9})
        self.assertTrue(ok, "An unruled metric must not fail the gate...")
        self.assertIn(
            "res://scenes/qa/qa_sort_depth_order.tscn.sort_cache_hits",
            comparison.get("unchecked_metrics", []),
            "...but it must be recorded as unchecked.",
        )

    def test_the_committed_baseline_pins_the_tie_break_winner(self):
        """Review finding: qa_sort_tie_breaker asserts only frame-to-frame
        stability, so a consistently REVERSED tie-break still scores SSIM 1.0.
        The recorded winner is what makes a reversal detectable, so the
        baseline must actually carry it."""
        baseline = ROOT / "tests" / "ci" / "baselines" / "qa_results.json"
        payload = json.loads(baseline.read_text(encoding="utf-8"))
        scene = next(
            (e for e in payload["results"] if "qa_sort_tie_breaker" in e["scene"]), None
        )
        self.assertIsNotNone(scene, "qa_sort_tie_breaker must be in the committed baseline.")
        self.assertIn(
            "tie_break_winner", scene["metrics"],
            "Without a pinned winner a reversed tie-break is invisible to this lane.",
        )
        self.assertIsInstance(
            scene["metrics"]["tie_break_winner"], str,
            "The winner must be a string so it is compared for exact equality.",
        )


QA_TEST_BASE_SCRIPT = "res://scripts/qa_test_base.gd"
QA_SCORER_TEST_SCRIPT = "res://tests/test_qa_scorer.gd"
SSIM_THRESHOLD_LITERAL_RE = re.compile(r"^(?:@export\s+var\s+)?(\w*ssim\w*threshold)\b[^=]*=\s*([\d.]+)", re.MULTILINE)


def _qa_test_base_const(name):
    """The literal value of a constant in qa_test_base.gd, as text."""
    text = (QA_PROJECT_ROOT / QA_TEST_BASE_SCRIPT[len("res://"):]).read_text(encoding="utf-8")
    match = re.search(rf"^const {name} := (.+)$", text, re.MULTILINE)
    if match is None:
        raise AssertionError(f"qa_test_base.gd no longer defines {name}")
    return match.group(1).strip().strip('"')


class SimilarityScorerTest(unittest.TestCase):
    """A score counts only against a baseline of the same scorer (#1864).

    The first scorer did not see colour, depth order or 30 percent less light, and
    the committed baseline holds its scores of 1.0. A new scorer that also reports
    1.0 would satisfy `current >= baseline - 0.02` without anything having been
    compared. So a changed scorer fails the lane until the scores are recaptured,
    and the failure says that this is a missing capture, not a regression.
    """

    _compare = PathIdentityComparisonTest._compare

    def test_a_perfect_score_does_not_pass_against_another_scorers_baseline(self):
        ok, comparison = self._compare(
            {"route_uid": "A", "ssim_min": 1.0, "ssim_threshold": 0.95},
            {"route_uid": "A", "ssim_min": 1.0, "ssim_threshold": 0.9975, "similarity_scorer": "new"},
        )
        self.assertFalse(ok, "scores of two different scorers were accepted as a comparison")
        self.assertEqual(comparison["status"], "failed")
        self.assertEqual(comparison["regressions"], [], "a missing capture must not read as a regression")
        self.assertEqual(comparison["metrics_checked"], 1, "the uncompared scores were counted as checked")
        [mismatch] = comparison["scorer_mismatches"]
        self.assertIsNone(mismatch["baseline_scorer"])
        self.assertEqual(
            mismatch["current_metrics"],
            {"similarity_scorer": "new", "ssim_min": 1.0, "ssim_threshold": 0.9975},
        )
        [note] = comparison["notes"]
        for needed in (mismatch["scene"], "NOT COMPARED", "gh workflow run baseline_qa.yml", "baseline-qa-gpu-results"):
            self.assertIn(needed, note)
        markdown = run_baseline_qa.BaselineQARunner("unused")._build_baseline_summary_markdown(comparison)
        self.assertIn("[FAIL]", markdown)
        self.assertIn("Similarity Not Compared", markdown)

    def test_everything_else_is_still_compared(self):
        ok, comparison = self._compare(
            {"route_uid": "A", "ssim_min": 1.0, "ssim_avg": 1.0},
            {"route_uid": "B", "ssim_min": 1.0, "similarity_scorer": "new"},
        )
        self.assertFalse(ok)
        self.assertEqual([entry["metric"] for entry in comparison["regressions"]], ["route_uid", "ssim_avg"])

    def test_the_same_scorer_is_compared(self):
        baseline = {"ssim_min": 1.0, "similarity_scorer": "new"}
        ok, comparison = self._compare(baseline, dict(baseline))
        self.assertTrue(ok, comparison)
        self.assertEqual(comparison["metrics_checked"], 2)
        ok, comparison = self._compare(baseline, {**baseline, "ssim_min": 0.9})
        self.assertFalse(ok)
        self.assertEqual(len(comparison["regressions"]), 1)

    def test_a_scene_that_stops_naming_its_scorer_fails(self):
        ok, comparison = self._compare({"ssim_min": 1.0, "similarity_scorer": "new"}, {"ssim_min": 1.0})
        self.assertFalse(ok)
        self.assertEqual(len(comparison["scorer_mismatches"]), 1)

    def test_a_scene_that_never_scored_is_a_regression_not_a_missing_recapture(self):
        """A blank picture stops a scene before it scores, so it reports no score and no scorer."""
        baseline = {"ssim_min": 1.0, "ssim_threshold": 0.9975, "similarity_scorer": "new"}
        # qa_sort_tie_breaker writes its threshold before it scores, the route scenes after.
        for current in ({"route_label": "instance"}, {"ssim_threshold": 0.9975}):
            with self.subTest(current=current):
                ok, comparison = self._compare(baseline, current)
                self.assertFalse(ok)
                self.assertEqual(comparison["scorer_mismatches"], [])
                self.assertEqual(comparison["notes"], [])
                self.assertEqual(
                    [entry["metric"] for entry in comparison["regressions"]],
                    sorted(set(baseline) - set(current)),
                )

    def test_the_committed_baseline_is_green_only_for_scores_of_todays_scorer(self):
        """A run that repeats every committed value still has to name a recaptured scorer.

        Holds before and after the recapture: the scenes that must fail are derived
        from what the committed entries name.
        """
        scorer = _qa_test_base_const("SIMILARITY_SCORER")
        baseline = json.loads(QA_BASELINE.read_text(encoding="utf-8"))
        current = json.loads(json.dumps(baseline))
        scored = []
        for entry in current["results"]:
            if any("ssim" in name for name in entry["metrics"]):
                scored.append(entry)
                entry["metrics"]["similarity_scorer"] = scorer
        self.assertEqual(len(scored), 4, "the scenes that score similarity changed; check this test")
        stale = sorted(
            entry["scene"]
            for entry in baseline["results"]
            if any("ssim" in name for name in entry["metrics"])
            and entry["metrics"].get("similarity_scorer") != scorer
        )
        with tempfile.TemporaryDirectory() as raw_td:
            results = Path(raw_td) / "qa_results.json"
            results.write_text(json.dumps(current), encoding="utf-8")
            runner = run_baseline_qa.BaselineQARunner(godot_binary="unused")
            ok = runner.compare_qa_baseline(
                qa_results_path=results, baseline_path=QA_BASELINE, require_baseline=True
            )
        comparison = runner.test_results["summary"]["qa_baseline"]
        self.assertEqual([entry["scene"] for entry in comparison["scorer_mismatches"]], stale)
        self.assertEqual(ok, not stale, comparison["regressions"])

    def test_no_qa_scene_accepts_less_than_the_derived_similarity(self):
        floor = float(_qa_test_base_const("SSIM_MIN_SIMILARITY"))
        self.assertGreaterEqual(floor, 0.98, "the requirement of the first scorer was lowered")
        qa_texts = _qa_reference_closure(QA_PROJECT_ROOT, _qa_closure_roots(QA_PROJECT_ROOT))
        uses = [source for source, text in qa_texts.items() if "= SSIM_MIN_SIMILARITY" in text]
        self.assertEqual(
            sorted(uses),
            [
                "res://scenes/qa/qa_sort_tie_breaker.gd",
                "res://scenes/qa/qa_stream_paged_world.gd",
                ROUTE_CAPTURE_SCRIPT,
            ],
            "a scene that scores similarity must take its threshold from qa_test_base.gd",
        )
        for source in uses:
            # The value holds for one capture size only, so the scene must also render at that size.
            self.assertIn("scores_similarity = true", qa_texts[source], source)
        lowered = [
            f"{source}: {name} = {value}"
            for source, text in sorted(qa_texts.items())
            for name, value in SSIM_THRESHOLD_LITERAL_RE.findall(text)
            if float(value) < floor
        ]
        self.assertEqual(lowered, [], f"a QA scene accepts a similarity below {floor}")
        self.assertTrue(SSIM_THRESHOLD_LITERAL_RE.findall("ssim_threshold = 0.95\n"), "the scan sees nothing")

    def test_the_scorer_test_runs_in_a_hosted_lane(self):
        """A correct test that no lane starts is the usual way a guard dies."""
        table = run_baseline_qa.BaselineQARunner(godot_binary="godot")._build_test_table()
        [entry] = [test for test in table if test.get("script") == QA_SCORER_TEST_SCRIPT]
        self.assertFalse(entry.get("requires_gpu", False))
        self.assertIn("SCRIPT ERROR", entry["fail_markers"])
        script = (ROOT / entry["project_path"] / QA_SCORER_TEST_SCRIPT[len("res://"):]).read_text(encoding="utf-8")
        self.assertIn(entry["pass_marker"], script)
        selected = [
            selector
            for _location, selector in _extract_baseline_qa_invocations()
            if selector is not None and entry["category"] in selector and "ply" in selector
        ]
        self.assertTrue(selected, f"no hosted lane selects the category {entry['category']!r}")


class MetricValueFormattingTest(unittest.TestCase):
    """The red path must be able to report red (#522).

    The regression reporter forced every field through float(), so the first
    string regression it ever encountered raised ValueError and killed the run
    instead of printing the failure. Caught by mutation-proving the exact-match
    rule; without the mutation the crash would have shipped in a path that only
    executes when something is already broken.
    """

    def test_strings_and_none_render_without_raising(self):
        self.assertEqual(run_baseline_qa._format_metric_value("INSTANCE.RASTER.COMPUTE"), "'INSTANCE.RASTER.COMPUTE'")
        self.assertEqual(run_baseline_qa._format_metric_value(None), "None")
        self.assertEqual(run_baseline_qa._format_metric_value(True), "True")

    def test_numbers_keep_their_fixed_precision(self):
        self.assertEqual(run_baseline_qa._format_metric_value(0.985), "0.985000")
        self.assertEqual(run_baseline_qa._format_metric_value(3), "3.000000")

    def test_markdown_summary_renders_a_string_regression(self):
        comparison = {
            "status": "failed",
            "mode": "compare",
            "scenes_checked": 1,
            "metrics_checked": 1,
            "missing_scenes": [],
            "new_scenes": [],
            "regressions": [
                {
                    "scene": "res://scenes/qa/qa_sort_depth_order.tscn",
                    "metric": "route_uid",
                    "baseline": "INSTANCE.RASTER.COMPUTE",
                    "current": "COMMON.SKIP.RESIDENT_NOT_FEASIBLE.RESIDENT_NO_INSTANCES",
                    "threshold": "INSTANCE.RASTER.COMPUTE",
                    "rule": "current == baseline (path identity)",
                }
            ],
            "notes": [],
        }
        runner = run_baseline_qa.BaselineQARunner(godot_binary="unused")
        markdown = runner._build_baseline_summary_markdown(comparison)
        self.assertIn("route_uid", markdown)
        self.assertIn("COMMON.SKIP", markdown)



# --------------------------------------------------------------------------
# The QA corpus is pinned.
#
# The QA scenes used to load res://tests/fixtures/test_splats.ply, which is a
# BENCHMARK fixture: prepare_synthetic_assets.py writes it at 1024 splats with the
# Python fallback and at 10000 with the C++ producer, and its floor (10000) needs
# the latter. The QA route pairs compare that PLY against the committed 1024-splat
# test_splats.gsplatworld, and qa_results.json was measured at 1024. So any runner
# that generated the benchmark corpus properly handed the QA suite a fixture
# mismatch (qa_route_capture_base.gd refuses to score) that said nothing about the
# renderer. The QA scenes now load qa_splats_1024.ply, which only the Python
# generator writes. Everything below is derived from the sources: the scene
# files, the prep script's own tables, the world file's header, the baseline.
# --------------------------------------------------------------------------
QA_PROJECT_ROOT = ROOT / "tests" / "examples" / "godot" / "test_project"
QA_PROJECT_RELATIVE = "tests/examples/godot/test_project/"
PREP_SCRIPT = ROOT / "tests" / "runtime" / "prepare_synthetic_assets.py"
QA_BASELINE = ROOT / "tests" / "ci" / "baselines" / "qa_results.json"
ROUTE_CAPTURE_SCRIPT = "res://scripts/qa_route_capture_base.gd"

# Literal path characters only: a `%s`, `{}` or `+` means the path is built at run
# time, and _unverifiable_ply_mentions() fails that closed instead of checking a
# path that is never loaded.
PLY_REFERENCE_RE = re.compile(r"res://[\w./-]+\.ply\b")
RES_REFERENCE_RE = re.compile(r"res://[^\"'\s)]+")
# Files a QA scene can pull in by reference and that can themselves load a PLY.
QA_TEXT_SUFFIXES = (".gd", ".tscn", ".tres")
WORLD_REFERENCE_RE = re.compile(r"res://[^\"'\s)]+\.gsplatworld\b")
EXT_RESOURCE_RE = re.compile(r"^\[ext_resource\b([^\]]*)\]", re.MULTILINE)
ATTRIBUTE_RE = re.compile(r'(\w+)="([^"]*)"')
SCENE_PROPERTY_RE = re.compile(r'^(capture_slot|route_role)\s*=\s*"([^"]*)"', re.MULTILINE)
SCRIPT_PROPERTY_RE = re.compile(r'^script\s*=\s*ExtResource\("([^"]+)"\)', re.MULTILINE)
EXTENDS_RE = re.compile(r'^extends\s+(?:"([^"]+)"|([A-Za-z_]\w*))', re.MULTILINE)
CLASS_NAME_RE = re.compile(r"^class_name\s+([A-Za-z_]\w*)", re.MULTILINE)

# modules/gaussian_splatting/io/gaussian_splat_world_io.cpp:536-572 reads the header as
# u32 magic, version, flags, splat_count, sh_degree, sh_first_order, sh_high_order;
# two Vector3 bounds (float x3 each); u32 chunk_count; then u64 gaussian_offset at
# byte 56 -- ending at kHeaderSizeBytes = 104 (:39). kFlagCompressed = 1 << 4 (:37).
# The gaussian block is splat_count x sizeof(Gaussian) = 144 bytes, and
# `Vector3 position` is the struct's first field (core/gaussian_data.h:158-194).
WORLD_MAGIC = 0x57505347
WORLD_HEADER_BYTES = 104
WORLD_GAUSSIAN_OFFSET_FIELD = 56
WORLD_FLAG_COMPRESSED = 1 << 4
GAUSSIAN_STRUCT_BYTES = 144
# GS_PIN_GAUSSIAN_FIELD pins both offsets in core/gaussian_data.h. Bit 0 of render_meta is
# the colour encoding, 1 = linear.
GAUSSIAN_NORMAL_OFFSET = 100
GAUSSIAN_RENDER_META_OFFSET = 132
# A position the generator writes and the bake stores is the same float32; the
# tolerance only absorbs a libm that rounds a sin/cos differently. A 1% change of
# the spec's scale already moves positions by ~0.03.
POSITION_TOLERANCE = 1e-4


def _world_header_splat_count(data):
    """splat_count from a .gsplatworld header, or None when it is not one."""
    if len(data) < 16:
        return None
    magic, _version, _flags, splat_count = struct.unpack_from("<IIII", data, 0)
    return splat_count if magic == WORLD_MAGIC else None


def _world_splat_positions(data):
    """Sorted (x, y, z) of every splat an uncompressed .gsplatworld stores, or None."""
    if len(data) < WORLD_HEADER_BYTES:
        return None
    magic, _version, flags, splat_count = struct.unpack_from("<IIII", data, 0)
    if magic != WORLD_MAGIC or flags & WORLD_FLAG_COMPRESSED:
        return None
    offset = struct.unpack_from("<Q", data, WORLD_GAUSSIAN_OFFSET_FIELD)[0]
    if offset < WORLD_HEADER_BYTES or offset + splat_count * GAUSSIAN_STRUCT_BYTES > len(data):
        return None
    return sorted(
        struct.unpack_from("<3f", data, offset + index * GAUSSIAN_STRUCT_BYTES)
        for index in range(splat_count)
    )


def _spec_positions(module, spec):
    """Sorted (x, y, z) the Python generator writes for `spec`, as float32 like the file."""
    def f32(value):
        return struct.unpack("<f", struct.pack("<f", value))[0]

    return sorted(tuple(f32(component) for component in row[:3]) for row in module._generate_rows(spec))


def _res_to_repo(res_path):
    return QA_PROJECT_RELATIVE + res_path[len("res://"):]


def _root_node_script(scene_text):
    """The res:// script attached to a scene's ROOT node, or None."""
    resources = {}
    for match in EXT_RESOURCE_RE.findall(scene_text):
        attributes = dict(ATTRIBUTE_RE.findall(match))
        if "id" in attributes and "path" in attributes:
            resources[attributes["id"]] = attributes["path"]
    blocks = re.split(r"^(?=\[)", scene_text, flags=re.MULTILINE)
    for block in blocks:
        if block.startswith("[node ") and "parent=" not in block.split("]", 1)[0]:
            script = SCRIPT_PROPERTY_RE.search(block)
            return resources.get(script.group(1)) if script else None
    return None


def _script_chain(script, qa_texts):
    """`script` and everything it extends, through res:// paths or class_name."""
    class_paths = {
        name: path
        for path, text in qa_texts.items()
        if path.endswith(".gd")
        for name in CLASS_NAME_RE.findall(text)
    }
    chain = []
    current = script
    while current and current not in chain:
        chain.append(current)
        match = EXTENDS_RE.search(qa_texts.get(current, ""))
        if match is None:
            break
        current = match.group(1) or class_paths.get(match.group(2))
    return chain


def _qa_route_pairs(qa_texts):
    """{capture_slot: {route_role: [(scene, fixture res paths)]}} from the route scenes.

    A route scene is one whose ROOT node's script is, or extends,
    qa_route_capture_base.gd -- resolved through the attached script and its
    `extends` chain, not by finding the base path in the scene text. A scene that
    attaches a wrapper script is a route scene too (#991 review).
    """
    pairs = {}
    for scene, text in qa_texts.items():
        if not scene.endswith(".tscn"):
            continue
        if ROUTE_CAPTURE_SCRIPT not in _script_chain(_root_node_script(text), qa_texts):
            continue
        properties = dict(SCENE_PROPERTY_RE.findall(text))
        fixtures = [
            dict(ATTRIBUTE_RE.findall(match)).get("path", "")
            for match in EXT_RESOURCE_RE.findall(text)
        ]
        fixtures = [path for path in fixtures if path.endswith((".ply", ".gsplatworld"))]
        slot, role = properties.get("capture_slot"), properties.get("route_role")
        pairs.setdefault(slot, {}).setdefault(role, []).append((scene, fixtures))
    return pairs


def _route_properties_without_the_route_script(qa_texts):
    """Scenes that set route properties but whose script does not resolve to the base."""
    return sorted(
        scene
        for scene, text in qa_texts.items()
        if scene.endswith(".tscn")
        and SCENE_PROPERTY_RE.search(text)
        and ROUTE_CAPTURE_SCRIPT not in _script_chain(_root_node_script(text), qa_texts)
    )


def _project_class_paths(project_root):
    """{class_name: res path} for every script in the project that declares one."""
    classes = {}
    for path in sorted(project_root.rglob("*.gd")):
        if ".godot" in path.parts:
            continue
        try:
            text = path.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError):
            continue
        for name in CLASS_NAME_RE.findall(text):
            classes[name] = "res://" + path.relative_to(project_root).as_posix()
    return classes


def _qa_reference_closure(project_root, roots, class_paths=None):
    """{res path: text} for every scene/script/resource reachable from `roots`.

    A QA scene loads PLYs through its own attached script, that script's base
    classes, and anything they preload -- not only through `scenes/qa/*.tscn` and
    `scripts/qa_*.gd`. So the scanned set is followed from the references
    themselves (ext_resource paths, extends/preload/load strings), transitively,
    instead of being named by a glob that a new scene script can sit outside of.

    A global class is reachable by NAME -- `extends GSQATest`, `GSQATest.new()` --
    with no res:// string anywhere, so `class_paths` names are followed too.
    """
    if class_paths is None:
        class_paths = _project_class_paths(project_root)
    name_re = (
        re.compile(r"\b(" + "|".join(sorted(map(re.escape, class_paths))) + r")\b")
        if class_paths
        else None
    )
    texts = {}
    queue = list(roots)
    while queue:
        res = queue.pop()
        if res in texts or not res.endswith(QA_TEXT_SUFFIXES):
            continue
        path = project_root / res[len("res://"):]
        if not path.is_file():
            continue
        texts[res] = path.read_text(encoding="utf-8")
        for reference in RES_REFERENCE_RE.findall(texts[res]):
            reference = reference.rstrip(".,;:")
            if reference.endswith(QA_TEXT_SUFFIXES) and reference not in texts:
                queue.append(reference)
        if name_re is not None and res.endswith(".gd"):
            for name in set(name_re.findall(texts[res])):
                if class_paths[name] not in texts:
                    queue.append(class_paths[name])
    return texts


# Any call whose name contains `load`: load, preload, ResourceLoader.load,
# load_threaded_request, GaussianSplatAsset/GaussianData.load_from_file,
# PLYLoader.load_file, ... -- matched by shape, not by a list of names that drifts.
# Group 3 is empty when the call does not close on its own line.
LOADER_CALL_RE = re.compile(r"\b([\w.]*load\w*)\s*\(([^)]*)(\)?)", re.IGNORECASE)
LITERAL_RES_ARGUMENT_RE = re.compile(r"""^\s*("res://[^"]*"|'res://[^']*')\s*(,.*)?$""")
FUNCTION_DEFINITION_RE = re.compile(r"^(static\s+)?func\b")

# POLICY, so enumerated: the loader calls in QA code whose argument is not a
# literal res:// path, each with the reason it cannot load a PLY. Keyed by the
# exact call text, so an edited call leaves the list and fails closed; an entry
# whose call is gone is reported as stale.
QA_NON_LITERAL_LOADS = {
    ("res://scripts/qa_test_runner.gd", "load(scene_path)"):
        "loads the scenes listed in test_scenes, which are this closure's own roots",
    ("res://scripts/qa_route_capture_base.gd", "Image.load_from_file(ref_path)"):
        "reads back the PNG capture the reference route wrote (_capture_path), not a splat fixture",
    ("res://scenes/qa/qa_stream_paged_world.gd",
     'ResourceLoader.load(_package, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)'):
        "loads the .gsplatworld package the scene itself generated and saved just before",
    ("res://scenes/qa/qa_stream_paged_world.gd", "Image.load_from_file(path)"):
        "reads the committed reference picture (REFERENCE_NAME, a PNG), not a splat fixture",
}


def _unresolved_loads(source, text):
    """Loader calls in a QA script whose target this check cannot read as a literal path.

    A path is a PLY only if something loads it, and `load("...test_splats." + "ply")`
    loads one without a `.ply` or a res:// literal anywhere on the line (#991
    review). So the rule is on the CALL: its argument must be one literal res://
    path (checked like any other reference), or the call must be on the policy
    list above. Anything else -- a variable, an expression, a call spanning lines
    -- fails closed.
    """
    problems = []
    if not source.endswith(".gd"):
        return problems
    for number, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if stripped.startswith("#") or FUNCTION_DEFINITION_RE.match(stripped):
            continue
        for name, argument, closed in LOADER_CALL_RE.findall(stripped):
            call = f"{name}({argument.strip()})"
            if not closed:
                problems.append(
                    f"{source}:{number} {name}(...) does not close on its line, so its target "
                    f"cannot be read: {stripped[:120]!r}"
                )
            elif not argument.strip() or LITERAL_RES_ARGUMENT_RE.match(argument):
                continue
            elif (source, call) not in QA_NON_LITERAL_LOADS:
                problems.append(
                    f"{source}:{number} {call} loads a target this check cannot resolve to a "
                    "literal res:// path; make it a literal or add it to QA_NON_LITERAL_LOADS "
                    "with the reason it cannot load a PLY"
                )
    return problems


def _ply_resource_references(source, text):
    """The PLY paths `source` actually LOADS -- not every PLY path its text mentions.

    A comment or a diagnostic naming test_splats.ply is not a load, and scanning
    raw text failed the guard on one (#991 review). In a script, a load is a loader
    call with a literal res:// argument; a non-literal loader call fails closed in
    _unresolved_loads(). In a scene or resource, a path value is data the engine or
    the attached script consumes, so every res:// PLY path there counts.
    """
    if not source.endswith(".gd"):
        references = set(PLY_REFERENCE_RE.findall(text))
        for match in EXT_RESOURCE_RE.findall(text):
            path = dict(ATTRIBUTE_RE.findall(match)).get("path", "")
            if path.endswith(".ply"):
                references.add(path)
        return sorted(references)
    references = set()
    for line in text.splitlines():
        stripped = line.strip()
        if stripped.startswith("#") or FUNCTION_DEFINITION_RE.match(stripped):
            continue
        for _name, argument, closed in LOADER_CALL_RE.findall(stripped):
            literal = LITERAL_RES_ARGUMENT_RE.match(argument)
            if closed and literal and literal.group(1)[1:-1].endswith(".ply"):
                references.add(literal.group(1)[1:-1])
    return sorted(references)


# Written by qa_route_capture_base.gd for every route scene
# (`result_metrics["source_splat_count"]`, :158) and, for the candidate only, when it
# loads the reference manifest (`result_metrics["reference_source_splat_count"]`, :391).
ROUTE_COUNT_METRICS = {
    "reference": ("source_splat_count",),
    "candidate": ("source_splat_count", "reference_source_splat_count"),
}


def _qa_corpus_failures(
    qa_texts,
    spec_counts,
    cpp_generated,
    floor_governed,
    world_counts,
    baseline_payload,
    spec_positions=None,
    world_positions=None,
):
    """Everything that would let a producer choice change what the QA suite loads."""
    failures = []

    for source, text in sorted(qa_texts.items()):
        failures.extend(_unresolved_loads(source, text))
        for ply in _ply_resource_references(source, text):
            if ply in floor_governed:
                failures.append(
                    f"{source} loads {ply}, a floor-governed benchmark fixture whose "
                    "producer (and size) depends on the prep command"
                )
            repo_path = _res_to_repo(ply)
            if repo_path not in spec_counts:
                failures.append(f"{source} loads {ply}, which prepare_synthetic_assets.py does not generate")
            if Path(ply).name in cpp_generated:
                failures.append(
                    f"{source} loads {ply}, which the C++ producer writes when a binary is given"
                )
        if source.endswith(".tscn"):
            for match in EXT_RESOURCE_RE.findall(text):
                attributes = dict(ATTRIBUTE_RE.findall(match))
                if attributes.get("path", "").endswith(".ply") and "uid" in attributes:
                    failures.append(
                        f"{source} references {attributes['path']} with uid {attributes['uid']}: "
                        "Godot resolves a uid before the path, and a generated fixture has no "
                        "stable uid, so the scene can load a different file than it names"
                    )

    for (source, call), _reason in sorted(QA_NON_LITERAL_LOADS.items()):
        if call not in qa_texts.get(source, ""):
            failures.append(
                f"QA_NON_LITERAL_LOADS lists {call} in {source}, which no longer makes that call; "
                "remove the stale entry"
            )

    for scene in _route_properties_without_the_route_script(qa_texts):
        failures.append(
            f"{scene} sets capture_slot/route_role but its root script does not resolve to "
            f"{ROUTE_CAPTURE_SCRIPT}, so its route pair cannot be checked"
        )

    pairs = _qa_route_pairs(qa_texts)
    if not pairs:
        failures.append(f"no QA route pair found (no scene uses {ROUTE_CAPTURE_SCRIPT})")
    baseline_entries = {
        entry.get("scene"): entry
        for entry in baseline_payload.get("results", [])
        if isinstance(entry, dict)
    }
    quarantined = set((baseline_payload.get("quarantined") or {}).keys())
    for slot, roles in sorted(pairs.items(), key=lambda item: str(item[0])):
        if sorted(roles) != ["candidate", "reference"] or any(len(v) != 1 for v in roles.values()):
            failures.append(f"route slot {slot!r} is not exactly one reference and one candidate: {roles}")
            continue
        counts = {}
        roles_by_scene = {}
        for role, [(scene, fixtures)] in roles.items():
            roles_by_scene[scene] = role
            if len(fixtures) != 1:
                failures.append(f"{scene} does not name exactly one splat fixture: {fixtures}")
                continue
            fixture = fixtures[0]
            if fixture.endswith(".ply"):
                count = spec_counts.get(_res_to_repo(fixture))
            else:
                count = world_counts.get(fixture)
            if count is None:
                failures.append(f"{scene}: the splat count of {fixture} could not be determined")
                continue
            counts[scene] = count
        if len(counts) != 2:
            continue
        if len(set(counts.values())) != 1:
            failures.append(f"route slot {slot!r} compares fixtures of different sizes: {counts}")
            continue
        expected = next(iter(counts.values()))

        # Same size is not same splats. A different seed, pattern or scale in the QA
        # PLY's spec keeps the count and every check above green while the route
        # pair compares two different corpora (#991 review). So the splats the spec
        # GENERATES are compared with the splats the committed bake STORES.
        if spec_positions is not None and world_positions is not None:
            pair_fixtures = [fixtures[0] for [(_scene, fixtures)] in roles.values()]
            plys = [f for f in pair_fixtures if f.endswith(".ply")]
            worlds = [f for f in pair_fixtures if f.endswith(".gsplatworld")]
            if len(plys) == 1 and len(worlds) == 1:
                generated = spec_positions.get(_res_to_repo(plys[0]))
                stored = world_positions.get(worlds[0])
                if generated is None or stored is None:
                    failures.append(
                        f"route slot {slot!r}: the splats of {plys[0]} and {worlds[0]} could not "
                        "both be read, so the pair's content is unverified"
                    )
                elif len(generated) != len(stored) or max(
                    abs(a - b) for g, s in zip(generated, stored) for a, b in zip(g, s)
                ) > POSITION_TOLERANCE:
                    failures.append(
                        f"route slot {slot!r}: {plys[0]} generates different splats than "
                        f"{worlds[0]} holds; rebake the world from the spec (and re-measure "
                        "the baseline) or restore the spec the bake was made from"
                    )

        for scene in counts:
            # A quarantined scene is not compared, so it has no baseline entry to hold.
            if scene in quarantined:
                continue
            # REQUIRED, not merely checked when present: the runtime comparator
            # iterates the baseline's keys, so a deleted count field would silently
            # stop being compared at all -- in this check and at run time.
            entry = baseline_entries.get(scene)
            if entry is None:
                failures.append(f"{scene}: route scene has no entry in the committed baseline")
                continue
            metrics = entry.get("metrics")
            if not isinstance(metrics, dict):
                failures.append(f"{scene}: the committed baseline entry has no metrics object")
                continue
            for key in ROUTE_COUNT_METRICS[roles_by_scene[scene]]:
                if key not in metrics:
                    failures.append(
                        f"{scene}: the committed baseline does not record {key}, so the "
                        "fixture size is not compared"
                    )
                elif metrics[key] != expected:
                    failures.append(
                        f"{scene}: the committed baseline records {key}={metrics[key]} but the "
                        f"route's fixtures hold {expected} splats"
                    )
    return failures


def _load_prep_module():
    spec = importlib.util.spec_from_file_location("prepare_synthetic_assets_for_qa_corpus", PREP_SCRIPT)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    # Registered first: the script's dataclasses resolve their module by name.
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def _load_prep_tables(module=None):
    module = module or _load_prep_module()
    spec_counts = {entry.relative_path: entry.count for entry in module.CANONICAL_SPECS}
    return spec_counts, set(module.CPP_GENERATED_FILENAMES), set(module.ASSET_MIN_SPLAT_COUNTS)


def _qa_closure_roots(project_root):
    """Every QA scene on disk, and the runner that decides which of them run."""
    roots = [
        "res://" + path.relative_to(project_root).as_posix()
        for path in sorted((project_root / "scenes" / "qa").glob("*.tscn"))
    ]
    return roots + ["res://scripts/qa_test_runner.gd"]


def _real_qa_corpus_inputs():
    qa_texts = _qa_reference_closure(QA_PROJECT_ROOT, _qa_closure_roots(QA_PROJECT_ROOT))
    module = _load_prep_module()
    spec_counts, cpp_generated, floor_governed = _load_prep_tables(module)
    world_counts = {}
    for text in qa_texts.values():
        for world in WORLD_REFERENCE_RE.findall(text):
            world_file = QA_PROJECT_ROOT / world[len("res://"):]
            world_counts[world] = (
                _world_header_splat_count(world_file.read_bytes()) if world_file.is_file() else None
            )
    baseline = json.loads(QA_BASELINE.read_text(encoding="utf-8"))
    specs = {entry.relative_path: entry for entry in module.CANONICAL_SPECS}
    spec_positions = {}
    world_positions = {}
    for roles in _qa_route_pairs(qa_texts).values():
        for members in roles.values():
            for _scene, fixtures in members:
                for fixture in fixtures:
                    if fixture.endswith(".ply") and _res_to_repo(fixture) in specs:
                        spec_positions[_res_to_repo(fixture)] = _spec_positions(
                            module, specs[_res_to_repo(fixture)]
                        )
                    elif fixture.endswith(".gsplatworld"):
                        world_file = QA_PROJECT_ROOT / fixture[len("res://"):]
                        world_positions[fixture] = (
                            _world_splat_positions(world_file.read_bytes()) if world_file.is_file() else None
                        )
    return (
        qa_texts, spec_counts, cpp_generated, floor_governed, world_counts, baseline,
        spec_positions, world_positions, module,
    )


class QaCorpusIsPinnedTest(unittest.TestCase):
    """The QA suite's inputs cannot be changed by which producer ran prep."""

    @classmethod
    def setUpClass(cls):
        cls.inputs = _real_qa_corpus_inputs()

    def _failures(self, **overrides):
        (qa_texts, spec_counts, cpp_generated, floor_governed, world_counts, baseline,
         spec_positions, world_positions, _module) = self.inputs
        arguments = {
            "qa_texts": dict(qa_texts),
            "spec_counts": dict(spec_counts),
            "cpp_generated": set(cpp_generated),
            "floor_governed": set(floor_governed),
            "world_counts": dict(world_counts),
            "baseline_payload": json.loads(json.dumps(baseline)),
            "spec_positions": dict(spec_positions),
            "world_positions": dict(world_positions),
        }
        arguments.update(overrides)
        return _qa_corpus_failures(**arguments)

    def _instance_scene(self):
        pairs = _qa_route_pairs(self.inputs[0])
        [(scene, [fixture])] = pairs["visual_diff"]["candidate"]
        return scene, fixture

    def test_the_committed_qa_corpus_is_pinned(self):
        self.assertEqual(self._failures(), [])

    def test_the_route_pairs_and_their_fixtures_are_really_read(self):
        """Vacuity guard: an empty derivation would make every check above pass."""
        qa_texts, spec_counts, _cpp, _floors, world_counts, _baseline, spec_positions, world_positions, _m = self.inputs
        pairs = _qa_route_pairs(qa_texts)
        self.assertGreaterEqual(len(pairs), 2, pairs)
        self.assertTrue(all(sorted(roles) == ["candidate", "reference"] for roles in pairs.values()), pairs)
        _scene, fixture = self._instance_scene()
        self.assertTrue(fixture.endswith(".ply"), fixture)
        self.assertIn(_res_to_repo(fixture), spec_counts)
        self.assertTrue(world_counts, "no world fixture header was read")
        self.assertTrue(all(isinstance(count, int) and count > 0 for count in world_counts.values()), world_counts)

    def test_a_qa_scene_loading_the_benchmark_fixture_fails(self):
        """The defect this pins: the QA pair back on test_splats.ply."""
        scene, fixture = self._instance_scene()
        qa_texts = dict(self.inputs[0])
        qa_texts[scene] = qa_texts[scene].replace(fixture, "res://tests/fixtures/test_splats.ply")
        failures = self._failures(qa_texts=qa_texts)
        self.assertTrue(any("floor-governed" in failure for failure in failures), failures)
        self.assertTrue(any("C++ producer" in failure for failure in failures), failures)

    def test_a_uid_on_a_generated_fixture_reference_fails(self):
        scene, fixture = self._instance_scene()
        qa_texts = dict(self.inputs[0])
        qa_texts[scene] = qa_texts[scene].replace(
            f'path="{fixture}"', f'uid="uid://dufbqibv4cxau" path="{fixture}"'
        )
        failures = self._failures(qa_texts=qa_texts)
        self.assertTrue(any("resolves a uid before the path" in failure for failure in failures), failures)

    def test_a_qa_fixture_the_cpp_producer_writes_fails(self):
        _scene, fixture = self._instance_scene()
        failures = self._failures(cpp_generated=set(self.inputs[2]) | {Path(fixture).name})
        self.assertTrue(any("C++ producer" in failure for failure in failures), failures)

    def test_a_resized_qa_ply_spec_fails_the_pair(self):
        _scene, fixture = self._instance_scene()
        spec_counts = dict(self.inputs[1])
        spec_counts[_res_to_repo(fixture)] = 10000
        failures = self._failures(spec_counts=spec_counts)
        self.assertTrue(any("different sizes" in failure for failure in failures), failures)

    def test_a_rebaked_world_of_another_size_fails_the_pair(self):
        world_counts = {world: count + 1 for world, count in self.inputs[4].items()}
        failures = self._failures(world_counts=world_counts)
        self.assertTrue(any("different sizes" in failure for failure in failures), failures)

    def test_a_baseline_measured_at_another_size_fails(self):
        scene, _fixture = self._instance_scene()
        baseline = json.loads(json.dumps(self.inputs[5]))
        for entry in baseline["results"]:
            if entry.get("scene") == scene:
                entry["metrics"]["source_splat_count"] = 10000
        failures = self._failures(baseline_payload=baseline)
        self.assertTrue(any("committed baseline records" in failure for failure in failures), failures)

    def test_every_script_a_qa_scene_attaches_is_scanned(self):
        """#991 review: the scene scripts under scenes/qa were outside the old glob."""
        qa_texts = self.inputs[0]
        attached = set()
        for scene, text in qa_texts.items():
            if not scene.startswith("res://scenes/qa/") or not scene.endswith(".tscn"):
                continue
            for match in EXT_RESOURCE_RE.findall(text):
                attributes = dict(ATTRIBUTE_RE.findall(match))
                if attributes.get("type") == "Script":
                    attached.add(attributes["path"])
        self.assertTrue(attached, "no QA scene attaches a script; the derivation read nothing")
        self.assertTrue(
            any(path.startswith("res://scenes/qa/") for path in attached),
            "no scene-local QA script found; the case the review named is not exercised",
        )
        self.assertEqual(sorted(attached - set(qa_texts)), [])
        # Transitive: base classes reached only through `extends` are scanned too.
        self.assertIn("res://scripts/qa_test_base.gd", qa_texts)

    def test_a_ply_loaded_two_references_deep_is_found(self):
        """The closure itself, on a project it did not grow up with."""
        with tempfile.TemporaryDirectory() as tmp:
            project = Path(tmp)
            (project / "scenes" / "qa").mkdir(parents=True)
            (project / "scripts").mkdir()
            (project / "scenes" / "qa" / "qa_probe.tscn").write_text(
                '[ext_resource type="Script" path="res://scenes/qa/qa_probe.gd" id="1"]\n',
                encoding="utf-8",
            )
            (project / "scenes" / "qa" / "qa_probe.gd").write_text(
                'extends "res://scripts/qa_probe_base.gd"\n', encoding="utf-8"
            )
            (project / "scripts" / "qa_probe_base.gd").write_text(
                'var fixture = preload("res://tests/fixtures/test_splats.ply")\n', encoding="utf-8"
            )
            (project / "scripts" / "qa_test_runner.gd").write_text("extends SceneTree\n", encoding="utf-8")
            closure = _qa_reference_closure(project, _qa_closure_roots(project))
        self.assertIn("res://scripts/qa_probe_base.gd", closure)
        failures = self._failures(qa_texts={**self.inputs[0], **closure})
        self.assertTrue(
            any("qa_probe_base.gd loads res://tests/fixtures/test_splats.ply" in f for f in failures),
            failures,
        )

    def test_a_scene_script_loading_the_benchmark_fixture_fails(self):
        qa_texts = dict(self.inputs[0])
        scene_script = "res://scenes/qa/qa_scale_validation.gd"
        self.assertIn(scene_script, qa_texts)
        qa_texts[scene_script] += '\nvar extra = load("res://tests/fixtures/test_splats.ply")\n'
        failures = self._failures(qa_texts=qa_texts)
        self.assertTrue(any("floor-governed" in failure for failure in failures), failures)

    def test_a_ply_path_built_at_run_time_fails_closed(self):
        qa_texts = dict(self.inputs[0])
        scene_script = "res://scenes/qa/qa_scale_validation.gd"
        qa_texts[scene_script] += '\nvar extra = load("res://tests/fixtures/%s.ply" % name)\n'
        failures = self._failures(qa_texts=qa_texts)
        self.assertTrue(any("cannot resolve to a literal" in failure for failure in failures), failures)
        # Discrimination: a comment naming a PLY is not a load.
        commented = dict(self.inputs[0])
        commented[scene_script] += "\n## qa_splats_1024.ply is the QA corpus\n"
        self.assertEqual(self._failures(qa_texts=commented), [])

    def test_a_load_whose_target_is_not_a_literal_fails_closed(self):
        """#991 review: the extension assembled at run time never contains `.ply`."""
        scene_script = "res://scenes/qa/qa_scale_validation.gd"
        cases = {
            "concatenated extension": 'var extra = load("res://tests/fixtures/test_splats." + "ply")',
            "variable": 'var extra = load(fixture_path)',
            "asset method": 'var ok = asset.load_from_file(path)',
            "ResourceLoader": 'var extra = ResourceLoader.load(base + name)',
            "call spanning lines": 'var extra = load(\n\t"res://tests/fixtures/qa_splats_1024.ply")',
        }
        for label, code in cases.items():
            with self.subTest(case=label):
                qa_texts = dict(self.inputs[0])
                qa_texts[scene_script] += "\n" + code + "\n"
                failures = self._failures(qa_texts=qa_texts)
                self.assertTrue(any(scene_script in f and "cannot" in f for f in failures), failures)

        with self.subTest(case="a literal QA fixture load is accepted"):
            qa_texts = dict(self.inputs[0])
            qa_texts[scene_script] += '\nvar extra = preload("res://tests/fixtures/qa_splats_1024.ply")\n'
            self.assertEqual(self._failures(qa_texts=qa_texts), [])

    def test_the_non_literal_load_policy_is_exact_and_not_stale(self):
        runner = "res://scripts/qa_test_runner.gd"
        with self.subTest(case="an edited policy call leaves the list"):
            qa_texts = dict(self.inputs[0])
            self.assertIn("load(scene_path)", qa_texts[runner])
            qa_texts[runner] = qa_texts[runner].replace("load(scene_path)", "load(scene_path + suffix)")
            failures = self._failures(qa_texts=qa_texts)
            self.assertTrue(any("load(scene_path + suffix)" in f for f in failures), failures)
            self.assertTrue(any("stale entry" in f for f in failures), failures)

        with self.subTest(case="every entry names a call that exists"):
            for (source, call), reason in QA_NON_LITERAL_LOADS.items():
                self.assertIn(call, self.inputs[0].get(source, ""), (source, call))
                self.assertTrue(reason)

    def test_a_deleted_baseline_count_field_fails(self):
        """#991 review: the counts must be REQUIRED, or deleting them disables the check."""
        pairs = _qa_route_pairs(self.inputs[0])
        [(candidate, _)] = pairs["visual_diff"]["candidate"]
        [(reference, _)] = pairs["visual_diff"]["reference"]
        cases = {
            "candidate source count": (candidate, "source_splat_count", "does not record source_splat_count"),
            "candidate reference count": (
                candidate, "reference_source_splat_count", "does not record reference_source_splat_count"
            ),
            "reference source count": (reference, "source_splat_count", "does not record source_splat_count"),
        }
        for label, (scene, key, expected) in cases.items():
            with self.subTest(case=label):
                baseline = json.loads(json.dumps(self.inputs[5]))
                for entry in baseline["results"]:
                    if entry.get("scene") == scene:
                        del entry["metrics"][key]
                failures = self._failures(baseline_payload=baseline)
                self.assertTrue(any(scene in f and expected in f for f in failures), failures)

        with self.subTest(case="whole entry removed"):
            baseline = json.loads(json.dumps(self.inputs[5]))
            baseline["results"] = [e for e in baseline["results"] if e.get("scene") != candidate]
            failures = self._failures(baseline_payload=baseline)
            self.assertTrue(any("has no entry in the committed baseline" in f for f in failures), failures)

        with self.subTest(case="quarantined pair scene is exempt"):
            baseline = json.loads(json.dumps(self.inputs[5]))
            baseline["results"] = [e for e in baseline["results"] if e.get("scene") != candidate]
            baseline.setdefault("quarantined", {})[candidate] = "test"
            failures = self._failures(baseline_payload=baseline)
            self.assertFalse(any(candidate in f for f in failures), failures)

    def test_the_pair_content_is_really_compared(self):
        """Vacuity guard for the content check: both sides read, and they agree exactly."""
        _t, _c, _cpp, _f, _w, _b, spec_positions, world_positions, _m = self.inputs
        self.assertTrue(spec_positions, "no QA PLY spec was generated for comparison")
        self.assertTrue(world_positions, "no world bake was read for comparison")
        self.assertTrue(all(v for v in world_positions.values()), world_positions.keys())
        [generated] = list(spec_positions.values())
        [stored] = list(world_positions.values())
        self.assertEqual(len(generated), len(stored))
        self.assertLessEqual(
            max(abs(a - b) for g, s in zip(generated, stored) for a, b in zip(g, s)), POSITION_TOLERANCE
        )

    def test_the_bake_holds_what_the_importer_stores(self):
        """The two routes can only agree when both fixtures carry the same shading data (#1864).

        The importer tags the colours as linear and stores a zero normal for a PLY without
        normals. A bake from the raw .ply file stores the normal (0, 0, 1) instead, and an old
        bake has untagged colours. Each one is lit differently from the node scene: positions
        and counts, all this class compared before, stay equal while the pictures do not.
        """
        copies = [
            (QA_PROJECT_ROOT / world[len("res://"):]).read_bytes() for world in self.inputs[7]
        ]
        self.assertTrue(copies, "no world bake was read")
        for data in copies:
            _magic, _version, _flags, count = struct.unpack_from("<IIII", data, 0)
            offset = struct.unpack_from("<Q", data, WORLD_GAUSSIAN_OFFSET_FIELD)[0]
            for index in range(count):
                splat = offset + index * GAUSSIAN_STRUCT_BYTES
                normal = struct.unpack_from("<3f", data, splat + GAUSSIAN_NORMAL_OFFSET)
                [render_meta] = struct.unpack_from("<I", data, splat + GAUSSIAN_RENDER_META_OFFSET)
                self.assertEqual((normal, render_meta & 1), ((0.0, 0.0, 0.0), 1), f"splat {index}")
            self.assertEqual(data, (ROOT / "tests" / "fixtures" / "test_splats.gsplatworld").read_bytes())

    def test_a_qa_spec_that_generates_other_splats_than_the_bake_fails(self):
        """#991 review: same count, different seed/pattern/scale, must not stay green."""
        import dataclasses

        module = self.inputs[8]
        [(path, _positions)] = list(self.inputs[6].items())
        spec = next(entry for entry in module.CANONICAL_SPECS if entry.relative_path == path)
        for field, value in (("seed", spec.seed + 1), ("pattern", "cube"), ("scale", spec.scale * 1.01)):
            with self.subTest(changed=field):
                changed = dataclasses.replace(spec, **{field: value})
                failures = self._failures(spec_positions={path: _spec_positions(module, changed)})
                self.assertTrue(any("generates different splats" in f for f in failures), failures)

    def test_an_unreadable_bake_fails_closed(self):
        world_positions = {world: None for world in self.inputs[7]}
        failures = self._failures(world_positions=world_positions)
        self.assertTrue(any("could not both be read" in f for f in failures), failures)

    def test_the_bake_is_read_at_the_savers_layout(self):
        header = bytearray(WORLD_HEADER_BYTES)
        struct.pack_into("<IIII", header, 0, WORLD_MAGIC, 1, 4, 2)
        struct.pack_into("<Q", header, WORLD_GAUSSIAN_OFFSET_FIELD, WORLD_HEADER_BYTES)
        body = bytearray(2 * GAUSSIAN_STRUCT_BYTES)
        struct.pack_into("<3f", body, 0, 3.0, 2.0, 1.0)
        struct.pack_into("<3f", body, GAUSSIAN_STRUCT_BYTES, -1.0, 0.5, 4.0)
        data = bytes(header + body)
        self.assertEqual(_world_splat_positions(data), [(-1.0, 0.5, 4.0), (3.0, 2.0, 1.0)])
        compressed = bytearray(data)
        struct.pack_into("<I", compressed, 8, 4 | WORLD_FLAG_COMPRESSED)
        self.assertIsNone(_world_splat_positions(bytes(compressed)))
        self.assertIsNone(_world_splat_positions(data[:-1]))

    def test_a_route_scene_behind_a_wrapper_script_is_still_checked(self):
        """#991 review: pairing follows the attached script's extends chain."""
        scene, _fixture = self._instance_scene()
        qa_texts = dict(self.inputs[0])
        for form, wrapper_text, extra in (
            ("res:// path", 'extends "res://scripts/qa_route_capture_base.gd"\n', {}),
            (
                "class_name",
                "extends QaRouteWrapperBase\n",
                {ROUTE_CAPTURE_SCRIPT: "class_name QaRouteWrapperBase\n" + qa_texts[ROUTE_CAPTURE_SCRIPT]},
            ),
        ):
            with self.subTest(extends=form):
                texts = dict(qa_texts)
                texts.update(extra)
                texts["res://scripts/qa_route_wrapper.gd"] = wrapper_text
                texts[scene] = texts[scene].replace(
                    f'path="{ROUTE_CAPTURE_SCRIPT}"', 'path="res://scripts/qa_route_wrapper.gd"'
                )
                self.assertNotIn(ROUTE_CAPTURE_SCRIPT, texts[scene])
                pairs = _qa_route_pairs(texts)
                self.assertIn(scene, [s for [(s, _f)] in pairs["visual_diff"].values()])
                baseline = json.loads(json.dumps(self.inputs[5]))
                for entry in baseline["results"]:
                    if entry.get("scene") == scene:
                        entry["metrics"]["source_splat_count"] = 999
                failures = self._failures(qa_texts=texts, baseline_payload=baseline)
                self.assertTrue(any(scene in f and "999" in f for f in failures), failures)

    def test_route_properties_without_the_route_script_fail_closed(self):
        scene, _fixture = self._instance_scene()
        qa_texts = dict(self.inputs[0])
        qa_texts["res://scripts/qa_unrelated.gd"] = "extends Node3D\n"
        qa_texts[scene] = qa_texts[scene].replace(
            f'path="{ROUTE_CAPTURE_SCRIPT}"', 'path="res://scripts/qa_unrelated.gd"'
        )
        failures = self._failures(qa_texts=qa_texts)
        self.assertTrue(any(scene in f and "does not resolve" in f for f in failures), failures)

    def test_a_class_reached_only_by_name_is_scanned(self):
        """A global class needs no res:// string to be used, so the closure follows names."""
        with tempfile.TemporaryDirectory() as tmp:
            project = Path(tmp)
            (project / "scenes" / "qa").mkdir(parents=True)
            (project / "scripts").mkdir()
            (project / "scenes" / "qa" / "qa_probe.tscn").write_text(
                '[ext_resource type="Script" path="res://scenes/qa/qa_probe.gd" id="1"]\n',
                encoding="utf-8",
            )
            (project / "scenes" / "qa" / "qa_probe.gd").write_text("extends QaProbeHelper\n", encoding="utf-8")
            (project / "scripts" / "helper_anywhere.gd").write_text(
                'class_name QaProbeHelper\nvar f = preload("res://tests/fixtures/test_splats.ply")\n',
                encoding="utf-8",
            )
            (project / "scripts" / "qa_test_runner.gd").write_text("extends SceneTree\n", encoding="utf-8")
            closure = _qa_reference_closure(project, _qa_closure_roots(project))
        self.assertIn("res://scripts/helper_anywhere.gd", closure)

    def test_a_comment_or_message_naming_a_ply_is_not_a_load(self):
        """#991 review: documentation and diagnostics must not fail the guard."""
        scene_script = "res://scenes/qa/qa_scale_validation.gd"
        qa_texts = dict(self.inputs[0])
        qa_texts[scene_script] += (
            "\n# Never load res://tests/fixtures/test_splats.ply here.\n"
            'func _report():\n\tpush_error("expected qa_splats_1024.ply, not res://tests/fixtures/test_splats.ply")\n'
        )
        self.assertEqual(self._failures(qa_texts=qa_texts), [])
        # Discrimination: the same path in a literal load is a load.
        qa_texts[scene_script] += 'var bad = load("res://tests/fixtures/test_splats.ply")\n'
        failures = self._failures(qa_texts=qa_texts)
        self.assertTrue(any("floor-governed" in f for f in failures), failures)

    def test_the_world_header_is_read_at_the_loaders_offsets(self):
        header = struct.pack("<IIII", WORLD_MAGIC, 1, 4, 1024)
        self.assertEqual(_world_header_splat_count(header), 1024)
        self.assertIsNone(_world_header_splat_count(struct.pack("<IIII", 0xDEADBEEF, 1, 4, 1024)))
        self.assertIsNone(_world_header_splat_count(header[:12]))


_GHA_EXPRESSION_RE = re.compile(r"\$\{\{\s*(.*?)\s*\}\}")


def _usable_bash() -> str | None:
    """A POSIX bash that reads a script from stdin, or None.

    On Windows, `bash` on PATH can be the WSL launcher in System32, which does
    not run against this checkout; prefer the bash that ships with Git.
    """
    import os
    import shutil

    candidates = []
    if os.name == "nt":
        git = shutil.which("git")
        if git:
            git_root = Path(git).resolve().parent.parent
            candidates += [git_root / "bin" / "bash.exe", git_root / "usr" / "bin" / "bash.exe"]
    found = shutil.which("bash")
    if found and "system32" not in found.lower():
        candidates.append(Path(found))
    for candidate in candidates:
        if Path(candidate).is_file():
            return str(candidate)
    return None


class HarnessVisualBaselineModeTest(unittest.TestCase):
    """#1553: no unattended event may run the GPU harness in baseline UPDATE mode.

    The GPU harness compares its PNGs against the committed references in
    `tests/visual_baselines/` only in `compare` mode. `update` recaptures them
    instead, so a run in update mode cannot see an image regression. The nightly
    used to resolve `update` on `schedule`, so the one run with every path filter
    off never compared the harness PNGs at all.

    The property, asserted by EXECUTING the workflow's own mode-resolution
    script for every event the workflow is triggered by (derived from `on:`,
    not listed by hand): only a manual `workflow_dispatch` with
    `baseline_mode=update` resolves to `update`. A second test proves the
    resolved mode is the only route to the harness's GS_VISUAL_BASELINE_MODE,
    so the resolution cannot be bypassed by a job env or a CLI flag.

    Limits: this does not prove the changes job sets run_harness on schedule
    (that is JavaScript); a skipped harness is reported by the separate
    "Report skipped GPU harness" step, never as a compare pass.
    """

    WORKFLOW = ROOT / ".github" / "workflows" / "baseline_qa.yml"

    @classmethod
    def setUpClass(cls):
        import yaml

        cls.workflow = yaml.safe_load(cls.WORKFLOW.read_text(encoding="utf-8"))
        cls.job = cls.workflow["jobs"]["gpu-tests"]
        cls.steps = cls.job["steps"]

    def _step(self, step_id):
        matches = [s for s in self.steps if s.get("id") == step_id]
        self.assertEqual(len(matches), 1, f"expected exactly one step with id {step_id!r}")
        return matches[0]

    def _resolve(self, event, baseline_mode_input):
        script = self._step("baseline_mode")["run"]
        values = {"github.event_name": event, "inputs.baseline_mode": baseline_mode_input}

        def substitute(match):
            expression = match.group(1)
            if expression not in values:
                self.fail(f"mode resolution reads an expression this test cannot model: {expression!r}")
            return values[expression]

        bash = _usable_bash()
        if bash is None:
            self.fail("no usable bash found; the mode-resolution script cannot be executed")
        import subprocess

        with tempfile.TemporaryDirectory() as temporary:
            output = Path(temporary) / "github_output"
            output.write_text("", encoding="utf-8")
            rendered = f"set -eu\nGITHUB_OUTPUT='{output.as_posix()}'\n" + _GHA_EXPRESSION_RE.sub(substitute, script)
            proc = subprocess.run([bash, "-s"], input=rendered, capture_output=True, text=True, timeout=60)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            lines = output.read_text(encoding="utf-8").splitlines()
        outputs = dict(line.split("=", 1) for line in lines if "=" in line)
        self.assertIn(outputs.get("mode"), ("compare", "update"), proc.stdout)
        return outputs["mode"], outputs.get("reason", "")

    def test_only_a_manual_update_dispatch_resolves_update(self):
        triggers = self.workflow.get("on", self.workflow.get(True))
        self.assertIn("schedule", triggers, "the nightly trigger this test exists for is gone")
        dispatch_choices = triggers["workflow_dispatch"]["inputs"]["baseline_mode"]["options"]
        self.assertEqual(set(dispatch_choices), {"compare", "update"})
        cases = []
        for event in triggers:
            inputs = dispatch_choices if event == "workflow_dispatch" else [""]
            cases += [(event, value) for value in inputs]
        for event, value in cases:
            with self.subTest(event=event, baseline_mode=value):
                mode, reason = self._resolve(event, value)
                manual_update = event == "workflow_dispatch" and value == "update"
                self.assertEqual(mode, "update" if manual_update else "compare",
                                 f"{event} resolves the GPU harness to {mode} ({reason})")

    def test_the_resolved_mode_is_the_only_route_to_the_harness(self):
        harness = self._step("harness")
        self.assertEqual(
            harness.get("env", {}).get("GS_VISUAL_BASELINE_MODE"), "${{ steps.baseline_mode.outputs.mode }}"
        )
        self.assertNotIn("--baseline-mode", harness["run"])
        self.assertNotIn("continue-on-error", harness, "a compare failure must fail the job")
        self.assertNotIn("event_name", harness.get("if", ""), "the harness must not be gated on the event")
        for scope, env in (("workflow", self.workflow.get("env", {})), ("job", self.job.get("env", {}))):
            self.assertNotIn("GS_VISUAL_BASELINE_MODE", env or {}, f"{scope}-level env overrides the mode")
        for step in self.steps:
            if step is harness:
                continue
            text = repr(step.get("env", {})) + str(step.get("run", ""))
            self.assertNotIn("GS_VISUAL_BASELINE_MODE", text, f"step {step.get('name')!r} touches the mode")

    def test_a_scheduled_run_is_not_handed_the_recapture_token(self):
        checkout = next(s for s in self.steps if "actions/checkout" in s.get("uses", ""))
        token = checkout["with"]["token"]
        self.assertNotIn("schedule", token)
        self.assertIn("inputs.baseline_mode == 'update'", token)


class BaselineQaJobScopeTests(unittest.TestCase):
    """The doctest lanes run once per commit, on the hosted runner, and all of them do.

    The GPU job used to repeat every CPU-only lane inside the evidence collector. What
    must hold now that it does not: the hosted matrix covers every lane exactly once,
    nothing on the GPU job starts them, and the path filter that keeps hosted-only
    Python changes off the GPU runner never hides a file the GPU job executes.
    """

    WORKFLOW = ROOT / ".github" / "workflows" / "baseline_qa.yml"

    @classmethod
    def setUpClass(cls):
        import yaml

        cls.workflow = yaml.safe_load(cls.WORKFLOW.read_text(encoding="utf-8"))
        cls.jobs = cls.workflow["jobs"]
        spec = importlib.util.spec_from_file_location(
            "_run_module_tests_scope", ROOT / "tests" / "ci" / "run_module_tests.py"
        )
        cls.runner = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = cls.runner
        spec.loader.exec_module(cls.runner)

    def test_the_hosted_matrix_runs_every_lane_exactly_once(self):
        job = self.jobs["cpu-tests"]
        self.assertEqual(job["runs-on"], "ubuntu-latest")
        self.assertIs(job["strategy"]["fail-fast"], False)
        matrix = job["strategy"]["matrix"]
        self.assertEqual(set(matrix), {"lane_set"})
        self.assertEqual(len(matrix["lane_set"]), len(set(matrix["lane_set"])))
        self.assertEqual(set(matrix["lane_set"]), set(self.runner.LANE_SETS) - {"all"})
        runs = [(name, [], strict) for name, _inc, _exc, strict in self.runner.MODULE_TEST_FILTERS]
        selected = [run for lane_set in matrix["lane_set"] for run in self.runner._select_lane_set(runs, lane_set)]
        # sorted lists, not sets: a lane that ran twice or in no job would differ.
        self.assertEqual(sorted(selected), sorted(runs))
        for lane_set, lane in self.runner.SINGLE_LANE_SETS.items():
            self.assertEqual([run[0] for run in self.runner._select_lane_set(runs, lane_set)], [lane])
        steps = [s for s in job["steps"] if "run_module_tests.py" in str(s.get("run", ""))]
        self.assertEqual(len(steps), 1)
        self.assertIn('--lane-set "$LANE_SET"', steps[0]["run"])
        self.assertEqual(steps[0]["env"]["LANE_SET"], "${{ matrix.lane_set }}")
        self.assertNotIn("matrix.", steps[0]["if"], "one lane set would be skipped")
        self.assertNotIn("continue-on-error", steps[0])
        self.assertNotIn("continue-on-error", job)

    def test_a_vanished_slow_lane_is_an_error_not_an_empty_job(self):
        runs = [(name, [], strict) for name, _inc, _exc, strict in self.runner.MODULE_TEST_FILTERS]
        for lane in self.runner.SINGLE_LANE_SETS.values():
            without = [run for run in runs if run[0] != lane]
            for lane_set in set(self.runner.LANE_SETS) - {"all"}:
                with self.subTest(lane=lane, lane_set=lane_set), self.assertRaises(ValueError):
                    self.runner._select_lane_set(without, lane_set)

    def test_only_the_rest_job_skips_nothing_but_slow_lanes(self):
        """A step limited to one lane set must run in `rest`, or no job runs it."""
        for step in self.jobs["cpu-tests"]["steps"]:
            condition = str(step.get("if", ""))
            if "matrix." in condition:
                with self.subTest(step=step["name"]):
                    self.assertIn("matrix.lane_set == 'rest'", condition)
        checkout = self.jobs["cpu-tests"]["steps"][0]["with"]["fetch-depth"]
        self.assertEqual(
            checkout,
            "${{ (github.event_name == 'pull_request' || github.event_name == 'merge_group') && '1' || '0' }}",
            "the nightly guard phase compares with the history",
        )

    def _decide(self, event, files, *, api_error=False, draft=False, payload_draft=None,
                action="synchronize", pr_error=False):
        """Run the `changes` job's own JavaScript against a stubbed GitHub API.

        `draft` is what the API says now, `payload_draft` what the event said (default: the same).
        """
        step = next(s for s in self.jobs["changes"]["steps"] if s.get("id") == "decide")
        live = {"number": 1, "labels": []}
        if draft != "absent":
            live["draft"] = draft
        pull_request = dict(live) if payload_draft is None else dict(live, draft=payload_draft)
        harness = (
            "const outputs = {}, summary = [];\n"
            "const core = {info(){}, warning(){}, setOutput(k, v){outputs[k] = v;},\n"
            "  summary: {addHeading(){return this;}, addList(items){summary.push(...items); return this;}, async write(){}}};\n"
            f"const files = {json.dumps(files)}, apiError = {json.dumps(api_error)};\n"
            f"const live = {json.dumps(live)}, prError = {json.dumps(pr_error)};\n"
            "const github = {rest: {pulls: {listFiles: 0, async get({pull_number}){\n"
            "    if (prError || pull_number !== 1) throw new Error('stub'); return {data: live}; }}, repos: {async compareCommitsWithBasehead(){\n"
            "    if (apiError) throw new Error('stub'); return {data: {files}}; }}},\n"
            "  async paginate(){ if (apiError) throw new Error('stub'); return files; }};\n"
            f"const context = {{eventName: {json.dumps(event)}, repo: {{owner: 'o', repo: 'r'}},\n"
            f"  payload: {{action: {json.dumps(action)}, pull_request: {json.dumps(pull_request)}, merge_group: {{head_ref: ''}}, inputs: {{}}}}}};\n"
            "(async () => {\n" + step["with"]["script"] + "\n})().then(() => console.log(JSON.stringify({outputs, summary})));\n"
        )
        import subprocess

        proc = subprocess.run([shutil.which("node"), "-"], input=harness, capture_output=True, text=True, timeout=60)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        result = json.loads(proc.stdout)
        self.reason, self.summary = result["outputs"].pop("reason"), result["summary"]
        return {key: value == "true" for key, value in result["outputs"].items()}

    @unittest.skipUnless(shutil.which("node"), "executing the changes job's script requires node")
    def test_path_filter_decisions(self):
        def pr(*names):
            out = self._decide("pull_request", [{"filename": name} for name in names])
            return out["run_code"], out["run_gpu"]

        self.assertEqual(pr("docs/reference/build-test-ci.md", ".agentic/policy.json"), (False, False))
        for hosted_only in (
            "tests/ci/test_check_test_lane_coverage.py",
            "tests/ci/check_unchecked_resize.py",
            "tests/ci/run_module_tests.py",
            "tests/agentic/test_condense_output.py",
        ):
            with self.subTest(hosted_only):
                self.assertEqual(pr(hosted_only), (True, False))
        for gpu in (
            "tests/ci/run_gpu_harness.py",
            "tests/ci/collect_production_evidence.ps1",
            "tests/ci/test_gpu_sorting_ci.gd",
            "tests/runtime/test_world_streaming_gate.gd",
            "tests/examples/godot/test_project/scenes/qa/qa_basic.tscn",
            "modules/gaussian_splatting/tests/test_hlod_plan_reads.h",
            "modules/gaussian_splatting/renderer/tile_renderer.cpp",
            ".github/workflows/baseline_qa.yml",
        ):
            with self.subTest(gpu):
                self.assertEqual(pr(gpu, "tests/ci/run_module_tests.py"), (True, True))
        for event, kwargs in (("schedule", {}), ("pull_request", {"api_error": True})):
            with self.subTest(event=event, **kwargs):
                self.assertTrue(all(self._decide(event, [], **kwargs).values()), "must fail open")

    @unittest.skipUnless(shutil.which("node"), "executing the changes job's script requires node")
    def test_a_draft_pr_starts_no_gpu_job_and_says_so(self):
        renderer = [{"filename": "modules/gaussian_splatting/renderer/tile_renderer.cpp"}]
        self.assertEqual(
            self._decide("pull_request", renderer, draft=True),
            {"run_code": True, "run_gpu": False, "run_harness": False, "run_evidence": False,
             "run_streaming_heavy": False},
        )
        self.assertIn("GPU CI: not run, draft PR", self.summary)
        self.assertIn("draft-pr-no-gpu", self.reason)
        # A failed file list does not hide the draft state.
        self.assertFalse(self._decide("pull_request", [], draft=True, api_error=True)["run_gpu"])
        # Counter-check: the same diff runs everything unless the event says draft: true.
        for draft in (False, None, "absent"):
            with self.subTest(draft=draft):
                self.assertTrue(all(self._decide("pull_request", renderer, draft=draft).values()))
                self.assertIn("GPU CI: runs", self.summary)
        # Other events never look at a draft flag.
        for event in ("schedule", "workflow_dispatch", "merge_group"):
            with self.subTest(event=event):
                self.assertTrue(self._decide(event, renderer, draft=True)["run_gpu"])
                self.assertIn("GPU CI: runs", self.summary)
        self.assertTrue(all(self._decide("schedule", [], draft=True).values()))
        self.assertFalse(self._decide("pull_request", [{"filename": "docs/index.md"}])["run_gpu"])
        self.assertIn("GPU CI: not run, no change that it executes", self.summary)

    @unittest.skipUnless(shutil.which("node"), "executing the changes job's script requires node")
    def test_the_live_draft_state_decides_not_the_event_payload(self):
        """Run 51287104988: a push and ready_for_review came seconds apart. The push's run
        cancelled the ready run and skipped the GPU job, because its payload said draft."""
        renderer = [{"filename": "modules/gaussian_splatting/renderer/tile_renderer.cpp"}]

        def gpu(**kwargs):
            return self._decide("pull_request", renderer, **kwargs)["run_gpu"]

        self.assertTrue(gpu(action="synchronize", payload_draft=True, draft=False))
        self.assertIn("GPU CI: runs", self.summary)
        self.assertNotIn("draft", self.reason)
        # The other order: converted to draft after the push was made.
        self.assertFalse(gpu(action="synchronize", payload_draft=False, draft=True))
        # Not knowing runs the job, whatever the payload says.
        self.assertTrue(gpu(action="synchronize", payload_draft=True, draft=True, pr_error=True))
        # "Ready for review" itself never skips, not even on an API answer that lags behind.
        self.assertTrue(gpu(action="ready_for_review", payload_draft=False, draft=True))
        for action in ("opened", "synchronize", "reopened"):
            with self.subTest(action=action):
                self.assertFalse(gpu(action=action, draft=True))

    def test_the_later_run_of_a_pr_is_the_one_that_survives(self):
        """The live read is only safe if a newer run cancels an older one, for every action."""
        concurrency = self.workflow["concurrency"]
        self.assertTrue(concurrency["group"].startswith("baseline-qa-${{ github.event.pull_request.number ||"))
        self.assertNotIn("action", concurrency["group"])
        self.assertIn("github.event_name == 'pull_request'", concurrency["cancel-in-progress"])
        self.assertNotIn("action", concurrency["cancel-in-progress"])
        self.assertNotIn("if", self.jobs["changes"])

    def test_marking_a_pr_ready_starts_the_full_run(self):
        triggers = self.workflow.get("on", self.workflow.get(True))
        self.assertEqual(set(triggers["pull_request"]["types"]),
                         {"opened", "synchronize", "reopened", "ready_for_review"})
        self.assertIsNone(re.search(r"\bdraft\b", self.jobs["gpu-tests"]["if"]),
                          "the decision belongs in the changes job, where it is reported")

    @unittest.skipUnless(shutil.which("node"), "executing the changes job's script requires node")
    def test_gpu_interfaces_request_production_evidence(self):
        # #1017: the whole module already ran the GPU harness. Production evidence
        # has its own switch, including for a rename out of the watched directory.
        prefix = "modules/gaussian_splatting/interfaces/"
        for event in ("pull_request", "merge_group"):
            for change in (
                {"filename": prefix + "gpu_sorting_pipeline.cpp"},
                {"filename": "docs/moved.md", "previous_filename": prefix + "nested/compositor.h"},
            ):
                with self.subTest(event=event, change=change):
                    flags = self._decide(event, [change])
                    self.assertTrue(flags["run_gpu"])
                    self.assertIs(flags.get("run_evidence"), True)
            # Removing the assignment leaves runEvidence at its initial true.
            other = self._decide(event, [{"filename": "modules/gaussian_splatting/interfaces_extra/x.cpp"}])
            self.assertTrue(other["run_gpu"])
            self.assertIs(other.get("run_evidence"), False)

    def test_production_evidence_decision_reaches_the_collector(self):
        # A correct decision in the JavaScript alone cannot start the collector.
        self.assertEqual(self.jobs["changes"]["outputs"].get("run_evidence"), "${{ steps.decide.outputs.run_evidence }}")
        job = self.jobs["gpu-tests"]
        evidence = [step for step in job["steps"] if step.get("id") == "evidence"]
        self.assertEqual(len(evidence), 1)
        self.assertEqual(
            " ".join(evidence[0].get("if", "").split()),
            "${{ always() && needs.changes.outputs.run_evidence == 'true' && steps.godot_binary.outcome == 'success' }}",
        )
        self.assertRegex(evidence[0].get("run", ""), r"(?m)^\s*\./tests/ci/collect_production_evidence\.ps1\b")

    def test_the_gpu_job_runs_no_hosted_only_script(self):
        """Every tests/ script the filter keeps off the GPU runner is unused there."""
        job = self.jobs["gpu-tests"]
        self.assertIn("needs.changes.outputs.run_gpu == 'true'", job["if"])
        commands = "\n".join(
            line for step in job["steps"] for line in str(step.get("run", "")).splitlines()
            if not line.strip().startswith("#")
        )
        self.assertIn("tests/ci/collect_production_evidence.ps1", commands)
        collector = "\n".join(
            line for line in (ROOT / "tests/ci/collect_production_evidence.ps1").read_text(encoding="utf-8").splitlines()
            if '"tests/' in line and not line.strip().startswith("#")
        )
        hosted_only = re.compile(r"tests/(?:agentic/|(?:ci|runtime)/(?:test_|check_)[^/\s\"]*\.py\b|ci/run_module_tests\.py)")
        self.assertEqual(hosted_only.findall(commands + "\n" + collector), [])


if __name__ == "__main__":
    unittest.main()
