#!/usr/bin/env python3
"""Pins the repaired doctest environment-skip detector in run_module_tests.py (#595).

Two things are pinned here, and the second matters as much as the first:

1. The CURRENT detector counts real doctest output — both the canonical
   `GS_ENV_SKIP:` token and the legacy `MESSAGE: Skip…` prose that #595
   deliberately leaves unconverted.
2. The BASELINE pattern, re-compiled inline below, finds **zero** matches in that
   same output. That is the regression this task exists to fix: the old pattern
   was line-anchored (`(?m)^\\s*Skipping…`), and doctest's ConsoleReporter always
   prefixes a message with `<file>(<line>): MESSAGE: ` via file_line_to_stream()
   (thirdparty/doctest/doctest.h:6051-6056, used by log_message at :6423-6437),
   so the marker can never start a line. The gate had therefore never fired once
   and every environment skip in every strict lane was scored as a pass.
   Asserting the old pattern's inertness is what stops it silently returning.

The exact-count assertions run against a VERBATIM CAPTURE of a real headless run
(`tests/ci/fixtures/doctest_env_skip_sample.txt`), not a hand-written sample. A
hand-written sample is precisely how the previous fixture
(`tests/ci/test_quarantine_manifest.py::_fail_output_with_skip`) certified a
line shape doctest has never emitted.
"""

from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import os
import re
import sys
import tempfile
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tests" / "ci" / "run_module_tests.py"
FIXTURE = ROOT / "tests" / "ci" / "fixtures" / "doctest_env_skip_sample.txt"

# The command that produces FIXTURE. Quoted in every failure message below so a
# missing fixture tells you how to regenerate it instead of tempting anyone to
# type one out by hand.
CAPTURE_COMMAND = (
    'bin/godot.windows.editor.dev.x86_64.console.exe --headless --test '
    '"--test-case=*Painterly*"'
)

# The number of environment-skip markers in FIXTURE, COUNTED BY HAND from the
# captured output and asserted as an exact integer (never "> 0"). None means the
# capture has not been taken yet, which fails closed below rather than passing
# vacuously.
#
# Counted by reading the capture: three `MESSAGE:` lines, one carrying the
# canonical token and two carrying legacy prose --
#   test_painterly_material.cpp(209):   MESSAGE: GS_ENV_SKIP: RenderingDevice unavailable
#   test_gaussian_splat_node.h(1725):   MESSAGE: Skipping test - renderer unavailable (headless mode)
#   test_renderer_pipeline.h(3841):     MESSAGE: Skipping test - Rendering server unavailable
# The same capture also holds two `WARNING: ... - skipping painterly ...` lines,
# which are deliberately NOT markers (see the known asymmetry in
# run_module_tests.py), and doctest's own summary reads
# `test cases: 9 | 9 passed | 0 failed` -- i.e. all three skips were scored as
# passes, which is the defect this slice removes.
EXPECTED_SKIP_MARKERS: int | None = 3
EXPECTED_TOKEN_MARKERS = 1
EXPECTED_PROSE_MARKERS = 2
# Present in the capture and deliberately excluded from the count.
EXPECTED_UNCOUNTED_WARN_LINES = 2

# The pattern as it stood at baseline e9ddb27c285. Re-compiled here rather than
# imported, so that removing it from run_module_tests.py cannot make this
# assertion disappear with it.
BASELINE_SKIP_MARKER_RE = re.compile(r"(?m)^\s*(?:Skipping(?: test)?\s*-\s+.+)$")


def _load_harness():
    spec = importlib.util.spec_from_file_location("run_module_tests", SCRIPT)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


harness = _load_harness()

SUMMARY = (
    "[doctest] test cases: 9 | 9 passed | 0 failed | 0 skipped\n"
    "[doctest] assertions: 42 | 42 passed | 0 failed\n"
    "[doctest] Status: SUCCESS!\n"
)


def _markers(text: str) -> int:
    return len(harness.DOCTEST_SKIP_MARKER_RE.findall(text))


class IsolatedTestCase(unittest.TestCase):
    """Base class that neutralises every ambient variable a result depends on.

    A suite whose outcome depends on the environment it runs in cannot be
    evidence about CI -- the same reason a local run said nothing about the
    enforcement branch. This bit twice: first GITHUB_EVENT_NAME, then the BASE
    variables, and the second time the workflow itself exported GS_CI_BASE_REF,
    so this self-test ran inside --guard-only, read the ambient base, failed,
    and re-blocked the merge queue the export existed to unblock.

    The list is DERIVED from the wrapper under test
    (ENVIRONMENT_SKIP_BASE_ENV_VARS) rather than written out here, so a variable
    added later is neutralised automatically. CI and GITHUB_EVENT_NAME gate the
    same code paths and are added explicitly.
    """

    @staticmethod
    def ambient_variables() -> tuple[str, ...]:
        return tuple(
            sorted(
                set(harness.ENVIRONMENT_SKIP_BASE_ENV_VARS) | {"CI", "GITHUB_EVENT_NAME"}
            )
        )

    def setUp(self) -> None:
        super().setUp()
        patcher = mock.patch.dict(os.environ, {}, clear=False)
        patcher.start()
        self.addCleanup(patcher.stop)
        for name in self.ambient_variables():
            os.environ.pop(name, None)


