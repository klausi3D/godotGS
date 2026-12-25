#!/usr/bin/env python3
"""Forcing controls (ADR 8.5): each control's tuple, the harness-failure rule, the wiring.

Input is the captured Tier A run of the HLOD arm (`fixtures/b1_hlod_*/`, see the README there) with
its control flights. Every control is also shown to be INVALID without its forcing, so none can pass
by construction.

Run directly or through ``python tests/ci/run_module_tests.py --guard-only``.
"""

from __future__ import annotations

import contextlib
import copy
import gzip
import io
import json
import re
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from pathlib import Path
from typing import Optional

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE))

import dispatch_lane as lane  # noqa: E402
import flythrough_controls as fc  # noqa: E402
import flythrough_verdict as fv  # noqa: E402
import run_probe as rp  # noqa: E402
from test_flythrough_verdict import _hlod_inputs, drop_window  # noqa: E402

def _judge(mutate=lambda world: None, result=lambda r: None, cid: str = "H-coarse") -> dict:
    """The captured flight of one control, judged after one change to its summary or its gate verdict."""
    summary = _hlod_run(cid)
    mutate(summary["worlds"]["A"])
    verdict = fv.evaluate(fv.load_thresholds(), fc.THRESHOLDS_TIER, "hlod", dict(_hlod_inputs(), summary=summary))
    result(verdict)
    return fc.judge(cid, verdict)


class Tuples(unittest.TestCase):
    def test_the_captured_flight_passes_and_a_wrong_reason_does_not(self) -> None:
        self.assertEqual(_judge()["status"], "PASS")
        for change in ({"reason": "other_code: x"}, {"status": fv.FAIL}):
            def result(verdict: dict) -> None:
                next(r for r in verdict["entries"] if r["id"] == "V9h-evictions").update(change)
            self.assertEqual(_judge(result=result)["status"], fv.INVALID, change)

    def test_another_entry_without_its_signal_makes_the_control_invalid(self) -> None:
        rec = _judge(lambda w: w["rss"].update(peak_rss_bytes={"status": "MISSING", "value": None, "reason": "no VmHWM"}))
        self.assertEqual(rec["status"], fv.INVALID)
        self.assertTrue(any(n.startswith("G4") for n in rec["not_evaluable"]), rec)

    def test_g10_without_drop_telemetry_is_not_evaluable_and_drops_are(self) -> None:
        """#1393: without the drop telemetry nothing is certified; measured drops (G10 FAIL from present signals) are evidence."""
        rec = _judge(lambda w: w["flythrough"]["passes"][0].pop("overlap_drops_checkpoints"))
        self.assertEqual(rec["status"], fv.INVALID)
        self.assertTrue(any(n.startswith("G10") for n in rec["not_evaluable"]), rec)
        dropped = _judge(lambda w: w["flythrough"]["passes"][0].update(overlap_drops_checkpoints=drop_window(drops=1)))
        self.assertEqual(dropped["status"], "PASS")

    def test_an_entry_without_a_classification_is_not_evaluable(self) -> None:
        """The controls read the structured field, never the reason text; no field fails closed."""
        rec = _judge(result=lambda verdict: next(r for r in verdict["entries"] if r["id"] == "G4").pop("evidence"))
        self.assertEqual(rec["status"], fv.INVALID)
        self.assertTrue(any(n.startswith("G4") for n in rec["not_evaluable"]), rec)

    def test_reason_code(self) -> None:
        self.assertEqual(fc.reason_code("not_streaming: 0 evictions"), "not_streaming")
        self.assertEqual(fc.reason_code("MISSING: x"), "MISSING")
        self.assertEqual(fc.reason_code(None), "")

    def test_no_control_is_not_run_never_pass(self) -> None:
        self.assertEqual(fc.combine([])[0], fv.NOT_RUN)


def _runner_writing(summaries: dict, code: int = 2):
    calls = []

    def runner(cmd, **kwargs):
        calls.append(cmd)
        out = Path(cmd[cmd.index("--out") + 1])
        cid = cmd[cmd.index("--control") + 1]
        if cid in summaries:
            out.mkdir(parents=True, exist_ok=True)
            (out / "summary.json").write_text(json.dumps(summaries[cid]), encoding="utf-8")
        return subprocess.CompletedProcess(cmd, code)

    return runner, calls


