#!/usr/bin/env python3
"""Every unittest wrapper of run_module_tests.py needs unittest's nonempty success footer (audit 2026-12-13, A4-5).

The GS-COMBINED-1 verdict wrapper passed on exit code 0 alone, while the GS-GAME-1 wrapper required
``Ran [1-9]... OK``. Exit 0 also describes a deleted ``unittest.main()``, zero discovered cases, all-skipped
cases and a script that returned before reaching unittest. The footer check now sits in ``_run_command``, which
every wrapper calls; these cases run REAL interpreter processes over constructed scripts (a unittest footer is
the producer's format, so it is produced here by unittest itself, never typed by hand) and drive the real
GS-COMBINED-1 and GS-GAME-1 wrappers over them.
"""

from __future__ import annotations

import importlib.util
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path
from unittest import mock


SCRIPT = Path(__file__).resolve().with_name("run_module_tests.py")


def _load_harness():
    spec = importlib.util.spec_from_file_location("run_module_tests_unittest_summary", SCRIPT)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load {SCRIPT}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


harness = _load_harness()


def _rejected_empty_run(out: str, err: str) -> bool:
    """Either rejection is a rejection: the runner's own diagnostic (exit 0 without a nonempty footer, Python < 3.12),
    or unittest's native one (Python >= 3.12 exits 5 with "NO TESTS RAN" for an empty or all-skipped run, which
    _run_command keeps as the failure it is). Review on PR #1687: Python 3.14 takes the second path."""
    text = out + "\n" + err
    return "unittest_summary_missing" in text or "NO TESTS RAN" in text

ONE_PASSING = """
import unittest

class T(unittest.TestCase):
    def test_one(self):
        self.assertTrue(True)
if __name__ == "__main__":
    unittest.main()
"""
ZERO_TESTS = """
import unittest
if __name__ == "__main__":
    unittest.main()
"""
ALL_SKIPPED = """
import unittest
class T(unittest.TestCase):
    @unittest.skip("not here")
    def test_one(self):
        self.assertTrue(True)
if __name__ == "__main__":
    unittest.main()
"""
ONE_PASS_ONE_SKIP = """
import unittest
class T(unittest.TestCase):
    def test_one(self):
        self.assertTrue(True)
    @unittest.skip("not here")
    def test_two(self):
        self.assertTrue(True)
if __name__ == "__main__":
    unittest.main()
"""
NO_MAIN = """
import unittest
class T(unittest.TestCase):
    def test_one(self):
        self.assertTrue(True)
"""
FAILING = """
import unittest
class T(unittest.TestCase):
    def test_one(self):
        self.assertTrue(False)
if __name__ == "__main__":
    unittest.main()
"""
GUARD_SCRIPT = """
import sys
print("guard passed")
sys.exit(0)
"""


class UnittestSummaryContract(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self._tmp.name)
        # No path-gated skip may hide a case here.
        self._skips = mock.patch.object(harness, "_SKIPPED_GUARD_SELF_TESTS", frozenset())
        self._skips.start()

    def tearDown(self) -> None:
        self._skips.stop()
        self._tmp.cleanup()

    def _script(self, name: str, body: str) -> Path:
        path = self.dir / name
        path.write_text(textwrap.dedent(body), encoding="utf-8")
        return path

    def _run(self, name: str, body: str, *flags: str) -> tuple[int, str, str]:
        return harness._run_command([sys.executable, *flags, str(self._script(name, body))], cwd=self.dir)

    def test_a_nonempty_passing_run_passes(self) -> None:
        code, _out, err = self._run("test_one.py", ONE_PASSING)
        self.assertEqual(code, 0, err)

    def test_zero_tests_is_red(self) -> None:
        code, _out, err = self._run("test_zero.py", ZERO_TESTS)
        self.assertNotEqual(code, 0)
        self.assertTrue(_rejected_empty_run(_out, err), err)

    def test_all_skipped_is_red(self) -> None:
        code, _out, err = self._run("test_skipped.py", ALL_SKIPPED)
        self.assertNotEqual(code, 0)
        self.assertTrue(_rejected_empty_run(_out, err), err)

    def test_a_platform_skip_next_to_a_pass_passes_the_generic_check(self) -> None:
        # Not a zero-test run: at least one test executed and passed (POSIX-only cases skip on Windows).
        code, _out, err = self._run("test_partly_skipped.py", ONE_PASS_ONE_SKIP)
        self.assertEqual(code, 0, err)

    def test_a_deleted_unittest_main_is_red(self) -> None:
        code, _out, err = self._run("test_no_main.py", NO_MAIN)
        self.assertNotEqual(code, 0)
        self.assertIn("unittest_summary_missing", err)

    def test_interpreter_flags_do_not_hide_the_script(self) -> None:
        code, _out, err = self._run("test_zero_flagged.py", ZERO_TESTS, "-B")
        self.assertNotEqual(code, 0)
        self.assertTrue(_rejected_empty_run(_out, err), err)

    def test_a_unittest_module_without_the_test_prefix_is_still_one(self) -> None:
        code, _out, err = self._run("contract_suite.py", ZERO_TESTS)
        self.assertNotEqual(code, 0)
        self.assertTrue(_rejected_empty_run(_out, err), err)

    def test_a_failing_run_keeps_its_own_exit_code(self) -> None:
        code, _out, err = self._run("test_failing.py", FAILING)
        self.assertEqual(code, 1)
        self.assertNotIn("unittest_summary_missing", err)

    def test_a_guard_script_is_judged_by_its_exit_code(self) -> None:
        code, out, err = self._run("check_something.py", GUARD_SCRIPT)
        self.assertEqual(code, 0, err)
        self.assertIn("guard passed", out)

    def test_a_path_gated_skip_stays_a_printed_skip(self) -> None:
        script = self._script("test_zero_gated.py", ZERO_TESTS)
        with mock.patch.object(harness, "_SKIPPED_GUARD_SELF_TESTS", frozenset({str(script.resolve())})), \
                mock.patch.object(harness, "_GUARD_SELF_TESTS_SKIPPED_LOG", []):
            code, out, _err = harness._run_command([sys.executable, str(script)], cwd=self.dir)
        self.assertEqual(code, 0)
        self.assertIn("SKIPPED", out)