class RealCaptureTests(IsolatedTestCase):
    """A3 / A4: the exact-count assertions, fed the committed capture."""

    def _fixture_text(self) -> str:
        if not FIXTURE.is_file():
            self.fail(
                f"Missing captured doctest sample: {FIXTURE.relative_to(ROOT)}.\n"
                f"Capture it verbatim with:\n    {CAPTURE_COMMAND}\n"
                f"and set EXPECTED_SKIP_MARKERS in this file to the number of skip "
                f"markers you counted in it. Do NOT hand-write the sample: the fixture "
                f"this task removed was hand-written, and it certified a line shape "
                f"doctest has never emitted (#595)."
            )
        return FIXTURE.read_text(encoding="utf-8", errors="replace")

    def test_detector_counts_every_marker_in_the_capture(self) -> None:
        text = self._fixture_text()
        self.assertIsNotNone(
            EXPECTED_SKIP_MARKERS,
            "EXPECTED_SKIP_MARKERS is unset. Count the skip markers in "
            f"{FIXTURE.name} and write the integer in; an unset expectation would "
            "let this test pass against any detector.",
        )
        passed, failed, p_asserts, f_asserts, skip_markers, found = (
            harness._parse_doctest_results(text + SUMMARY if "test cases:" not in text else text)
        )
        self.assertEqual(EXPECTED_SKIP_MARKERS, skip_markers)

    def test_baseline_pattern_is_inert_on_the_capture(self) -> None:
        """A4: the regression is pinned, so it cannot silently come back."""
        text = self._fixture_text()
        self.assertEqual([], BASELINE_SKIP_MARKER_RE.findall(text))

    def test_capture_exercises_both_detector_branches(self) -> None:
        """A one-branch fixture would let the other branch rot unnoticed."""
        text = self._fixture_text()
        self.assertEqual(
            EXPECTED_TOKEN_MARKERS, len(re.findall(r"MESSAGE:[ \t]*GS_ENV_SKIP:", text))
        )
        self.assertEqual(EXPECTED_PROSE_MARKERS, len(re.findall(r"MESSAGE:[ \t]*Skipp", text)))
        self.assertEqual(EXPECTED_SKIP_MARKERS, EXPECTED_TOKEN_MARKERS + EXPECTED_PROSE_MARKERS)

    def test_capture_proves_the_console_prefix_exists(self) -> None:
        """The empirical proof that a line-anchored pattern cannot work.

        Every marker in a real capture is preceded on its own line by doctest's
        `<file>(<line>): ` prefix. This is the fact the removed fixture invented
        the opposite of.
        """
        text = self._fixture_text()
        marker_lines = [ln for ln in text.splitlines() if "MESSAGE:" in ln and "Skip" in ln or "GS_ENV_SKIP:" in ln]
        self.assertEqual(EXPECTED_SKIP_MARKERS, len(marker_lines))
        for line in marker_lines:
            self.assertRegex(line, r"\(\d+\):\s*MESSAGE:")
            self.assertFalse(
                line.lstrip().startswith("Skipping"),
                f"marker unexpectedly starts its line: {line!r}",
            )

    def test_detection_does_not_depend_on_the_capturing_machine_path(self) -> None:
        """A fixture that only matches the machine it was taken on is worthless.

        The captured paths are absolute and MIX separators
        (`C:\\Projects\\wt-595\\modules/gaussian_splatting/...`). Nothing in the
        detector may key on that, so the count must survive rewriting the root
        to another drive, to a POSIX root, and to a bare relative path.
        """
        text = self._fixture_text()
        original = len(harness.DOCTEST_SKIP_MARKER_RE.findall(text))
        self.assertEqual(EXPECTED_SKIP_MARKERS, original)
        for old, new in (
            ("C:\\Projects\\wt-595\\", "D:\\somewhere else\\"),
            ("C:\\Projects\\wt-595\\", "/home/runner/godotgs/"),
            ("C:\\Projects\\wt-595\\", ""),
            ("\\", "/"),
        ):
            rewritten = text.replace(old, new)
            self.assertEqual(
                original,
                len(harness.DOCTEST_SKIP_MARKER_RE.findall(rewritten)),
                f"count changed after rewriting {old!r} -> {new!r}",
            )

    def test_warn_print_lines_in_the_capture_are_not_counted(self) -> None:
        """The documented static/runtime asymmetry, pinned against real output.

        The capture contains real `WARN_PRINT` skips. They are static-only sites
        by design: counting Godot's `WARNING:` framing at runtime would also
        count production logging (this very capture contains a renderer line
        reading "...collected but skipped because no renderer can be attached").
        """
        text = self._fixture_text()
        warn_lines = [
            ln for ln in text.splitlines() if ln.startswith("WARNING:") and "skipping" in ln
        ]
        self.assertEqual(EXPECTED_UNCOUNTED_WARN_LINES, len(warn_lines))
        for line in warn_lines:
            self.assertEqual(0, len(harness.DOCTEST_SKIP_MARKER_RE.findall(line)), line)

    def test_production_log_line_mentioning_skipped_is_not_counted(self) -> None:
        """The concrete false positive a looser detector would produce."""
        text = self._fixture_text()
        production = [
            ln for ln in text.splitlines() if "collected but skipped" in ln
        ]
        self.assertEqual(1, len(production), "capture no longer contains the production line")
        self.assertEqual(0, len(harness.DOCTEST_SKIP_MARKER_RE.findall(production[0])))

    def test_capture_shows_every_skip_scored_as_a_pass(self) -> None:
        """The defect itself, stated as an assertion against real output."""
        text = self._fixture_text()
        self.assertRegex(text, r"test cases:\s*9\s*\|\s*9 passed\s*\|\s*0 failed")
        self.assertEqual(EXPECTED_SKIP_MARKERS, len(harness.DOCTEST_SKIP_MARKER_RE.findall(text)))


class RealShapeTests(IsolatedTestCase):
    """The console shapes the detector must survive.

    Each line here is the exact framing doctest's ConsoleReporter produces:
    `file_line_to_stream()` writes `<path>(<line>): ` (or `<path>:<line>: ` under
    --gnu-file-line), then `log_message()` writes the colour code, `MESSAGE`,
    `": "`, a Color::None reset, and the message body.
    """

    CANONICAL = (
        "modules/gaussian_splatting/tests/test_painterly_pipeline.h(473): "
        "MESSAGE: GS_ENV_SKIP: RenderingDevice unavailable\n"
    )
    LEGACY = (
        "modules/gaussian_splatting/tests/test_gaussian_splat_node.h(944): "
        "MESSAGE: Skipping test - renderer unavailable (headless mode)\n"
    )

    def test_canonical_token_is_counted(self) -> None:
        self.assertEqual(1, _markers(self.CANONICAL))

    def test_legacy_prose_is_counted(self) -> None:
        """The ~354 unconverted sites must stay in the number until slice
        GS-595-B converts them; dropping them would shrink the count while
        growing the hidden surface."""
        self.assertEqual(1, _markers(self.LEGACY))

    def test_canonical_token_is_not_double_counted(self) -> None:
        """Discriminating version of an earlier VACUOUS assertion.

        The previous body was byte-identical to test_canonical_token_is_counted,
        so it asserted nothing extra. This uses a line that carries the token AND
        skip prose after it -- the shape a naive
        `GS_ENV_SKIP:|MESSAGE:.*Skip` union counts twice. One emitted MESSAGE is
        one skip, whatever its text.
        """
        line = (
            "test_x.h(10): MESSAGE: GS_ENV_SKIP: Skipping test - "
            "RenderingDevice unavailable\n"
        )
        self.assertEqual(1, _markers(line))

    def test_bare_token_without_message_framing_is_not_counted(self) -> None:
        """F7: with an allowance of 0, ONE false positive fails a lane.

        The token used to be matched anywhere in the stream, so any log line
        quoting it -- a build log, a grep echoed into CI output, this very
        docstring in a traceback -- counted as a skipped test.
        """
        for line in (
            "GS_ENV_SKIP: this is a bare log line, not a doctest message\n",
            "[module-tests] detector token is GS_ENV_SKIP: (documentation)\n",
            "ERROR: something mentioning GS_ENV_SKIP: in passing\n",
        ):
            self.assertEqual(0, _markers(line), line)

    def test_lowercase_prose_is_counted_like_the_static_guard(self) -> None:
        """F7: the static guard is IGNORECASE; the runtime branch used not to be.

        Measured on this corpus the two agree exactly (354 sites either way), so
        this pins a definitional match rather than a behavioural change.
        """
        self.assertEqual(1, _markers("test_x.h(10): MESSAGE: skipping test - lowercase\n"))
        self.assertEqual(1, _markers("test_x.h(10): MESSAGE: SKIPPED - shouting\n"))

    def test_windows_absolute_path_prefix(self) -> None:
        line = (
            "C:\\Projects\\godotgs-clean\\modules\\gaussian_splatting\\tests\\"
            "test_gpu_sorting.h(632): MESSAGE: GS_ENV_SKIP: streaming unavailable\n"
        )
        self.assertEqual(1, _markers(line))

    def test_gnu_file_line_prefix(self) -> None:
        line = (
            "modules/gaussian_splatting/tests/test_diagnostics.h:135: "
            "MESSAGE: Skipping test - ProjectSettings unavailable\n"
        )
        self.assertEqual(1, _markers(line))

    def test_ansi_colour_between_message_and_body(self) -> None:
        """log_message writes `<< Color::None <<` between `MESSAGE: ` and the
        body, which on a colour-capable terminal is an ANSI escape."""
        line = (
            "test_x.h(10): \x1b[0;37mMESSAGE\x1b[0m: \x1b[0m"
            "Skipping test - RenderingDevice unavailable\n"
        )
        self.assertEqual(1, _markers(line))
        canonical = "test_x.h(10): \x1b[0;37mMESSAGE\x1b[0m: \x1b[0mGS_ENV_SKIP: no device\n"
        self.assertEqual(1, _markers(canonical))

    def test_embedded_prose_form_is_knowingly_not_counted(self) -> None:
        """The runtime detector's documented boundary, matching the static
        guard's shape contract exactly.

        These are real environment skips that this detector does not see. The
        exclusion is pinned so the two detectors cannot drift apart, and so the
        per-lane allowance measured below keeps meaning one specific thing.
        Closing the gap is follow-on GS-595-E.
        """
        for line in (
            "test_ply_importer.h(198): MESSAGE: Cache file not created "
            "(caching may be disabled); skipping version guard test\n",
            "tile_renderer_regression_test.cpp(1645): MESSAGE: [TileRenderer] "
            "RenderingServer not available, skipping regression tests\n",
            "test_node_bootstrap.h(106): MESSAGE: Renderer unavailable "
            "(headless mode) - skipping renderer state checks\n",
        ):
            self.assertEqual(0, _markers(line), line)

    def test_ordinary_message_is_not_counted(self) -> None:
        line = (
            "test_renderer_pipeline.h(3675): MESSAGE: Pre-teardown culler-backed "
            "sample: lod_enabled=true frustum_culling=true\n"
        )
        self.assertEqual(0, _markers(line))

    def test_failed_assertion_text_is_not_counted(self) -> None:
        line = "test_x.h(10): ERROR: CHECK( a == b ) is NOT correct!\n"
        self.assertEqual(0, _markers(line))

    def test_baseline_pattern_is_inert_on_every_real_shape(self) -> None:
        """A4, against the shapes rather than the capture: whatever the capture
        happens to contain, a line-anchored pattern cannot see any of these."""
        for sample in (
            self.CANONICAL,
            self.LEGACY,
            "test_x.h(10): \x1b[0;37mMESSAGE\x1b[0m: \x1b[0mSkipping test - x\n",
            "modules/gaussian_splatting/tests/test_diagnostics.h:135: "
            "MESSAGE: Skipping test - ProjectSettings unavailable\n",
        ):
            self.assertEqual([], BASELINE_SKIP_MARKER_RE.findall(sample), sample)