class Producer(unittest.TestCase):
    def test_the_driver_injects_after_the_checkpoint(self) -> None:
        gd = (HERE / "probe_world.gd").read_text(encoding="utf-8")
        self.assertIn("await _maybe_inject(str(seg[\"checkpoint\"]), pass_index)", gd)
        self.assertIn('ProjectSettings.emit_signal("settings_changed")', gd.split("func _maybe_inject", 1)[1])


DOCTEST_FIXTURES = ROOT / "tests" / "ci" / "fixtures"


def _captured_doctest(name: str) -> str:
    """Verbatim stdout of a real doctest run (tests/ci/fixtures, captured for #817 and the GPU harness)."""
    return (DOCTEST_FIXTURES / name).read_text(encoding="utf-8")


# The positive input is CAPTURED from the producer, not constructed: the verbatim stdout of
#   bin/godot.linuxbsd.editor.x86_64 --headless --test "--test-case=<fc.DOCTEST['C-thrash']['case']>"
# on the release-tests binary (dev_build=no tests=yes) built from ccccd7b5880dcd86076ae6f294ffa9a8cc6da6e4,
# from GPU lane run 42827730602 (artifact beyond-vram-flythrough-A-42827730602-1, logs/doctest_C-thrash.log,
# sha256 2a55edcace328f6f2776347920b26371a63641bb134b47e631ff3aa444b49c2b). The lane judged it PASS with
# 6 assertions. Re-capture it from a lane run if the producer changes; never type it out.
C_THRASH_CAPTURE = "doctest_c_thrash_release_tests_sample.txt"


def _one_case(text: str, failed: int = 0, assertions: int = 6) -> str:
    """A MUTATION for negative cases only: the summary lines rewritten to a one-case run's counts."""
    text = re.sub(r"\[doctest\] test cases:[^\n]*",
                  f"[doctest] test cases: 1 | {1 - failed} passed | {failed} failed | 2186 skipped", text)
    text = re.sub(r"\[doctest\] assertions:[^\n]*",
                  f"[doctest] assertions: {assertions} | {assertions - failed} passed | {failed} failed |", text)
    return re.sub(r"\[doctest\] Status: \w+", f"[doctest] Status: {'FAILURE' if failed else 'SUCCESS'}!", text)