class RealWrappersRequireTheFooter(unittest.TestCase):
    """The two wrappers the audit compared, driven over real zero-test and one-test scripts."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self._tmp.name)
        self.zero = self.dir / "test_zero.py"
        self.zero.write_text(textwrap.dedent(ZERO_TESTS), encoding="utf-8")
        self.one = self.dir / "test_one.py"
        self.one.write_text(textwrap.dedent(ONE_PASSING), encoding="utf-8")
        self._skips = mock.patch.object(harness, "_SKIPPED_GUARD_SELF_TESTS", frozenset())
        self._skips.start()

    def tearDown(self) -> None:
        self._skips.stop()
        self._tmp.cleanup()

    def test_gs_combined_1_wrapper_rejects_a_zero_test_run(self) -> None:
        with mock.patch.object(harness, "GS_COMBINED_1_VERDICT_TEST_SCRIPT", self.zero):
            ok, lines = harness._run_gs_combined_1_verdict_guard()
        self.assertFalse(ok, lines)
        self.assertTrue(_rejected_empty_run("\n".join(lines), ""), lines)

    def test_gs_combined_1_wrapper_rejects_a_partly_skipped_run(self) -> None:
        partly = self.dir / "test_partly_skipped.py"
        partly.write_text(textwrap.dedent(ONE_PASS_ONE_SKIP), encoding="utf-8")
        with mock.patch.object(harness, "GS_COMBINED_1_VERDICT_TEST_SCRIPT", partly):
            ok, lines = harness._run_gs_combined_1_verdict_guard()
        self.assertFalse(ok, lines)
        self.assertTrue(any("without skips" in line for line in lines), lines)

    def test_gs_combined_1_wrapper_accepts_a_nonempty_run(self) -> None:
        with mock.patch.object(harness, "GS_COMBINED_1_VERDICT_TEST_SCRIPT", self.one):
            ok, lines = harness._run_gs_combined_1_verdict_guard()
        self.assertTrue(ok, lines)

    def test_gs_game_1_wrapper_rejects_a_zero_test_run(self) -> None:
        with mock.patch.object(harness, "GS_GAME_1_VERDICT_TEST_SCRIPT", self.zero), \
                mock.patch.object(harness, "GS_GAME_1_CONTRACT_TEST_SCRIPT", self.one):
            ok, lines = harness._run_gs_game_1_tests()
        self.assertFalse(ok, lines)


class EveryWrappedTestScriptIsAUnittestScript(unittest.TestCase):
    """Derived coverage: every test_*.py the runner names is recognised as a unittest script by the check.

    If a wrapper names a test script the detector would not classify (a renamed file without the prefix and
    without a unittest import), its zero-test run would pass on exit 0 again; this case fails first.
    """

    def test_every_named_test_script_is_classified(self) -> None:
        scripts: list[Path] = []
        for name in dir(harness):
            value = getattr(harness, name)
            values = value if isinstance(value, tuple) else (value,)
            for item in values:
                if isinstance(item, Path) and item.suffix == ".py" and item.name.startswith("test_"):
                    scripts.append(item)
        self.assertGreater(len(scripts), 20, "the runner's test-script constants were not found")
        unclassified = [
            str(path) for path in scripts if harness._unittest_script_of([sys.executable, str(path)]) is None
        ]
        self.assertEqual(unclassified, [])


if __name__ == "__main__":
    unittest.main()