class ParseWiringTests(IsolatedTestCase):
    """The count must reach _parse_doctest_results, not just the regex."""

    def test_parse_doctest_results_reports_the_marker_count(self) -> None:
        output = (
            "test_a.h(1): MESSAGE: GS_ENV_SKIP: RenderingDevice unavailable\n"
            "test_b.h(2): MESSAGE: Skipping test - renderer unavailable\n"
            "test_c.h(3): MESSAGE: not a skip at all\n" + SUMMARY
        )
        (
            passed_tests,
            failed_tests,
            passed_asserts,
            failed_asserts,
            skip_markers,
            summary_found,
        ) = harness._parse_doctest_results(output)
        self.assertTrue(summary_found)
        self.assertEqual(9, passed_tests)
        self.assertEqual(2, skip_markers)

    def test_baseline_output_shape_yields_zero_before_the_fix(self) -> None:
        """The measured baseline behaviour, stated as a test: on output whose
        markers are all `MESSAGE: Skipping …`, the old pattern reports 0 while
        doctest reports every case passed. That combination is the bug."""
        output = (
            "test_a.h(1): MESSAGE: Skipping test - RenderingDevice unavailable\n"
            "test_b.h(2): MESSAGE: Skipping test - streaming unavailable\n"
            "test_c.h(3): MESSAGE: Skipping test - worker thread pool unavailable\n"
            + SUMMARY
        )
        self.assertEqual(0, len(BASELINE_SKIP_MARKER_RE.findall(output)))
        self.assertEqual(3, _markers(output))


REAL_LANE = harness.MODULE_TEST_FILTERS[0][0]


def _valid_allowance_entry(allowed: int, *, expires_days: int = 90) -> dict:
    expiry = datetime.now(timezone.utc) + timedelta(days=expires_days)
    return {
        "allowed": allowed,
        "owner": "gaussian-splatting-module",
        "reason": "pre-existing environment skips frozen by #595; converted in GS-595-B.",
        "issue_url": "https://github.com/klausi3D/godotGS/issues/595",
        "expires_utc": expiry.isoformat(),
    }


@contextlib.contextmanager
def _allowance(mapping: dict):
    """Point the harness at a temporary baseline carrying `mapping`."""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "environment_skip_baseline.json"
        path.write_text(
            json.dumps({"files": {}, "runtime_lane_allowance": mapping}), encoding="utf-8"
        )
        saved = harness.ENVIRONMENT_SKIP_BASELINE_PATH
        harness.ENVIRONMENT_SKIP_BASELINE_PATH = path
        try:
            yield
        finally:
            harness.ENVIRONMENT_SKIP_BASELINE_PATH = saved


class LaneAllowanceTests(IsolatedTestCase):
    """The tolerance that keeps this slice from converting skips into failures.

    Enforcement is not weakened by it: an absent lane means an allowance of
    zero, every entry must name an owner and an expiry, and an expired entry
    drops to zero rather than being honoured.
    """

    def test_unknown_lane_gets_zero_while_a_named_lane_keeps_its_value(self) -> None:
        """Discriminating version of an earlier VACUOUS assertion.

        The previous test asserted `allowance.get(unknown, 0) == 0`, which is a
        property of `dict.get`, not of the code -- it passed against a mapping
        that gave every lane 999. This one pins both halves: the named lane must
        come back with its measured number, and the unnamed lane must be absent
        (so the caller's `.get(name, 0)` yields 0).
        """
        with _allowance({REAL_LANE: _valid_allowance_entry(4)}):
            allowance = harness._environment_skip_lane_allowance()
        self.assertEqual(4, allowance[REAL_LANE])
        self.assertNotIn("GaussianSplatting [NoSuchLane]", allowance)
        self.assertEqual(0, allowance.get("GaussianSplatting [NoSuchLane]", 0))

    def test_bare_integer_entry_is_rejected(self) -> None:
        """A silencer with no owner and no expiry is not an allowance."""
        with _allowance({REAL_LANE: 3}):
            with self.assertRaises(RuntimeError) as caught:
                harness._environment_skip_lane_allowance()
        self.assertIn("must be an object", str(caught.exception))

    def test_entry_missing_any_required_field_is_rejected(self) -> None:
        for field in ("allowed", "owner", "reason", "issue_url", "expires_utc"):
            entry = _valid_allowance_entry(2)
            entry.pop(field)
            with _allowance({REAL_LANE: entry}):
                with self.assertRaises(RuntimeError) as caught:
                    harness._environment_skip_lane_allowance()
            self.assertIn(field, str(caught.exception))

    def test_expired_entry_drops_to_zero_rather_than_being_honoured(self) -> None:
        """An allowance nobody renews must tighten by itself."""
        entry = _valid_allowance_entry(5, expires_days=-1)
        with _allowance({REAL_LANE: entry}):
            allowance = harness._environment_skip_lane_allowance()
        self.assertEqual(0, allowance[REAL_LANE])

    def test_unknown_lane_name_in_the_file_is_rejected(self) -> None:
        """A stale lane name is an allowance that silently applies to nothing."""
        with _allowance({"GaussianSplatting [LaneThatWasRenamed]": _valid_allowance_entry(1)}):
            with self.assertRaises(RuntimeError) as caught:
                harness._environment_skip_lane_allowance()
        self.assertIn("not in MODULE_TEST_FILTERS", str(caught.exception))

    def test_allowance_rejects_a_negative_or_non_integer_count(self) -> None:
        for bad in (-1, "3", True, 1.5):
            entry = _valid_allowance_entry(0)
            entry["allowed"] = bad
            with _allowance({REAL_LANE: entry}):
                with self.assertRaises(RuntimeError) as caught:
                    harness._environment_skip_lane_allowance()
            self.assertIn("non-negative integer", str(caught.exception))

    def test_missing_baseline_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            saved = harness.ENVIRONMENT_SKIP_BASELINE_PATH
            harness.ENVIRONMENT_SKIP_BASELINE_PATH = Path(tmp) / "absent.json"
            try:
                with self.assertRaises(RuntimeError):
                    harness._environment_skip_lane_allowance()
            finally:
                harness.ENVIRONMENT_SKIP_BASELINE_PATH = saved

    def test_unusable_allowance_becomes_a_lane_failure_not_a_traceback(self) -> None:
        """F9: fail closed, but as a lane failure a human can act on."""
        with tempfile.TemporaryDirectory() as tmp:
            saved = harness.ENVIRONMENT_SKIP_BASELINE_PATH
            harness.ENVIRONMENT_SKIP_BASELINE_PATH = Path(tmp) / "absent.json"
            buffer = io.StringIO()
            try:
                with mock.patch.dict(os.environ, {"CI": "1"}):
                    with contextlib.redirect_stdout(buffer):
                        result = harness._enforce_skipped_marker_policy(
                            REAL_LANE, True, "output", 1
                        )
            finally:
                harness.ENVIRONMENT_SKIP_BASELINE_PATH = saved
        self.assertFalse(result)
        self.assertIn("environment-skip allowance is unusable", buffer.getvalue())

    def test_policy_fails_when_markers_exceed_the_allowance(self) -> None:
        with _allowance({REAL_LANE: _valid_allowance_entry(2)}):
            with mock.patch.dict(os.environ, {"CI": "1"}):
                buffer = io.StringIO()
                with contextlib.redirect_stdout(buffer):
                    over = harness._enforce_skipped_marker_policy(REAL_LANE, True, "out", 3)
                    within = harness._enforce_skipped_marker_policy(REAL_LANE, True, "out", 2)
        self.assertFalse(over)
        self.assertTrue(within)