class DoctestProofs(unittest.TestCase):
    CASE = fc.DOCTEST["C-thrash"]["case"]

    def judge(self, text: str, rc: int = 0) -> dict:
        return fc.judge_doctest("C-thrash", self.CASE, rc, text)

    def test_captured_outputs_never_pass(self) -> None:
        """Real producer output: 9 cases with self-skips, 3 cases with zero-assert skips. Neither is one proof."""
        for name in ("doctest_env_skip_sample.txt", "gpu_harness_zero_assert_sample.txt"):
            rec = self.judge(_captured_doctest(name))
            self.assertEqual(rec["status"], fv.INVALID, name)
            self.assertIn("needs exactly this one", rec["reason"])

    def test_the_capture_has_the_shape_it_claims(self) -> None:
        real = _captured_doctest(C_THRASH_CAPTURE)
        self.assertIn("[doctest] test cases: 1 | 1 passed | 0 failed | 2667 skipped", real)
        self.assertIn("[doctest] assertions: 6 | 6 passed | 0 failed |", real)
        self.assertIn("[doctest] Status: SUCCESS!", real)
        self.assertNotIn("Skipping test", real)

    def test_the_captured_passing_run_passes_and_every_other_shape_does_not(self) -> None:
        real = _captured_doctest(C_THRASH_CAPTURE)
        rec = self.judge(real)
        self.assertEqual(rec["status"], "PASS", rec)
        self.assertEqual((rec["assertions"], rec["cases_run"], rec["cases_passed"]), (6, 1, 1), rec)
        # Negative cases: mutations of the real capture (constructed on purpose, never a positive input).
        self.assertEqual(self.judge(real, rc=1)["status"], fv.FAIL)
        self.assertEqual(self.judge(_one_case(real, failed=1), rc=1)["status"], fv.FAIL)
        self.assertEqual(self.judge(_one_case(real, assertions=0))["status"], fv.INVALID)
        self.assertEqual(self.judge(real.replace("test cases: 1 |", "test cases: 2 |"))["status"], fv.INVALID,
                         "two cases are not this one proof")
        self.assertEqual(self.judge(_one_case(_captured_doctest("gpu_harness_zero_assert_sample.txt")))["status"],
                         fv.INVALID, "a self-skip counted as passed is not a proof")
        self.assertEqual(self.judge("")["status"], fv.INVALID)
        self.assertEqual(self.judge(real.split("[doctest] Status")[0])["status"], fv.INVALID, "truncated summary")

    def test_combine(self) -> None:
        self.assertEqual(fc.combine_doctests([])[0], fv.NOT_RUN)
        ok, bad, broken = {"proof": "a", "status": "PASS"}, {"proof": "b", "status": fv.FAIL, "reason": "x"}, \
            {"proof": "c", "status": fv.INVALID, "reason": "y"}
        self.assertEqual(fc.combine_doctests([ok])[0], "PASS")
        self.assertEqual(fc.combine_doctests([ok, bad])[0], fv.FAIL)
        self.assertEqual(fc.combine_doctests([ok, bad, broken])[0], fv.INVALID)
        self.assertEqual(fc.combine_doctests([ok, {"proof": "d"}])[0], fv.INVALID)

    def test_every_case_is_defined_once_by_exact_name_and_needs_no_gpu(self) -> None:
        for proof, spec in fc.DOCTEST.items():
            source = (ROOT / spec["file"]).read_text(encoding="utf-8")
            self.assertEqual(source.count(f'TEST_CASE("{spec["case"]}")'), 1, proof)
            self.assertFalse(set("*?,") & set(spec["case"]), "a wildcard or a comma would widen the filter")
            self.assertNotIn("RequiresGPU", spec["case"])
        self.assertTrue({"G7", "G8", "G9", "G3", "G2a"} <= set(fc.DOCTEST_ABSENT))
        self.assertFalse(set(fc.DOCTEST) & set(fc.DOCTEST_ABSENT))

    def step(self, binary: Path, output: Optional[str], rc: int = 0, raise_exc: Optional[Exception] = None):
        calls = []

        def runner(cmd, **kw):
            calls.append(cmd)
            if raise_exc is not None:
                raise raise_exc
            kw["stdout"].write(output)
            return subprocess.CompletedProcess(cmd, rc)

        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()):
            out = Path(tmp) / "out"
            if binary.name == "godot":
                binary = Path(tmp) / "godot"
                binary.write_text("", encoding="utf-8")
            code = lane.doctest_proofs(binary, out, runner=runner)
            record = json.loads((out / "steps" / "doctest_proofs.json").read_text(encoding="utf-8"))
        return code, record, calls

    def test_the_step_runs_each_case_by_name_on_the_binary(self) -> None:
        code, record, calls = self.step(Path("godot"), _captured_doctest(C_THRASH_CAPTURE))
        self.assertEqual(code, lane.EXIT_OK, record)
        self.assertEqual(calls[0][1:], ["--headless", "--test", f"--test-case={self.CASE}"])
        self.assertEqual(record["data"]["verdict"], "PASS")
        self.assertEqual(record["data"]["proofs"][0]["assertions"], 6)
        self.assertIn("G7", record["data"]["absent"])
        code, record, _ = self.step(Path("godot"), _captured_doctest("doctest_env_skip_sample.txt"))
        self.assertEqual(code, lane.EXIT_INVALID)
        code, record, _ = self.step(Path("godot"), None, raise_exc=subprocess.TimeoutExpired("godot", 900))
        self.assertEqual((code, record["status"]), (lane.EXIT_INVALID, "INVALID"))

    def test_no_binary_is_not_run(self) -> None:
        for binary in (Path("does-not-exist"), Path("")):
            code, record, calls = self.step(binary, "")
            self.assertEqual((code, record["status"], calls), (lane.EXIT_NOT_RUN, "NOT_RUN", []))
            self.assertIn("no release-tests binary", record["reason"])

    def test_the_workflow_runs_the_proofs_on_the_installed_binary_in_every_mode(self) -> None:
        text = (ROOT / ".github" / "workflows" / "beyond_vram_flythrough.yml").read_text(encoding="utf-8")
        job = text[text.index("\n  flythrough:\n"):]
        step = job[job.index("- name: Doctest proofs"):]
        step = step[:step.index("\n      - name:", 1)]
        self.assertIn('dispatch_lane.py doctest-proofs --godot-binary "${{ steps.godot_bin.outputs.path }}"', step)
        self.assertNotIn("continue-on-error", step)
        self.assertLess(job.index("dispatch_lane.py build-info "), job.index("dispatch_lane.py doctest-proofs "))
        self.assertIn("doctest_proofs", lane.STEP_NAMES)
        self.assertIn("dev_build=no tests=yes", text[:text.index("jobs:")])


