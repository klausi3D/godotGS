#!/usr/bin/env python3
"""A red GPU harness batch names its failing cases and assertions in the log, however much is printed after them."""

from __future__ import annotations

import importlib.util
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

import yaml

ROOT = Path(__file__).resolve().parents[2]
#: Output of batch RoutePipelineSceneTree in run 51626488770, where the log named neither case nor assertion.
RED = (ROOT / "tests" / "ci" / "fixtures" / "gpu_harness_red_sample.txt").read_text(encoding="utf-8")
CASE = ("FAILED CASE: [GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] "
        "Depth pass culls the splats of a placed object by frustum, size and distance")
EXPECTED = [
    CASE,
    "  modules/gaussian_splatting/tests/test_shared_route_contracts.cpp:722: ERROR: CHECK( drawn.ready() ) is NOT correct!",
    "    values: CHECK( false )",
    "    logged: distance: the depth pass kept 8192 of 8192 splats, expected 4096 (active) after 749 frame(s) / 3002.9 ms of pumping",
]


def load():
    spec = importlib.util.spec_from_file_location("gpu_harness_failure_lines", ROOT / "tests" / "ci" / "run_gpu_harness.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


H = load()


def read(text: str, size: int = 7) -> list:
    reader, data = H.FailureLines(), text.encode("utf-8")
    for start in range(0, len(data), size):
        reader.feed(data[start:start + size])
    return reader.finish()


class ReadingTest(unittest.TestCase):
    def test_the_recorded_red_output(self) -> None:
        for size in (1, 7, 4096):
            self.assertEqual(read(RED, size), EXPECTED)
        self.assertEqual(read(RED.replace("\n", "\r\n")), EXPECTED)

    def test_a_message_is_not_a_failure(self) -> None:
        self.assertEqual(read(RED.replace("ERROR: CHECK", "MESSAGE: CHECK")), [])
        self.assertEqual(read("ERROR: an engine error\n   at: draw (servers/rendering.cpp:12)\n"), [])

    def test_other_forms(self) -> None:
        for line in (r"C:\godot\modules\test_a.cpp(12): ERROR: CHECK( a == b ) is NOT correct!",
                     "tests/test_a.h:12: FATAL ERROR: REQUIRE( a ) is NOT correct!",
                     "tests/test_a.h:12: ERROR: test case CRASHED: SIGSEGV - Segmentation violation signal"):
            for end in ("\n", ""):  # Without an end: the process died while it printed.
                self.assertEqual(read(f"TEST CASE:  one\n{line}{end}"), ["FAILED CASE: one", f"  {line}"])
        self.assertEqual(read(f"\x1b[0;33mTEST CASE:  one\x1b[0m\nt.h:1: \x1b[0;31mERROR: CHECK( a )\x1b[0m\n"),
                         ["FAILED CASE: one", "  t.h:1: ERROR: CHECK( a )"])

    def test_every_failing_case_is_named_once(self) -> None:
        failure = "t.h:{0}: ERROR: CHECK( {0} )\n  values: CHECK( {0} )\n\n"
        text = "TEST CASE:  one\n" + failure.format(1) + failure.format(2) + "=" * 79 + "\nTEST CASE:  two\nt.h:9: MESSAGE: fine\n\n" \
            + "=" * 79 + "\nTEST CASE:  three\n" + failure.format(3)
        self.assertEqual([line for line in read(text) if line.startswith("FAILED")], ["FAILED CASE: one", "FAILED CASE: three"])

    def test_the_amount_is_bounded_and_says_what_is_missing(self) -> None:
        text = "TEST CASE:  one\n" + "t.h:1: ERROR: CHECK( a )\n\n" * 300
        lines = read(text, 4096)
        self.assertEqual(len(lines), H.FAILURE_LINES_MAX + 1)
        self.assertEqual(lines[-1], "... and 201 more line(s)")
        reader = H.FailureLines()
        for _ in range(100):
            reader.feed(b"x" * 4096)
        self.assertLessEqual(len(reader._pending), 4096)
        self.assertEqual(len(read("t.h:1: ERROR: " + "y" * 9000 + "\n")[0]), H.FAILURE_LINE_LENGTH_MAX)


class BatchTest(unittest.TestCase):
    def run_batch(self, output: str, rc: int, github: str = "true"):
        """_run_batch with a real child process that prints `output`."""
        with tempfile.TemporaryDirectory() as folder:
            text, child, start = Path(folder) / "out.txt", Path(folder) / "child.py", subprocess.Popen
            text.write_text(output, encoding="utf-8", newline="\n")
            child.write_text("import sys\nsys.stdout.buffer.write(open(sys.argv[1], 'rb').read())\nsys.exit(int(sys.argv[2]))\n", encoding="utf-8")
            printed = io.StringIO()
            with mock.patch.object(H.subprocess, "Popen", lambda _args, **kw: start([sys.executable, str(child), str(text), str(rc)], **kw)), \
                    mock.patch.dict(os.environ, {"GITHUB_ACTIONS": github}), redirect_stdout(printed):
                return H._run_batch(Path("godot"), "Batch", ("x",), (), 60, []), printed.getvalue()

    def test_the_first_failure_survives_a_flood_after_it(self) -> None:
        head, tail = RED.split("[GS-GPU][CASE-ASSERT-AUDIT]")
        flood = "a line of a talkative test\n" * 8000
        result, printed = self.run_batch(head + flood + "[GS-GPU][CASE-ASSERT-AUDIT]" + tail, 1)
        self.assertGreater(len(flood), H.BUFFER_BYTES_MAX)
        self.assertNotIn("drawn.ready()", result.stdout_tail)
        self.assertEqual(result.failure_lines, EXPECTED)
        self.assertEqual(json.loads(json.dumps(result.to_dict()))["failure_lines"], EXPECTED)
        for line in EXPECTED:
            self.assertIn(f"[run_gpu_harness]    {line}\n", printed)
        self.assertIn("gpu-harness-visual-diffs", printed)
        self.assertEqual((result.rc, result.status, result.test_cases_failed, result.assertions_failed), (1, "FAILURE", 1, 1))

    def test_a_red_batch_without_an_assertion_says_so(self) -> None:
        _result, printed = self.run_batch("the driver went away\n", 139, github="")
        self.assertIn("no failing assertion in the output of this batch", printed)
        self.assertNotIn("artifact", printed)

    def test_a_green_batch_prints_nothing_more(self) -> None:
        result, printed = self.run_batch(RED.split("test_shared_route_contracts.cpp:666:")[0] + "[doctest] Status: SUCCESS!\n", 0)
        self.assertEqual((result.failure_lines, printed.count("\n")), ([], 2))


class UploadTest(unittest.TestCase):
    def test_the_report_is_uploaded_after_a_red_step(self) -> None:
        steps = yaml.safe_load((ROOT / ".github" / "workflows" / "baseline_qa.yml").read_text(encoding="utf-8"))["jobs"]["gpu-tests"]["steps"]
        found = [s for s in steps if "gpu_harness_report.json" in str(s.get("with", {}).get("path", ""))]
        self.assertEqual([s["with"]["name"] for s in found], ["gpu-harness-visual-diffs", "gpu-harness-recaptured-baselines"])
        for step in found:
            self.assertTrue(step["if"].startswith("always() && "), step["if"])


if __name__ == "__main__":
    unittest.main()