class BaseForwardingTests(IsolatedTestCase):
    """(l) The wrapper must hand the review base to the guard subprocess.

    resolve_base_sha() being correct inside the guard is worth nothing if the
    caller never tells it which base to use: the guard's own fallback chain ends
    at origin/master, which is right only for PRs targeting master. The PRs that
    most need the ratchet are the stacked ones that do not (#821 targets
    gs/595-env-skip-marker, #822 targets gs/650-quarantine-ratchet), and there
    the ratchet would have graded against the wrong branch and reported green.
    """

    def _capture(self, env: dict[str, str], override: str | None = None):
        calls: list[list[str]] = []

        def fake_run(command, *args, **kwargs):
            calls.append(list(command))
            return 0, "", ""

        saved_override = harness._GUARD_BASE_REF_OVERRIDE
        harness._GUARD_BASE_REF_OVERRIDE = override
        with mock.patch.object(harness, "_run_command", fake_run):
            with mock.patch.dict(os.environ, env, clear=False):
                for name in harness.ENVIRONMENT_SKIP_BASE_ENV_VARS:
                    if name not in env:
                        os.environ.pop(name, None)
                # The base requirement now depends on the EVENT, so the ambient
                # GITHUB_EVENT_NAME must be controlled too. Without this, running
                # the suite under `GITHUB_EVENT_NAME=push` silently changes what
                # these cases assert -- which is exactly how it failed once.
                if "GITHUB_EVENT_NAME" not in env:
                    os.environ["GITHUB_EVENT_NAME"] = "pull_request"
                try:
                    ok, output = harness._run_environment_skip_marker_guard()
                finally:
                    harness._GUARD_BASE_REF_OVERRIDE = saved_override
        return ok, output, calls

    def _guard_call(self, calls: list[list[str]]) -> list[str]:
        guard_script = str(harness.ENVIRONMENT_SKIP_GUARD_SCRIPT)
        for command in calls:
            if guard_script in command:
                return command
        self.fail(f"guard script was never invoked; calls={calls}")

    def test_base_from_a_non_master_pr_is_forwarded(self) -> None:
        ok, output, calls = self._capture(
            {"CI": "1", "GITHUB_BASE_SHA": "gs/595-env-skip-marker"}
        )
        self.assertTrue(ok, output)
        command = self._guard_call(calls)
        self.assertIn("--base-ref", command)
        self.assertEqual(
            "gs/595-env-skip-marker", command[command.index("--base-ref") + 1]
        )

    def test_explicit_base_ref_wins(self) -> None:
        ok, output, calls = self._capture(
            {"CI": "1", "GITHUB_BASE_SHA": "ignored"}, override="gs/650-quarantine-ratchet"
        )
        self.assertTrue(ok, output)
        command = self._guard_call(calls)
        self.assertEqual(
            "gs/650-quarantine-ratchet", command[command.index("--base-ref") + 1]
        )

    def test_ci_without_any_base_fails_closed(self) -> None:
        """'Defaulted to master' and 'confirmed against the real base' must not
        share an encoding."""
        ok, output, calls = self._capture({"CI": "1"})
        self.assertFalse(ok)
        self.assertTrue(any("no review base available in CI" in line for line in output), output)
        self.assertEqual([], calls, "the guard must not run at all without a base")

    def test_local_run_without_a_base_is_allowed(self) -> None:
        """Local ergonomics: the guard falls back to its documented defaults,
        and no merge decision rests on a local run."""
        ok, output, calls = self._capture({"CI": ""})
        self.assertTrue(ok, output)
        command = self._guard_call(calls)
        self.assertNotIn("--base-ref", command)


class UncheckedResizeBaseForwardingTests(BaseForwardingTests):
    """The SAME forwarding, for the second base-anchored guard in this file.

    `--guard-only --base-ref X` reached the env-skip guard and not the
    unchecked-resize one, which resolved its own base and fell back to
    origin/master. On a stacked PR that grades the resize ratchet against the
    wrong branch -- and if that branch predates the baseline file, the guard
    takes its ABSENT-AT-BASE path, which is the permissive one: no shrink-only
    reference, so no baseline addition is rejected at all. The wrong base does
    not merely mis-grade there, it disables the comparison and still reports
    green.

    Subclasses BaseForwardingTests so all four cases -- forwarded, override
    wins, CI-without-a-base fails closed, local run allowed -- are re-run
    against this guard rather than restated. A copied set is how the two drift.

    Measured: three of the four are RED against 0d51a69659a. The fourth
    (test_local_run_without_a_base_is_allowed) passes on both sides and is a
    control -- pre-fix no --base-ref was ever passed, so "not in command" held
    trivially.
    """

    def _capture(self, env: dict[str, str], override: str | None = None):
        calls: list[list[str]] = []

        def fake_run(command, *args, **kwargs):
            calls.append(list(command))
            return 0, "", ""

        saved_override = harness._GUARD_BASE_REF_OVERRIDE
        harness._GUARD_BASE_REF_OVERRIDE = override
        with mock.patch.object(harness, "_run_command", fake_run):
            with mock.patch.dict(os.environ, env, clear=False):
                for name in harness.ENVIRONMENT_SKIP_BASE_ENV_VARS:
                    if name not in env:
                        os.environ.pop(name, None)
                if "GITHUB_EVENT_NAME" not in env:
                    os.environ["GITHUB_EVENT_NAME"] = "pull_request"
                try:
                    ok, output = harness._run_unchecked_resize_guard()
                finally:
                    harness._GUARD_BASE_REF_OVERRIDE = saved_override
        return ok, output, calls

    def _guard_call(self, calls: list[list[str]]) -> list[str]:
        guard_script = str(harness.UNCHECKED_RESIZE_GUARD_SCRIPT)
        for command in calls:
            if guard_script in command:
                return command
        self.fail(f"unchecked-resize guard was never invoked; calls={calls}")


class GpuHarnessContractBaseForwardingTests(UncheckedResizeBaseForwardingTests):
    """The SAME forwarding, for the third base-anchored ratchet: the
    VACUOUS_CASE_ALLOWLIST shrink-only check in test_gpu_harness_deferred_contract.py
    (#1218/#1219). It reuses the shared resolver, so it must get the same base;
    before this it was launched with no --base-ref and resolved origin/master on
    its own under `--guard-only --base-ref <stack-base>` (Codex on #1218).
    """

    def _capture(self, env: dict[str, str], override: str | None = None):
        calls: list[list[str]] = []

        def fake_run(command, *args, **kwargs):
            calls.append(list(command))
            return 0, "", ""

        saved_override = harness._GUARD_BASE_REF_OVERRIDE
        harness._GUARD_BASE_REF_OVERRIDE = override
        with mock.patch.object(harness, "_run_command", fake_run):
            with mock.patch.dict(os.environ, env, clear=False):
                for name in harness.ENVIRONMENT_SKIP_BASE_ENV_VARS:
                    if name not in env:
                        os.environ.pop(name, None)
                if "GITHUB_EVENT_NAME" not in env:
                    os.environ["GITHUB_EVENT_NAME"] = "pull_request"
                try:
                    ok, output = harness._run_gpu_harness_deferred_contract_guard()
                finally:
                    harness._GUARD_BASE_REF_OVERRIDE = saved_override
        return ok, output, calls

    def _guard_call(self, calls: list[list[str]]) -> list[str]:
        script = str(harness.ROOT / "tests" / "ci" / "test_gpu_harness_deferred_contract.py")
        for command in calls:
            if script in command:
                return command
        self.fail(f"GPU harness deferred contract guard was never invoked; calls={calls}")