class Wiring(unittest.TestCase):
    def test_the_lane_records_the_controls_step(self) -> None:
        self.assertIn("controls", lane.STEP_NAMES)
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            out, cw = Path(tmp) / "out", Path(tmp) / "map.json"
            cw.write_text(json.dumps({"admission": {"id": "1:1", "arm": "hlod"}, "cache_root": tmp, "worlds": {"A": "tree"},
                                      "source_manifests": {"A": "source"}}), encoding="utf-8")
            runner, _ = _runner_writing({}, code=2)
            for admission, code in (("2:1", lane.EXIT_NOT_RUN), ("1:1", lane.EXIT_INVALID)):
                self.assertEqual(lane.controls(ROOT, Path("godot"), out, cw, admission, runner=runner,
                                               lock=lambda *a: contextlib.nullcontext()), code)
            record = json.loads((out / "steps" / "controls.json").read_text(encoding="utf-8"))
            self.assertTrue((out / "controls" / fc.CONTROLS_FILE).is_file())
        self.assertEqual(sorted(c["control"] for c in record["data"]["controls"]), sorted(fc.HLOD_CONTROLS))

    def test_the_workflow_runs_the_controls_after_the_cold_probe(self) -> None:
        text = (ROOT / ".github" / "workflows" / "beyond_vram_flythrough.yml").read_text(encoding="utf-8")
        controls = text.index("dispatch_lane.py controls ")
        self.assertLess(text.index("dispatch_lane.py probe "), controls)
        self.assertLess(controls, text.index("runner_gpu_contention.py postflight", controls))

    def test_this_test_runs_in_the_guard_lane(self) -> None:
        text = (ROOT / "tests" / "ci" / "run_module_tests.py").read_text(encoding="utf-8")
        self.assertIn('"test_flythrough_controls.py"', text)


def _hlod_run(control: Optional[str]) -> dict:
    """What the control's own probe wrote in run 51779591857, or the main flight's summary for None."""
    if control is None:
        return copy.deepcopy(_hlod_inputs()["summary"])
    with gzip.open(HERE / "fixtures" / f"b1_hlod_{control[2:]}" / "summary.json.gz", "rt", encoding="utf-8") as handle:
        return json.load(handle)


