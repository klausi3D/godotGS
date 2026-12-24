#!/usr/bin/env python3
"""The machine-state recording of GS-COMBINED-1 (#1835) says what it does not know, and never touches the measured run."""

from __future__ import annotations

import importlib.util
import io
import json
import os
import sys
import tempfile
import time
import unittest
from contextlib import redirect_stdout
from datetime import datetime, timezone
from pathlib import Path
from unittest import mock

import yaml

ROOT = Path(__file__).resolve().parents[2]


def load(path: Path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[path.stem] = module
    spec.loader.exec_module(module)
    return module


STATE = load(ROOT / "tests" / "runtime" / "gs_combined_1_gpu_state.py")
ROW = "1905, 9501, 61, 210.50, 320.00, 97, 2100, P2, 0x0000000000000004\n"


def record(output: Path, seconds: float = 0.1, **sources) -> dict:
    ticks = iter(range(0, 10**9, 100))
    options = {"gpu": lambda: STATE.parse_gpu(ROW), "cpu": lambda: (lambda t: (t, t // 2, t // 10))(next(ticks)),
               "processes": lambda: {"processes": []}, "interval": 0.01, "process_interval": 0.01, **sources}
    with STATE.Recorder(output, **options):
        time.sleep(seconds)
    return json.loads(output.read_text(encoding="utf-8"))


class RecorderTest(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.output = Path(folder.name) / "A" / "gpu_state.json"

    def test_all_sources_are_recorded_with_time(self) -> None:
        before = time.time()
        state = record(self.output)
        for name, source in state["sources"].items():
            self.assertEqual(source["state"], "recorded", name)
            self.assertTrue(all(before - 1 <= s["unix_time"] <= time.time() + 1 for s in source["samples"]), name)
        self.assertEqual(state["sources"]["gpu"]["samples"][0]["graphics_mhz"], 1905.0)
        self.assertEqual(state["sources"]["cpu"]["samples"][0]["steal_percent"], 10.0)
        self.assertEqual(state["sources"]["cpu"]["samples"][0]["busy_percent"], 40.0)
        text = STATE.describe(state)
        self.assertIn("1905 to 1905 MHz", text)
        self.assertIn("0x0000000000000004", text)
        self.assertNotIn("not recorded", text)

    def test_a_source_that_fails_is_not_recorded_and_ends_nothing(self) -> None:
        def broken():
            raise RuntimeError("nvidia-smi exited 9: no driver")
        state = record(self.output, gpu=broken, processes=broken)
        self.assertEqual(state["sources"]["gpu"]["state"], "not_recorded")
        self.assertIn("no driver", state["sources"]["gpu"]["first_error"])
        text = STATE.describe(state)
        self.assertIn("- gpu: **not recorded** (RuntimeError: nvidia-smi exited 9: no driver)", text)
        self.assertIn("- gpu_processes: **not recorded**", text)
        self.assertNotIn("none with a share", text)

    def test_a_source_that_stops_shows_the_gap(self) -> None:
        calls = []

        def once():
            calls.append(1)
            if len(calls) > 1:
                raise RuntimeError("gone")
            return STATE.parse_gpu(ROW)
        source = record(self.output, seconds=0.4, gpu=once)["sources"]["gpu"]
        self.assertEqual((source["state"], len(source["samples"])), ("recorded", 1))
        self.assertGreater(source["failed_samples"], 0)
        self.assertGreaterEqual(source["largest_gap_sec"], 0.3)

    def test_an_error_of_the_measured_run_comes_through(self) -> None:
        with self.assertRaisesRegex(KeyError, "from the run"):
            with STATE.Recorder(self.output, gpu=lambda: {}, cpu=lambda: (0, 0, 0), processes=lambda: {"processes": []}):
                raise KeyError("from the run")

    def test_an_output_that_cannot_be_written_is_a_warning(self) -> None:
        self.output.parent.parent.joinpath("A").write_text("a file, not a folder", encoding="utf-8")
        printed = io.StringIO()
        with redirect_stdout(printed), STATE.Recorder(self.output, gpu=lambda: {}, cpu=lambda: (0, 0, 0), processes=lambda: {"processes": []}):
            pass
        self.assertIn("::warning title=GS-COMBINED-1 machine state not recorded", printed.getvalue())


class ReadingTest(unittest.TestCase):
    def test_a_missing_value_is_none_and_not_zero(self) -> None:
        sample = STATE.parse_gpu(ROW.replace("210.50", "[N/A]").replace("P2", "[N/A]"))
        self.assertIsNone(sample["power_w"])
        self.assertIsNone(sample["pstate"])
        self.assertEqual(sample["temperature_c"], 61.0)

    def test_unreadable_output_is_an_error(self) -> None:
        for text in ("", ROW + ROW, "1905, 9501\n", ", ".join(["[N/A]"] * len(STATE.GPU_FIELDS))):
            with self.subTest(text=text), self.assertRaises(ValueError):
                STATE.parse_gpu(text)

    def test_proc_stat(self) -> None:
        def read(text: str):
            with mock.patch.object(STATE.Path, "read_text", return_value=text):
                return STATE.read_cpu()
        # user nice system idle iowait irq softirq steal guest guest_nice
        self.assertEqual(read("cpu  10 1 5 70 4 2 3 5 9 9\ncpu0 1 1 1 1\n"), (100, 74, 5))
        with self.assertRaisesRegex(ValueError, "without a steal column"):
            read("cpu  10 1 5 70\n")
        with self.assertRaisesRegex(ValueError, "no CPU ticks"):
            STATE.cpu_sample((100, 74, 5), (100, 74, 5))

    def test_processes_come_from_the_shared_parser(self) -> None:
        header = "# gpu   pid  type  sm  mem  enc  dec  command\n"
        for body, expected in (("    0  4242  G  88  3  -  -  godot\n", [4242]), ("    0  -  -  -  -  -  -  -\n", [])):
            with mock.patch.object(STATE, "_run", return_value=header + body):
                self.assertEqual([p["pid"] for p in STATE.read_processes()["processes"]], expected)
        with mock.patch.object(STATE, "_run", return_value=""), self.assertRaises(ValueError):
            STATE.read_processes()


def job(name, start, end, runner="ci-cpu-1", steps=()):
    return {"name": name, "runner_name": runner, "started_at": start, "completed_at": end, "steps": list(steps)}


def at(minute: str) -> str:
    return f"2026-12-24T13:{minute}Z"


class ClockNoteTest(unittest.TestCase):
    def note(self, *samples, p1=2.0472):
        state = {"sources": {"gpu": {"samples": [{"unix_time": t, "graphics_mhz": mhz} for t, mhz in samples]}}}
        return STATE.clock_note(state, {"frames": [{"unix_time": 10.0}, {"unix_time": 14.0}]}, p1)

    def test_a_clock_that_falls_is_named(self) -> None:
        """The clocks of variant A in run 51623463667."""
        text = self.note((10.6, 1965.0), (11.6, 1965.0), (12.7, 1620.0), (13.7, 1575.0))
        self.assertIn("P1 2.05 ms at 1575 to 1965 MHz (4 samples within the timed frames): **clock not stable**, it varied by 20 %", text)

    def test_the_limit(self) -> None:
        self.assertNotIn("not stable", self.note((10.0, 2000.0), (14.0, 1940.0)))
        self.assertIn("not stable", self.note((10.0, 2000.0), (14.0, 1939.0)))

    def test_only_samples_within_the_timed_frames_count(self) -> None:
        self.assertNotIn("not stable", self.note((9.9, 210.0), (10.6, 1950.0), (12.0, 1950.0), (14.1, 975.0)))

    def test_too_few_samples_are_not_a_stable_clock(self) -> None:
        for samples in ((), ((9.0, 1950.0), (15.0, 1950.0)), ((11.0, 1950.0),), ((11.0, None), (12.0, 1950.0))):
            text = self.note(*samples)
            self.assertIn("**clock not known**", text)
            self.assertNotIn("no change", text)
        self.assertIn("P1 (no value)", self.note(p1=None))


class NeighboursTest(unittest.TestCase):
    """Measured 13:21:26 to 13:22:55, the first attempt of run 51591163542."""

    def answers(self, others, conclusion="failure"):
        step = {"name": STATE.MEASURING_STEP, "started_at": at("21:26"), "completed_at": at("22:55"), "conclusion": conclusion}
        measuring = [job(STATE.MEASURING_JOB, at("20:41"), at("23:01"), "gpu-linux-3080", [step])]

        def api(path: str):
            if "/attempts/2/jobs" in path:
                items, key = measuring, "jobs"
            elif "/actions/runs?" in path:
                self.assertIn("created=%3E%3D2026-12-23T13:21:26Z", path)
                items, key = [{"id": 7, "name": "Fly-through", "status": "in_progress", "updated_at": at("00:00")},
                              {"id": 8, "name": "Old", "status": "completed", "updated_at": at("01:00")}], "workflow_runs"
            elif "/runs/7/jobs" in path:
                items, key = others, "jobs"
            else:
                raise AssertionError(f"unexpected request {path}")
            return {"total_count": len(items), key: items}
        return api

    def names(self, *others):
        return [j["job"] for j in STATE.neighbours(self.answers(list(others)), "o/r", "1", "2")["jobs"]]

    def test_only_overlapping_jobs_of_the_cpu_runner_count(self) -> None:
        self.assertEqual(self.names(
            job("until 22:08", at("14:38"), at("22:08")), job("still running", at("22:40"), None),
            job("around", at("10:00"), at("30:00")), job("before", at("10:00"), at("21:26")), job("after", at("22:55"), at("30:00")),
            job("other runner", at("21:30"), at("22:00"), "gpu-linux-3080"), job("waiting", None, None, None)),
            ["around", "until 22:08", "still running"])

    def test_a_list_is_read_to_its_end_or_not_at_all(self) -> None:
        def pages(total: int):
            return lambda path: {"total_count": total, "jobs": [path] * min(100, max(0, total - 100 * (int(path.split("&page=")[1]) - 1)))}
        self.assertEqual(len(STATE._pages(pages(250), "x", "jobs")), 250)
        with self.assertRaisesRegex(RuntimeError, "more than 10 pages"):
            STATE._pages(pages(1001), "x", "jobs")

    def main(self, api) -> tuple:
        printed = io.StringIO()
        with tempfile.TemporaryDirectory() as folder:
            summary = Path(folder) / "summary.md"
            env = {"GITHUB_REPOSITORY": "o/r", "GITHUB_RUN_ID": "1", "GITHUB_RUN_ATTEMPT": "2", "GITHUB_STEP_SUMMARY": str(summary)}
            with mock.patch.dict(os.environ, env), redirect_stdout(printed):
                self.assertEqual(STATE.main(["neighbours"], api), 0)
            return printed.getvalue(), summary.read_text(encoding="utf-8")

    def test_none_is_only_said_after_looking(self) -> None:
        printed, summary = self.main(self.answers([]))
        self.assertIn("none.", summary)
        self.assertNotIn("NOT DETERMINED", printed + summary)

        def refuse(path: str):
            raise RuntimeError("HTTP 403")
        for api in (refuse, self.answers([], conclusion="skipped")):
            printed, summary = self.main(api)
            self.assertIn("::warning", printed)
            self.assertIn("NOT DETERMINED", summary)
            self.assertNotIn("none.", summary)


class WiringTest(unittest.TestCase):
    def test_the_workflow_names_what_the_script_looks_for(self) -> None:
        jobs = yaml.safe_load((ROOT / ".github" / "workflows" / "gs_combined_1.yml").read_text(encoding="utf-8"))["jobs"]
        gpu = jobs["gs-combined-1-gpu"]
        self.assertEqual(gpu["name"], STATE.MEASURING_JOB)
        self.assertIn(STATE.MEASURING_STEP, [step.get("name") for step in gpu["steps"]])
        beside = jobs["measurement-neighbours"]
        self.assertEqual((beside["runs-on"], beside["permissions"]), ("ubuntu-latest", {"contents": "read", "actions": "read"}))
        self.assertNotIn("measurement-neighbours", jobs["gs-combined-1"]["needs"])

    def test_the_harness_stamps_every_frame(self) -> None:
        harness = (ROOT / "tests" / "runtime" / "gs_combined_1_harness.gd").read_text(encoding="utf-8")
        self.assertEqual(harness.count('"unix_time": Time.get_unix_time_from_system()'), 1)

    def test_the_runner_records_both_variants_and_keeps_their_result(self) -> None:
        runtime = load(ROOT / "tests" / "runtime" / "run_runtime_validation.py")
        with tempfile.TemporaryDirectory() as folder:
            seen = []

            def run(name, command, *, cwd, timeout):
                self.assertFalse(stale.exists(), "the recording of an earlier run is still there")
                seen.append((name, timeout))
                return "the result"
            with mock.patch.object(runtime, "GS_COMBINED_1_OUTPUT", Path(folder)), mock.patch.object(runtime, "run_command", run):
                for name, variant in runtime.GS_COMBINED_1_SCENARIOS.items():
                    stale = Path(folder) / variant / "gpu_state.json"
                    stale.parent.mkdir()
                    stale.write_text("{}", encoding="utf-8")
                    self.assertEqual(runtime._run_gs_combined_1(name, ["godot"], timeout=9), "the result")
                    self.assertEqual(json.loads(stale.read_text(encoding="utf-8"))["schema"], STATE.SCHEMA)
                    (stale.parent / "record.json").write_text('{"frames": [{"unix_time": 1.0}]}', encoding="utf-8")
                    (stale.parent / "verdict.json").write_text('{"assertions": {"P1": {"detail": {"measured_ms": 1.5}}}}', encoding="utf-8")
                    text = runtime._gs_combined_1_machine_state(stale.parent)
                    self.assertIn("P1 1.50 ms, **clock not known**", text)
                    self.assertIn("Machine state during this variant", text)
            self.assertEqual(seen, [(name, 9) for name in runtime.GS_COMBINED_1_SCENARIOS])
            self.assertIn("**not recorded**", runtime._gs_combined_1_machine_state(Path(folder) / "missing"))

    def test_run_gd_tests_takes_the_recorded_way(self) -> None:
        runtime = load(ROOT / "tests" / "runtime" / "run_runtime_validation.py")
        ways = []
        names = [*runtime.GS_COMBINED_1_SCENARIOS, "Another Scenario"]
        config = mock.Mock(allow_skip_tests=[], timeout=9, mode="gpu-vulkan", fail_on_skip=True)
        with mock.patch.multiple(
                runtime, _resolve_selected_gd_test_map=lambda *_: {name: Path("x.gd") for name in names},
                _godot_binary_is_available=lambda _: None, _build_godot_command=lambda *_: ["godot"],
                _run_gs_combined_1=lambda name, *_a, **_k: ways.append(("recorded", name)),
                run_command=lambda name, *_a, **_k: ways.append(("plain", name)), _classify_result=lambda *_a, **_k: None), \
                redirect_stdout(io.StringIO()):
            runtime.run_gd_tests(config, [], [])
        self.assertEqual(ways, [("recorded", names[0]), ("recorded", names[1]), ("plain", names[2])])


if __name__ == "__main__":
    unittest.main()