class WorkflowBaseExportTests(IsolatedTestCase):
    """Every base-bearing event the gate triggers on must be given a base.

    The guard fails closed without one. agentic_pr_gate.yml triggers on
    `pull_request` AND `merge_group` but exported a base only for the former, so
    every merge-queue run of a required check would have been blocked -- a
    defect introduced by making the guard correctly refuse.

    The event list is DERIVED from the workflow's own `on:` block rather than
    written out here. A hand-written list is how the next event type gets
    missed, and this repo has been bitten by that repeatedly -- including twice
    on this very branch (the hand-written macro list, twice over).

    ## DECLARED LIMITATIONS of this walk

    The reachability walk is a TEXT scan over a bounded file set, so its
    boundary is worth stating rather than implying:

    * Only `.py` files under `tests/` and `scripts/` are considered as
      intermediate callers. A shell script, a `Makefile`, a composite action, a
      reusable workflow (`workflow_call`), or a container entrypoint that
      invokes the runner is NOT followed.
    * Only `.yml` workflows are scanned; `.yaml` is not, and neither are
      workflows in other repositories that call these by reference.
    * An edge is recognised only when the reference shares a line with an
      invocation-shaped token (`sys.executable`, `subprocess`, `_run_command`,
      `python`). A dynamically composed command -- a name assembled from
      fragments, or read from config -- is invisible.
    * The walk is script-granular, not argument-granular: it cannot tell that
      `run_baseline_qa.py --category pipeline` does not reach the runner while
      `--categories …,module` does. It deliberately over-approximates, because
      demanding an unused base variable costs nothing and missing one blocks a
      required gate.

    Within those bounds it IS transitive to a fixed point, which is what the
    workflow-only grep of the previous round was not: `baseline_qa.yml` never
    names `run_module_tests.py`, and was invisible until the walk followed
    `run_baseline_qa.py`.
    """

    WORKFLOWS_DIR = ROOT / ".github" / "workflows"
    INVOCATION = re.compile(r"run_module_tests\.py")

    TARGET = "run_module_tests.py"
    # Where an invoking script may live. Bounded on purpose -- see the
    # LIMITATIONS note in this class's docstring.
    SCRIPT_DIRS = ("tests", "scripts")
    # A reference only counts as an INVOCATION in one of these shapes. A bare
    # mention (an import, a docstring, a comment) does not make a script part of
    # the call path, and treating it as one would demand base exports from
    # workflows that never reach the guard.
    INVOKES = re.compile(r"(sys\.executable|subprocess|_run_command|python3?)")

    def reaching_scripts(self) -> set[str]:
        """Every script basename that reaches run_module_tests.py, TRANSITIVELY.

        Seeded with the target itself, then iterated to a FIXED POINT: any script
        that invokes a member is itself a member. One level would not have been
        enough -- baseline_qa.yml never names run_module_tests.py; it invokes
        run_baseline_qa.py, which invokes the runner. A workflow-only grep was
        blind to that, and the merge queue would have blocked after a ~90-minute
        job had already run.

        This is the same fixed-point reasoning as the delegated-macro derivation
        in round 6, in a different medium. Hard-coding "one level" here would be
        the same defect as hard-coding "function-like macros only".
        """
        members = {self.TARGET}
        candidates = [
            path
            for directory in self.SCRIPT_DIRS
            for path in (ROOT / directory).rglob("*.py")
            if path.is_file()
        ]
        changed = True
        while changed:
            changed = False
            for path in candidates:
                if path.name in members:
                    continue
                try:
                    text = path.read_text(encoding="utf-8", errors="replace")
                except OSError:
                    continue
                for line in text.splitlines():
                    if any(member in line for member in members) and self.INVOKES.search(line):
                        members.add(path.name)
                        changed = True
                        break
        return members

    def _invoking_workflows(self) -> list[tuple[Path, str]]:
        """(workflow, member) for every workflow that reaches the runner.

        Derived by scanning, never hand-maintained. Checking only
        agentic_pr_gate.yml is how gaussian_production_gates.yml stayed invisible
        for a round (four failing pairs, two invocation sites); checking only
        workflows that NAME the runner is how baseline_qa.yml stayed invisible
        for another.
        """
        members = self.reaching_scripts()
        found: list[tuple[Path, str]] = []
        for path in sorted(self.WORKFLOWS_DIR.glob("*.yml")):
            text = path.read_text(encoding="utf-8")
            for member in sorted(members):
                if member in text:
                    found.append((path, member))
        self.assertTrue(found, "no workflow reaches run_module_tests.py; the scan is broken")
        return found

    def _invocation_offsets(self, text: str, member: str) -> list[int]:
        """Every INVOCATION of `member` in one workflow.

        Per invocation, not per workflow: gaussian_production_gates.yml runs the
        runner twice and baseline_qa.yml calls run_baseline_qa.py three times, so
        a per-file check would pass while one step still had no base.

        A COMMENT mentioning the script is not an invocation. Without this the
        explanatory comments added next to each export were themselves counted
        as unexported call sites -- the same "a mention is not a call"
        distinction already applied to scripts via INVOKES, missing here.
        """
        offsets: list[int] = []
        for match in re.finditer(re.escape(member), text):
            line_start = text.rfind("\n", 0, match.start()) + 1
            if text[line_start : match.start()].lstrip().startswith("#"):
                continue
            offsets.append(match.start())
        return offsets

    def _trigger_events_of(self, text: str) -> set[str]:
        lines = text.splitlines()
        try:
            start = next(i for i, line in enumerate(lines) if re.match(r"^on:\s*$", line))
        except StopIteration:
            self.fail("workflow has no top-level 'on:' block")
        events: set[str] = set()
        for line in lines[start + 1 :]:
            if line and not line[0].isspace():
                break
            match = re.match(r"^  ([A-Za-z_][A-Za-z0-9_]*):", line)
            if match:
                events.add(match.group(1))
        self.assertTrue(events, "derived no trigger events; the parser is broken")
        return events

    def _step_env_for(self, text: str, invocation_at: int) -> str:
        """The `env:` block of the step containing this invocation."""
        step_start = text.rfind("- name:", 0, invocation_at)
        self.assertNotEqual(-1, step_start, "invocation is not inside a named step")
        return text[step_start:invocation_at]

    def test_every_invocation_covers_every_base_bearing_trigger(self) -> None:
        """The complete surface: workflow x reaching-script x invocation x event."""
        problems: list[str] = []
        checked = 0
        for path, member in self._invoking_workflows():
            text = path.read_text(encoding="utf-8")
            events = self._trigger_events_of(text)
            base_bearing = sorted(events & harness.BASE_BEARING_EVENTS)
            if not base_bearing:
                continue
            for offset in self._invocation_offsets(text, member):
                env_block = self._step_env_for(text, offset)
                for event in base_bearing:
                    checked += 1
                    if "GS_CI_BASE_REF" not in env_block:
                        problems.append(
                            f"{path.name} x {event}: the step invoking {member} exports no "
                            f"review base; the guard fails closed and this gate is blocked"
                        )
                    elif event == "merge_group" and "merge_group.base_sha" not in env_block:
                        problems.append(
                            f"{path.name} x {event} ({member}): a base is exported but not "
                            f"for merge_group; every merge-queue run fails closed"
                        )
                    elif event == "pull_request" and "pull_request.base.sha" not in env_block:
                        problems.append(
                            f"{path.name} x {event} ({member}): a base is exported but not "
                            f"for pull_request"
                        )
        self.assertTrue(checked, "no workflow x event pair was checked; the derivation broke")
        self.assertEqual([], problems, "\n".join(problems))

    def test_the_scan_reaches_the_indirect_caller(self) -> None:
        """Positive control, and the specific miss it exists to prevent.

        run_baseline_qa.py reaches the runner one level of indirection away, and
        baseline_qa.yml never names run_module_tests.py at all. If the fixed
        point stops finding either, the check above silently narrows.
        """
        members = self.reaching_scripts()
        self.assertIn("run_module_tests.py", members)
        self.assertIn(
            "run_baseline_qa.py",
            members,
            "the transitive walk no longer reaches the indirect caller",
        )
        names = {path.name for path, _member in self._invoking_workflows()}
        # gaussian_production_gates.yml left this list with the CI diet
        # (2026-11-07): it no longer runs the module runner at all.
        for workflow in (
            "agentic_pr_gate.yml",
            "baseline_qa.yml",
        ):
            self.assertIn(workflow, names, f"{workflow} dropped out of the derived surface")

    def test_non_base_bearing_events_do_not_require_a_base(self) -> None:
        """push / schedule / workflow_dispatch have no review base at all.

        baseline_qa.yml runs the full guard phase on schedule and dispatch, so
        demanding a base there would fail every nightly.
        """
        for event in ("push", "schedule", "workflow_dispatch"):
            with mock.patch.dict(
                os.environ, {"CI": "1", "GITHUB_EVENT_NAME": event}, clear=False
            ):
                for name in harness.ENVIRONMENT_SKIP_BASE_ENV_VARS:
                    os.environ.pop(name, None)
                saved = harness._GUARD_BASE_REF_OVERRIDE
                harness._GUARD_BASE_REF_OVERRIDE = None
                try:
                    base_ref, failures = harness._environment_skip_base_ref()
                finally:
                    harness._GUARD_BASE_REF_OVERRIDE = saved
            self.assertEqual([], failures, event)
            self.assertIsNone(base_ref, event)

    def test_base_bearing_event_without_a_base_still_fails_closed(self) -> None:
        for event in sorted(harness.BASE_BEARING_EVENTS):
            with mock.patch.dict(
                os.environ, {"CI": "1", "GITHUB_EVENT_NAME": event}, clear=False
            ):
                for name in harness.ENVIRONMENT_SKIP_BASE_ENV_VARS:
                    os.environ.pop(name, None)
                saved = harness._GUARD_BASE_REF_OVERRIDE
                harness._GUARD_BASE_REF_OVERRIDE = None
                try:
                    base_ref, failures = harness._environment_skip_base_ref()
                finally:
                    harness._GUARD_BASE_REF_OVERRIDE = saved
            self.assertIsNone(base_ref, event)
            self.assertTrue(failures, f"{event} should require a base")