class HlodControls(unittest.TestCase):
    def run_all(self, summary_for, code: int = 0, resident: int = 100, warmed: Optional[list] = None) -> dict:
        def runner(cmd, **_kw):
            cid = cmd[cmd.index("--control") + 1]
            summary = summary_for(cid)
            if summary is not None:
                summary["control"] = {"id": cid}
                (Path(cmd[cmd.index("--out") + 1]) / "summary.json").write_text(json.dumps(summary), encoding="utf-8")
            return subprocess.CompletedProcess(cmd, code)
        with tempfile.TemporaryDirectory() as tmp:
            tree = Path(tmp) / "tree"
            tree.mkdir()
            (tree / "world.gsplatworld").write_bytes(b"x")
            return fc.run_hlod_controls(["probe"], tree, Path(tmp) / "out", _hlod_inputs(), runner=runner,
                                        residency_probe=lambda path: (resident, 100),
                                        warm=lambda files: (warmed if warmed is not None else []).append([p.name for p in files]) or 1)

    def test_each_control_fires_its_tuple(self) -> None:
        rep = self.run_all(_hlod_run)
        self.assertEqual(rep["verdict"], "PASS", rep["reason"])
        self.assertEqual([r["control"] for r in rep["controls"]], ["H-dark", "H-starve", "H-coarse", "H-settings", "H-warm"])
        self.assertTrue(all(r["forced"] is True for r in rep["controls"]))

    def test_only_h_warm_reads_the_tree_and_a_cold_or_unmeasured_tree_makes_it_invalid(self) -> None:
        warmed: list = []
        self.assertEqual(self.run_all(_hlod_run, warmed=warmed)["verdict"], "PASS")
        self.assertEqual(warmed, [["world.gsplatworld"]])
        cold = {r["control"]: r for r in self.run_all(_hlod_run, resident=1)["controls"]}
        self.assertEqual({c for c, r in cold.items() if r["status"] != "PASS"}, {"H-warm"})
        # A broken measurement: no page resident although the tree was read, and a flight that then read nothing from the disk.
        # The gate ends with the expected cache_warm; the control must not.
        def nothing_read(cid: str) -> dict:
            summary = _hlod_run(cid)
            summary["worlds"]["A"]["cold_pass_io"] = {"cold_read_bytes": 0}
            return summary
        broken = {r["control"]: r for r in self.run_all(nothing_read, resident=0)["controls"]}["H-warm"]
        self.assertEqual(broken["observed"], ["V10h-cold", fv.INVALID, fv.CACHE_WARM])
        self.assertEqual((broken["status"], broken["forced"]), (fv.INVALID, False))
        self.assertIn("the forcing was not active", broken["reason"])
        with mock.patch.object(fc.wc, "residency", side_effect=fc.wc.CacheError("no mincore")):
            blind = {r["control"]: r for r in self.run_all(_hlod_run)["controls"]}
        self.assertEqual({c for c, r in blind.items() if r["status"] != "PASS"}, {"H-warm"})
        self.assertIn("residency unmeasured", blind["H-warm"]["reason"])

    def test_the_starved_run_is_short_of_detail_at_every_stop(self) -> None:
        """A limit that ends the walk leaves a demand or a miss at some stops only; the refused node names all eight."""
        world = _hlod_run("H-starve")["worlds"]["A"]
        stops = world["flythrough"]["passes"][0]["checkpoints"]
        self.assertEqual([c["checkpoint"] for c in stops if c["hlod_cut_residency_missed"] or c["hlod_desired_nodes"]], ["C2", "C5"])
        self.assertEqual([c["checkpoint"] for c in stops if fv.hlod_stop_gap(c) is None], [])
        main = _hlod_run(None)["worlds"]["A"]["flythrough"]["passes"]
        self.assertEqual([c["checkpoint"] for p in main for c in p["checkpoints"] if fv.hlod_stop_gap(c)], [])

    def test_a_forcing_that_was_not_active_makes_the_control_invalid(self) -> None:
        """The gate still ends with the expected tuple; only the value that shows the forcing is moved."""
        def budget(world: dict, pages: Optional[int]) -> None:
            world["flythrough"]["passes"][0]["hlod_coverage"]["page_budget"].update(min=pages, max=pages)
        cases = {
            "H-dark": (lambda w: w["driver"].pop("injected"), lambda w: w["driver"]["injected"].update(checkpoint="C4")),
            "H-starve": (lambda w: budget(w, 21448), lambda w: budget(w, 1500), lambda w: budget(w, 0), lambda w: budget(w, None),
                         lambda w: w["flythrough"]["passes"][0]["hlod_coverage"].pop("page_budget")),
            "H-coarse": (lambda w: w["driver"]["node_readback"].update(hlod_tau_px=0.0),
                         lambda w: w["driver"]["node_readback"].pop("hlod_tau_px")),
            "H-settings": (lambda w: w["driver"].pop("injected"),
                           lambda w: w["driver"]["injected"].update(project_settings={})),
        }
        # H-warm's forcing is the measured residency: the test above.
        self.assertEqual({*cases, "H-warm"}, set(fc.HLOD_CONTROLS))
        for cid, mutations in cases.items():
            for index, mutate in enumerate(mutations):
                def summary_for(control: str) -> dict:
                    summary = _hlod_run(control)
                    if control == cid:
                        mutate(summary["worlds"]["A"])
                    return summary
                records = {r["control"]: r for r in self.run_all(summary_for)["controls"]}
                self.assertEqual((records[cid]["status"], records[cid]["forced"]), (fv.INVALID, False), (cid, index))
                self.assertIn("the forcing was not active", records[cid]["reason"], (cid, index))
                self.assertEqual({r["status"] for c, r in records.items() if c != cid}, {"PASS"}, (cid, index))

    def test_a_hanging_godot_is_ended_by_its_own_probe(self) -> None:
        seen = []

        def runner(cmd, **kw):
            seen.append((float(cmd[cmd.index("--timeout-s") + 1]), kw["timeout"]))
            return subprocess.CompletedProcess(cmd, 2)
        with tempfile.TemporaryDirectory() as tmp:
            fc.run_hlod_controls(["probe"], Path(tmp) / "tree", Path(tmp), _hlod_inputs(), runner=runner)
        text = (ROOT / ".github" / "workflows" / "beyond_vram_flythrough.yml").read_text(encoding="utf-8")
        step = text.split("- name: HLOD controls (after the cold probe)", 1)[1].split("- name:", 1)[0]
        minutes = int(step.split("timeout-minutes:", 1)[1].split()[0])
        self.assertEqual(len(seen), 5)
        self.assertTrue(all(inner + 120 <= outer for inner, outer in seen), seen)  # Room to end Godot and write the summary.
        self.assertLess(sum(outer for _, outer in seen), minutes * 60)

    def test_a_route_that_does_not_react_makes_every_control_invalid(self) -> None:
        rep = self.run_all(lambda cid: _hlod_run(None), resident=0)
        self.assertEqual([r["status"] for r in rep["controls"]], [fv.INVALID] * 5)

    def test_a_crash_a_stub_or_a_foreign_summary_is_invalid(self) -> None:
        def crashed(cid: str) -> dict:
            summary = _hlod_run(cid)
            summary["worlds"]["A"]["process"]["exit_code"] = 1
            return summary
        self.assertEqual([r["status"] for r in self.run_all(crashed, code=1)["controls"]], [fv.INVALID] * 5)
        self.assertEqual([r["status"] for r in self.run_all(_hlod_run, code=3)["controls"]], [fv.INVALID] * 5)
        self.assertEqual(self.run_all(_hlod_run, code=1)["verdict"], "PASS")  # A missed settle ends the probe with 1.
        self.assertEqual([r["status"] for r in self.run_all(lambda cid: None, code=2)["controls"]], [fv.INVALID] * 5)
        rep = self.run_all(lambda cid: dict(_hlod_run(cid), arm="flat"))
        self.assertTrue(all("does not belong" in r["reason"] for r in rep["controls"]))

    def test_another_missing_signal_is_not_hidden(self) -> None:
        def blind(cid: str) -> dict:
            summary = _hlod_run(cid)
            del summary["worlds"]["A"]["hlod"]["diagnostics"]["hlod_ledger_limit_bytes"]
            return summary
        self.assertTrue(all("not evaluable" in r["reason"] for r in self.run_all(blind)["controls"]))

    def test_the_forcing_reaches_the_plan(self) -> None:
        path = {"segments": [{"pose": {}}]}
        plan = {c: rp.path_plan(Path("w"), path, 1, control=c, arm="hlod") for c in fc.HLOD_CONTROLS}
        self.assertIs(plan["H-dark"]["inject"]["hide_world"], True)
        self.assertEqual(plan["H-starve"]["project_settings"][fc.POOL_KEY], 256)
        self.assertEqual(plan["H-coarse"]["node"]["hlod_tau_px"], 1000000.0)
        self.assertEqual(plan["H-settings"]["inject"]["project_settings"], {fc.POOL_KEY: 1024})
        self.assertNotIn(fc.POOL_KEY, plan["H-settings"]["project_settings"])
        self.assertNotIn("hlod_tau_px", rp.path_plan(Path("w"), path, 1, arm="hlod")["node"])
        self.assertIn('if bool(inj.get("hide_world", false)):', (HERE / "probe_world.gd").read_text(encoding="utf-8"))

    def test_the_weekly_run_flies_them_on_the_admitted_tree(self) -> None:
        text = (ROOT / ".github" / "workflows" / "beyond_vram_flythrough.yml").read_text(encoding="utf-8")
        step = text.split("- name: HLOD controls (after the cold probe)", 1)[1].split("- name:", 1)[0]
        self.assertIn('controls --admission-id "${{ github.run_id }}:${{ github.run_attempt }}"', step)
        self.assertNotIn("continue-on-error", step)
        self.assertLess(text.index("- name: HLOD probe"), text.index("- name: HLOD controls"))


if __name__ == "__main__":
    unittest.main()