class GuardSelfTestPathGateTests(unittest.TestCase):
    """CI diet (2026-11-07): `--guard-self-tests auto` and `--skip-guards`.

    The gate may only skip a self-test when the diff provably cannot change its
    verdict, must print every skip, and must run everything when it cannot tell.
    """

    def setUp(self) -> None:
        self.addCleanup(harness._configure_guard_self_tests, "always", None)

    def _configure(self, changed, base="deadbeef"):
        with mock.patch.object(harness, "_changed_paths_against", return_value=changed), \
                mock.patch.dict(os.environ, {}, clear=False):
            for name in harness.ENVIRONMENT_SKIP_BASE_ENV_VARS:
                os.environ.pop(name, None)
            with contextlib.redirect_stdout(io.StringIO()):
                harness._configure_guard_self_tests("auto", base)
        return harness._SKIPPED_GUARD_SELF_TESTS

    def test_every_gated_script_exists_and_is_a_test_file(self) -> None:
        self.assertTrue(harness.PATH_GATED_GUARD_SELF_TESTS)
        for path in harness.PATH_GATED_GUARD_SELF_TESTS:
            with self.subTest(path=path):
                self.assertTrue(path.is_file(), f"{path} does not exist")
                self.assertTrue(path.name.startswith("test_"), path.name)

    def test_product_only_diff_skips_the_gated_set(self) -> None:
        skipped = self._configure(["modules/gaussian_splatting/renderer/tile_renderer.cpp"])
        self.assertEqual(len(skipped), len(harness.PATH_GATED_GUARD_SELF_TESTS))

    def test_any_trigger_path_runs_everything(self) -> None:
        for path in (
            "tests/ci/run_module_tests.py",
            ".github/workflows/baseline_qa.yml",
            "docs/getting-started/downloads.md",
            "modules/gaussian_splatting/tests/test_animation.h",
            "thirdparty/doctest/doctest.h",
            "README.md",
            "SConstruct",
        ):
            with self.subTest(path=path):
                self.assertEqual(
                    self._configure(["modules/gaussian_splatting/renderer/x.cpp", path]), frozenset()
                )

    def test_unknown_diff_or_missing_base_runs_everything(self) -> None:
        self.assertEqual(self._configure(None), frozenset())
        self.assertEqual(self._configure(["modules/gaussian_splatting/renderer/x.cpp"], base=None), frozenset())

    def test_always_mode_never_skips(self) -> None:
        with mock.patch.object(harness, "_changed_paths_against", return_value=["modules/x.cpp"]):
            harness._configure_guard_self_tests("always", "deadbeef")
        self.assertEqual(harness._SKIPPED_GUARD_SELF_TESTS, frozenset())

    def test_a_skipped_self_test_is_printed_and_not_executed(self) -> None:
        self._configure(["modules/gaussian_splatting/renderer/x.cpp"])
        target = harness.PATH_GATED_GUARD_SELF_TESTS[0]
        buffer = io.StringIO()
        with mock.patch.object(harness.subprocess, "run") as run, contextlib.redirect_stdout(buffer):
            code, out, _err = harness._run_command([sys.executable, str(target)])
        run.assert_not_called()
        self.assertEqual(code, 0)
        self.assertIn("SKIPPED", buffer.getvalue())
        self.assertIn(target.name, buffer.getvalue())

    def test_a_real_check_is_never_skipped(self) -> None:
        self._configure(["modules/gaussian_splatting/renderer/x.cpp"])
        check = harness.ROOT / "tests" / "ci" / "check_require_null_deref.py"
        self.assertIsNone(harness._is_skipped_guard_self_test([sys.executable, str(check)]))

    def test_skip_guards_runs_only_the_binary_dependent_guards(self) -> None:
        args = mock.Mock(skip_guards=True, base_ref=None, godot_binary="godot", godot_binary_explicit=False)
        with mock.patch.object(harness, "_run_runtime_validation_contract_guard", return_value=(True, [])) as rv, \
                mock.patch.object(harness, "_run_auto_tree_binary_tests", return_value=(True, [])) as tree, \
                mock.patch.object(harness, "_run_stringname_orphan_guard_step", return_value=None) as sn, \
                mock.patch.object(harness, "_run_guard_phase") as full, \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertIsNone(harness._run_ci_guard_steps(args))
        rv.assert_called_once_with(compare_minimums=False)
        tree.assert_not_called()  # D2-4 runs after doctest reporting.
        sn.assert_called_once_with("godot")
        full.assert_not_called()


class AutoTreeWiringTests(unittest.TestCase):
    """Independent registration: removing the D2-4 suite cannot remove these checks."""
    def setUp(self):
        self.runner = harness
        script = self.runner.AUTO_TREE_BINARY_TEST_SCRIPT
        spec = importlib.util.spec_from_file_location("d2_binary_contract", script)
        self.binary_suite = importlib.util.module_from_spec(spec)
        with mock.patch.object(sys, "path", [str(script.parent), *sys.path]):
            spec.loader.exec_module(self.binary_suite)
        self.expected = unittest.defaultTestLoader.loadTestsFromModule(self.binary_suite).countTestCases()
        for name in ("_GUARD_BASE_REF_OVERRIDE", "_GUARD_GODOT_BINARY_OVERRIDE", "_GUARD_GODOT_BINARY_EXPLICIT"):
            self.addCleanup(setattr, harness, name, getattr(harness, name))

    def summary(self, count=None, *, skip=False):
        # Capture the real unittest producer, without executing Godot or the
        # binary suite. Do not invent strings claiming to model its format.
        def body():
            if skip:
                raise unittest.SkipTest("forcing control")
        suite = unittest.TestSuite(unittest.FunctionTestCase(body)
                                   for _ in range(self.expected if count is None else count))
        stream = io.StringIO()
        unittest.TextTestRunner(stream=stream).run(suite)
        return stream.getvalue()

    def binary_result(self, output):
        with mock.patch.object(self.runner, "_selected_producer_binary", return_value="selected-godot"), \
                mock.patch.object(self.runner, "_run_command", return_value=(0, "", output)):
            return self.runner._run_auto_tree_binary_tests()

    def test_summary_rejects_skips_missing_and_short_execution(self):
        for output in ("", self.summary(0), self.summary(self.expected - 1), self.summary(skip=True)):
            with self.subTest(output=output):
                ok, messages = self.binary_result(output)
                self.assertFalse(ok, messages)
                self.assertNotIn("D2-4 producer tests passed.", messages)
        for output in (self.summary(), self.summary().replace("\n", "\r\n")):
            ok, messages = self.binary_result(output)
            self.assertTrue(ok, messages)
            self.assertIn(f"Ran {self.expected} tests; OK; skipped=0", " ".join(messages))

    def test_count_floor_tracks_added_test_methods(self):
        with tempfile.TemporaryDirectory() as directory:
            script = Path(directory) / "binary_suite.py"
            script.write_text(self.runner.AUTO_TREE_BINARY_TEST_SCRIPT.read_text(encoding="utf-8") +
                              "\nclass AddedContract(unittest.TestCase):\n    def test_added(self): pass\n", encoding="utf-8")
            with mock.patch.object(self.runner, "AUTO_TREE_BINARY_TEST_SCRIPT", script):
                ok, messages = self.binary_result(self.summary())
                self.assertFalse(ok, messages)
                self.assertIn(f"required>={self.expected + 1}", " ".join(messages))

    def test_evidence_preserves_absence_and_is_printed_on_success(self):
        driver = self.binary_suite.load_module("d2_evidence_driver", self.binary_suite.DRIVER)
        report = driver.new_report()
        with contextlib.redirect_stdout(io.StringIO()) as captured:
            self.binary_suite.emit_evidence("projection-control", {"world": {"splat_count": 42}}, report)
        evidence = captured.getvalue().strip()
        data = json.loads(evidence.removeprefix("D2-4 evidence: "))
        self.assertIsNone(data["oracle"])
        self.assertFalse(data["scratch_bytes"]["available"])
        self.assertTrue(data["scratch_bytes"]["reason"])
        self.assertIsNone(data["wall_usec"])
        with mock.patch.object(self.runner, "_selected_producer_binary", return_value="selected-godot"), \
                mock.patch.object(self.runner, "_run_command", return_value=(0, evidence + "\n", self.summary())):
            ok, messages = self.runner._run_auto_tree_binary_tests()
        self.assertTrue(ok, messages)
        self.assertIn(evidence, messages)

    def test_each_invocation_emits_report_and_both_cuts(self):
        driver = self.binary_suite.load_module("d2_invocation_driver", self.binary_suite.DRIVER)
        report = driver.new_report()
        # Constructed projection inputs, not a fixture claiming binary evidence.
        report.update(node_count=9, height=2, content_generation="123", output_file_sha256="a" * 64,
                      wall_time_sec=0.25, budget_frozen=False)
        for block in ("oracle", "leaves_only"):
            report[block] = {"poses": [dict(checkpoint=f"C{i}", status="COMPLETE", selected_splats=i + 1,
                                            budget=4, drawn_le_budget=i < 4) for i in range(8)]}
        with tempfile.TemporaryDirectory() as directory:
            case = self.binary_suite.BinaryContract("test_repeat_build_identity_and_measured_report")
            case.root = Path(directory)
            case.world = case.root / "world.gsplatworld"
            case.world.with_suffix(".manifest.json").write_text(json.dumps({"world": {"splat_count": 42}}))
            case.binary = "never-executed"
            def command(args):
                Path(args[args.index("--report") + 1]).write_text(json.dumps(report))
                return mock.Mock(stdout="", stderr="", returncode=0)
            with mock.patch.object(case, "generate"), mock.patch.object(case, "run_command", side_effect=command), \
                    contextlib.redirect_stdout(io.StringIO()) as captured:
                case.invoke("projection-control")
        lines = captured.getvalue().splitlines()
        self.assertEqual(len(lines), 1)
        self.assertTrue(lines[0].startswith("D2-4 evidence: "))
        data = json.loads(lines[0].removeprefix("D2-4 evidence: "))
        for key in ("node_count", "height", "content_generation", "output_file_sha256", "peak_rss_bytes"):
            self.assertEqual(data[key], report[key])
        self.assertEqual(data["wall_usec"], 250000)
        for block in ("oracle", "leaves_only"):
            self.assertEqual(data[block]["poses"], report[block]["poses"])
        self.assertIn("excluded from verdict", data["leaves_only"]["role"])

    def test_pure_suite_is_actually_invoked(self):
        with mock.patch.object(self.runner, "_run_command", return_value=(0, "", "")) as run:
            self.assertTrue(self.runner._run_beyond_vram_dispatch_lane_guard()[0])
        scripts = [Path(call.args[0][-1]).name for call in run.call_args_list]
        self.assertIn("test_build_auto_tree.py", scripts)

    def test_binary_suite_runs_after_doctests_for_pr_and_full_runs(self):
        for skip in (True, False):
            for doctest_code, binary_code in ((0, 0), (0, 1), (1, 0), (1, 1)):
                with self.subTest(skip_guards=skip, doctests=doctest_code, binary=binary_code):
                    events = []
                    argv = ["run_module_tests.py", "--godot-binary", "selected-missing-godot"]
                    if skip:
                        argv.append("--skip-guards")
                    def command(args, **kwargs):
                        events.append("auto-tree")
                        return binary_code, "", self.summary()
                    with contextlib.ExitStack() as stack:
                        stack.enter_context(mock.patch.object(sys, "argv", argv))
                        stack.enter_context(mock.patch.object(self.runner, "_run_runtime_validation_contract_guard", return_value=(True, [])))
                        stack.enter_context(mock.patch.object(self.runner, "_run_stringname_orphan_guard_step", return_value=None))
                        stack.enter_context(mock.patch.object(self.runner, "_configure_guard_self_tests"))
                        stack.enter_context(mock.patch.object(self.runner, "_run_guard_phase", return_value=None))
                        stack.enter_context(mock.patch.object(self.runner, "_test_runner_is_unavailable", return_value=True))
                        stack.enter_context(mock.patch.object(self.runner, "_build_module_test_runs", return_value=[]))
                        stack.enter_context(mock.patch.object(self.runner, "_lane_runs_missing_from_module_filters", return_value=[]))
                        stack.enter_context(mock.patch.object(self.runner, "_run_doctest_lanes",
                            side_effect=lambda *a: events.append("doctests") or doctest_code))
                        run = stack.enter_context(mock.patch.object(self.runner, "_run_command", side_effect=command))
                        output = stack.enter_context(contextlib.redirect_stdout(io.StringIO()))
                        result = self.runner.main()
                    self.assertEqual(events, ["doctests", "auto-tree"])
                    self.assertEqual(result, doctest_code or binary_code)
                    calls = [c for c in run.call_args_list if "test_build_auto_tree_binary.py" in str(c.args[0])]
                    self.assertEqual(len(calls), 1, "binary test not wired after doctests")
                    self.assertEqual(calls[0].kwargs["env"]["GODOT_BINARY"], "selected-missing-godot")
                    self.assertEqual(calls[0].kwargs["env"]["GS_REQUIRE_AUTO_TREE_BINARY"], "1")
                    self.assertIn("mode=binary-required", output.getvalue())
                    if binary_code == 0:
                        self.assertIn(f"Ran {self.expected} tests; OK; skipped=0", output.getvalue())

    def test_full_guard_phase_does_not_run_auto_tree_before_doctests(self):
        with mock.patch.object(self.runner, "_run_auto_tree_binary_tests") as binary, \
                mock.patch.object(self.runner, "_run_required_message_guards", return_value=1), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(self.runner._run_guard_phase(mock.Mock(), "off"), 1)
        binary.assert_not_called()

    def test_no_binary_selected_is_explicitly_not_run(self):
        self.runner._GUARD_GODOT_BINARY_OVERRIDE = "godot"
        self.runner._GUARD_GODOT_BINARY_EXPLICIT = False
        with mock.patch.dict("os.environ", {}, clear=True), \
                mock.patch.object(self.runner, "_run_command") as run:
            ok, messages = self.runner._run_auto_tree_binary_tests()
        self.assertTrue(ok)
        self.assertIn("mode=NOT_RUN", " ".join(messages))
        run.assert_not_called()

    def test_step_summary_never_reports_not_run_as_completed(self):
        # #1432: the step printed "completed" for NOT_RUN. Drive the real
        # no-binary route through the step, then the ran and failed routes.
        self.runner._GUARD_GODOT_BINARY_OVERRIDE = "godot"
        self.runner._GUARD_GODOT_BINARY_EXPLICIT = False
        with mock.patch.dict("os.environ", {}, clear=True), \
                mock.patch.object(self.runner, "_run_doctest_lanes", return_value=0), \
                mock.patch.object(self.runner, "_run_command") as run, \
                contextlib.redirect_stdout(io.StringIO()) as output:
            code = self.runner._run_doctests_and_auto_tree()
        run.assert_not_called()
        self.assertEqual(code, 0)
        self.assertIn("D2-4 producer tests NOT_RUN", output.getvalue())
        self.assertNotIn("completed", output.getvalue())
        for ok, expected, absent, expected_code in ((True, "D2-4 producer tests completed.", "NOT_RUN", 0),
                                                    (False, "D2-4 producer tests failed.", "completed", 1)):
            with self.subTest(ok=ok), \
                    mock.patch.object(self.runner, "_run_doctest_lanes", return_value=0), \
                    mock.patch.object(self.runner, "_run_auto_tree_binary_tests",
                                      return_value=(ok, ["D2-4 producer tests passed." if ok else "x"])), \
                    contextlib.redirect_stdout(io.StringIO()) as output:
                self.assertEqual(self.runner._run_doctests_and_auto_tree(), expected_code)
                self.assertIn(expected, output.getvalue())
                self.assertNotIn(absent, output.getvalue())


class StringNameOrphanGuardNotRunTests(unittest.TestCase):
    """#1563: a StringName orphan guard that did not run is never a pass.

    Before the fix a missing binary, an unspecified binary or a missing probe
    project emitted ``"passed": true`` with a ``fail_reason`` and returned
    None, so a consumer that reads ``passed`` saw a green guard that never ran.
    """

    ENV = ("GODOT_BINARY", "GS_STRINGNAME_ORPHAN_PROJECT", "GS_STRINGNAME_ORPHAN_THRESHOLD")

    def setUp(self):
        patcher = mock.patch.dict(os.environ, {}, clear=False)
        patcher.start()
        self.addCleanup(patcher.stop)
        for name in self.ENV:
            os.environ.pop(name, None)
        self.addCleanup(setattr, harness, "_GUARD_GODOT_BINARY_EXPLICIT", harness._GUARD_GODOT_BINARY_EXPLICIT)
        harness._GUARD_GODOT_BINARY_EXPLICIT = False

    def run_guard(self, godot, *, explicit=False, which=None):
        harness._GUARD_GODOT_BINARY_EXPLICIT = explicit
        with mock.patch.object(harness.shutil, "which", return_value=which),                 mock.patch.object(harness.subprocess, "run") as run,                 contextlib.redirect_stdout(io.StringIO()) as output:
            code = harness._run_stringname_orphan_guard_step(godot)
        lines = [line for line in output.getvalue().splitlines() if line.startswith("[GS-LIFETIME] ")]
        self.assertEqual(len(lines), 1, output.getvalue())
        return code, json.loads(lines[0][len("[GS-LIFETIME] "):]), run, output.getvalue()

    def assert_not_run(self, payload, fail_reason):
        self.assertIs(payload["passed"], False, payload)
        self.assertEqual(payload["status"], "not_run", payload)
        self.assertEqual(payload["fail_reason"], fail_reason, payload)
        self.assertEqual(payload["stringname_orphan_delta"], -1, payload)

    def test_unselected_missing_binary_is_an_advisory_not_run(self):
        # The guard-only lane: default `godot`, not on PATH, nothing selected.
        code, payload, run, output = self.run_guard("godot")
        self.assertIsNone(code)
        self.assert_not_run(payload, "binary_missing")
        self.assertIn("NOT_RUN", output)
        run.assert_not_called()

    def test_unspecified_binary_is_an_advisory_not_run(self):
        code, payload, run, _ = self.run_guard("")
        self.assertIsNone(code)
        self.assert_not_run(payload, "binary_unspecified")
        run.assert_not_called()

    def test_selected_missing_binary_fails_the_lane(self):
        missing = str(Path(tempfile.gettempdir()) / "gs-1563-no-such-godot.exe")
        code, payload, run, output = self.run_guard(missing, explicit=True)
        self.assertEqual(code, 1)
        self.assert_not_run(payload, "binary_missing")
        self.assertIn("FAILED", output)
        run.assert_not_called()
        # An exported GODOT_BINARY is a selection too.
        os.environ["GODOT_BINARY"] = missing
        code, payload, _, _ = self.run_guard(missing)
        self.assertEqual(code, 1)
        self.assert_not_run(payload, "binary_missing")

    def test_missing_probe_project_is_not_run_and_required_when_selected(self):
        with tempfile.TemporaryDirectory() as directory:
            os.environ["GS_STRINGNAME_ORPHAN_PROJECT"] = str(Path(directory) / "absent")
            code, payload, run, _ = self.run_guard(sys.executable, explicit=True)
            self.assertEqual(code, 1)
            self.assert_not_run(payload, "project_missing")
            run.assert_not_called()
            # Unselected default resolvable on PATH: still not a pass, but advisory.
            code, payload, run, _ = self.run_guard("godot", which=sys.executable)
            self.assertIsNone(code)
            self.assert_not_run(payload, "project_missing")
            run.assert_not_called()

    def test_a_run_that_passes_still_reports_passed(self):
        # The legal route: a selected binary that ran clean is a pass.
        harness._GUARD_GODOT_BINARY_EXPLICIT = True
        done = harness.subprocess.CompletedProcess(args=[], returncode=0, stdout="", stderr="")
        with mock.patch.object(harness.subprocess, "run", return_value=done) as run,                 contextlib.redirect_stdout(io.StringIO()) as output:
            code = harness._run_stringname_orphan_guard_step(sys.executable)
        run.assert_called_once()
        self.assertIsNone(code)
        line = next(line for line in output.getvalue().splitlines() if line.startswith("[GS-LIFETIME] "))
        payload = json.loads(line[len("[GS-LIFETIME] "):])
        self.assertIs(payload["passed"], True, payload)
        self.assertEqual(payload["status"], "passed", payload)
        self.assertEqual(payload["stringname_orphan_delta"], 0, payload)

    def test_emitter_refuses_not_run_with_passed_true(self):
        with self.assertRaises(ValueError), contextlib.redirect_stdout(io.StringIO()):
            harness._emit_stringname_orphan_lifetime_line(
                passed=True, delta=-1, threshold=5, fail_reason="x", status=harness.STRINGNAME_ORPHAN_STATUS_NOT_RUN
            )


if __name__ == "__main__":
    unittest.main(verbosity=2)
