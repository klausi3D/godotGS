"""Lane wiring contracts; constructed tests, never GPU evidence."""
from pathlib import Path
from types import SimpleNamespace
from unittest import mock
import contextlib
import importlib.util
import math
import sys
import re
import tempfile
import unittest
import yaml

ROOT = Path(__file__).resolve().parents[2]


class ContractTests(unittest.TestCase):
    def test_dispatch_report_only_and_no_successful_skip(self):
        text = (ROOT / ".github/workflows/gs_game_1.yml").read_text(encoding="utf-8")
        workflow = yaml.safe_load(text)
        self.assertEqual(set(workflow.get("on", workflow.get(True))), {"workflow_dispatch"})
        self.assertEqual(workflow["permissions"], {"contents": "read"})
        self.assertFalse(workflow["concurrency"]["cancel-in-progress"])
        self.assertIn("report-only", text)
        self.assertIn("tests=yes", text)
        self.assertIn("gs_game_1_lane.py", text)
        terminal = workflow["jobs"]["report"]
        self.assertEqual(terminal["runs-on"], "ubuntu-latest")
        self.assertIn("always()", terminal["if"])
        self.assertIn("success", str(terminal["steps"]))
        self.assertIn("exit 1", str(terminal["steps"]))
        artifacts = [s["with"]["path"] for j in workflow["jobs"].values()
                     for s in j["steps"] if "upload-artifact" in s.get("uses", "")]
        self.assertTrue(any("verdict.md" in p and "sha256" in p and "raw.json" in p for p in artifacts))
        self.assertNotIn("/srv/gs-testdaten", text)

    def test_guard_wiring_is_reachable(self):
        text = (ROOT / "tests/ci/run_module_tests.py").read_text()
        for name in ("test_gs_game_1_verdict.py", "test_gs_game_1_contract.py"):
            self.assertTrue(name in text, "unwired suite: " + name)
        self.assertGreater(text.count("_run_gs_game_1_tests"), 1)
        gate = (ROOT / ".github/workflows/agentic_pr_gate.yml").read_text()
        self.assertIn("--guard-only", gate)
        anchors = (ROOT / "tests/ci/test_preflight_runner_gpu_environment.py").read_text()
        self.assertIn('"gs_game_1.yml"', anchors)

    def test_controls_have_test_only_observable_bridge(self):
        text = (ROOT / "modules/gaussian_splatting/renderer/gaussian_splat_renderer_bindings.cpp").read_text()
        self.assertTrue("_test_gs_game_1_control" in text, "native bridge missing")
        self.assertTrue("_test_gs_game_1_observe" in text, "native observation missing")
        identity = (ROOT / "modules/gaussian_splatting/renderer/splat_identity_test_control.h").read_text()
        self.assertIn("GS_TEST_ADDRESS_WIND_PHASE", identity)

    def test_capture_stride_matches_the_host_layout_contract(self):
        header = (ROOT / "modules/gaussian_splatting/renderer/splat_identity_test_control.h").read_text(encoding="utf-8")
        script = (ROOT / "tests/runtime/gs_game_1_harness.gd").read_text(encoding="utf-8")
        host = re.search(r"sizeof\(GSGame1Sample\) == ([0-9]+)", header)
        harness = re.search(r"const CAPTURE_STRIDE = ([0-9]+)", script)
        self.assertIsNotNone(host)
        self.assertIsNotNone(harness)
        self.assertEqual(host.group(1), harness.group(1))
        layout = (ROOT / "tests/ci/check_gaussian_layout_sync.py").read_text(encoding="utf-8")
        self.assertIn('"GSGame1Sample", "GSGame1Sample"', layout)

    def test_image_deadline_binds_readback_acceptance_after_await(self):
        script = (ROOT / "tests/runtime/gs_game_1_harness.gd").read_text(encoding="utf-8")
        wait = script.split("func _wait_image() -> Image:", 1)[1].split("\nfunc ", 1)[0]
        poll = wait.index('await _native("_test_gs_game_1_image_poll")')
        accept = wait.index('if result.get("complete") == true:')
        # A readback can complete during an await that ends past the bound.
        # The loop-entry check alone cannot reject that late success.
        self.assertRegex(wait[poll:accept],
                         r"\n\t\tif Time\.get_ticks_msec\(\) > deadline:\s*\n\t\t\treturn null")
        self.assertLess(accept, wait.index("_last_image_proof = result"))

    def test_constructed_arm_envelopes_reject_partial_or_stale_evidence(self):
        # These are constructed interface inputs, not claimed producer captures.
        here = ROOT / "tests/runtime"
        sys.path.insert(0, str(here))
        try:
            spec = importlib.util.spec_from_file_location("game_lane_test", here / "gs_game_1_lane.py")
            lane = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(lane)
        finally:
            sys.path.remove(str(here))
        plan = {"job_id": "job", "control": "W1", "dynamics": True}
        valid = plan | {"run": "control-W1", "completed": True, "sampling_only": False, "tests_enabled": True, "ledger_cap_verified": True}
        self.assertEqual(lane.producer_error(valid, plan, "control-W1", 0), "")
        self.assertIn("NOT_RUN", lane.producer_error(valid, plan, "control-W1", 1))
        for key, value in (("completed", False), ("job_id", "other"),
                           ("run", "stale"), ("control", "none"), ("sampling_only", True),
                           ("tests_enabled", False), ("ledger_cap_verified", False), ("dynamics", False)):
            with self.subTest(key=key):
                self.assertTrue(lane.producer_error(valid | {key: value}, plan, "control-W1", 0))
        with tempfile.TemporaryDirectory() as temporary:
            out = Path(temporary)
            lane.save(out / "raw.json", {"rows": {}})
            self.assertEqual(lane.finalize(out, "failure"), 2)

    @staticmethod
    def _lane(name):
        here = ROOT / "tests/runtime"
        sys.path.insert(0, str(here))
        try:
            spec = importlib.util.spec_from_file_location(name, here / "gs_game_1_lane.py")
            lane = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(lane)
        finally:
            sys.path.remove(str(here))
        return lane

    def _execute_lane(self, lane, failing=None, budget=0, used=None):
        """Run execute() with constructed arms; returns the arm calls and the written raw record."""
        import json
        calls = []

        def run_arm(binary, project, plan, out, name):
            calls.append((name, plan["dynamics"], plan["control"], plan.get("sampling_only", False), "png_dir" in plan))
            if name == failing:
                raise lane.subprocess.TimeoutExpired("godot", 1200)
            offset = len(calls) / 64
            frames = [{"sample": i, "input_digest": f"pose-{i}", "frame": i + 1, "gpu_frame": i + 1, "gpu_frame_valid": True,
                       "frame_ms": 12.0 + offset + plan["dynamics"], "gpu_frame_ms": 4.0} for i in range(20)]
            return {"job_id": plan["job_id"], "run": name, "dynamics": plan["dynamics"], "frames": frames,
                    "tests_enabled": True, "adapter": "RTX 3080", "rows": {"P1": {"arm": name}},
                    "route_budget": lane.probe_summary.route_budget_record(plan["route_vram_budget_mb"], (used or {}).get(name, used and used.get("")))}

        with tempfile.TemporaryDirectory() as temporary, \
                mock.patch.object(lane, "run_arm", run_arm), \
                mock.patch.object(lane, "prepare_world", lambda *a: (Path("world"), {}, {})), \
                mock.patch.object(lane.shared_layers, "tree_page_count", lambda world: 1000):
            out = Path(temporary) / "out"
            binary = Path(temporary) / "godot"
            binary.write_bytes(b"")
            lane.execute(SimpleNamespace(out=out, job_id="job", godot_binary=binary, cache_root=Path(temporary) / "cache",
                                         prime_world_cache=False, png_dir=Path(temporary) / "png",
                                         route_vram_budget_mb=budget))
            raw = json.loads((out / "raw.json").read_text(encoding="utf-8"))
            verdict = json.loads((out / "verdict.json").read_text(encoding="utf-8"))
        return calls, raw, verdict

    def test_p2_runs_three_interleaved_on_off_pairs_and_leaves_the_other_arms_alone(self):
        # Owner decision 2026-12-14 (#1690).
        lane = self._lane("game_lane_p2")
        calls, raw, verdict = self._execute_lane(lane)
        self.assertEqual(calls[:6], [
            ("subject", True, "none", False, True), ("dynamics-off", False, "none", False, False),
            ("dynamics-on-2", True, "none", True, False), ("dynamics-off-2", False, "none", True, False),
            ("dynamics-on-3", True, "none", True, False), ("dynamics-off-3", False, "none", True, False)])
        # No other arm is cut or changed: every control still runs in full, with dynamics on.
        self.assertEqual(calls[6:], [("control-" + row, True, row, False, False) for row in lane.verdict.CONTROLLED])
        runs = raw["rows"]["P2"]["measurement"]["runs"]
        self.assertEqual([(r["run"], r["dynamics"]) for r in runs], list(lane.verdict.P2_RUNS))
        self.assertEqual(runs[0]["frames"], raw["subject"]["frames"])
        self.assertEqual(runs[1]["frames"], raw["dynamics_off"]["frames"])
        # Every other row reads the first subject arm.
        self.assertEqual(raw["rows"]["P1"]["measurement"], {"arm": "subject"})
        self.assertEqual(verdict["rows"]["P2"]["state"], lane.verdict.NO_CONTROL_PASS)
        self.assertEqual(len(verdict["rows"]["P2"]["measurement"]["pairs"]), 9)

    def test_a_failed_p2_repeat_is_not_run_and_keeps_the_controls_running(self):
        lane = self._lane("game_lane_p2_failure")
        calls, raw, verdict = self._execute_lane(lane, failing="dynamics-off-2")
        self.assertEqual([c[0] for c in calls[6:]], ["control-" + row for row in lane.verdict.CONTROLLED])
        self.assertEqual(verdict["rows"]["P2"]["state"], "NOT_RUN")
        self.assertIn("dynamics-off-2", verdict["rows"]["P2"]["measurement"]["reason"])
        self.assertIn("producer failed", raw["p2_repeats"]["dynamics-off-2"]["reason"])

    def test_a_requested_route_budget_must_be_proven_in_every_arm(self):
        """#2051. The limits are constructed; `used` maps an arm to what it saw, "" is every other arm."""
        lane, mib = self._lane("game_lane_budget"), 1024 ** 2
        asked, device = [[4915 * mib, "setting"]], [[6144 * mib, "device_limit"]]
        for budget, used, state in ((4915, {"": asked}, "OK"), (4915, {"": device}, "FAIL"),
                                    (4915, {"": asked, "control-W1": device}, "FAIL"), (4915, {"": None}, "NOT_RUN"),
                                    (4915, {"": asked, "dynamics-off-2": None}, "NOT_RUN"),
                                    (4915, {"": [[4915 * mib, "device_limit"]]}, "INVALID"), (0, {"": device}, None)):
            with self.subTest(budget=budget, used=used):
                _, raw, verdict = self._execute_lane(lane, budget=budget, used=used)
                self.assertEqual((raw["route_vram_budget_mb"], verdict["route_budget"].get("state")), (budget, state))
                if state not in (None, "OK"):
                    self.assertEqual(verdict["state"], state)
                self.assertEqual(len(verdict["route_budget"]["arms"]), len(lane.verdict.P2_RUNS) + len(lane.verdict.CONTROLLED))

    def test_an_arm_without_its_requested_budget_is_no_evidence(self):
        import json
        lane, mib = self._lane("game_lane_budget_arm"), 1024 ** 2

        def arm(requested, observed):
            plan = {"job_id": "job", "control": "none", "dynamics": True, "route_vram_budget_mb": requested}

            def run(cmd, log, runner, timeout):
                self.assertEqual(json.loads((out / "runs/a/plan.json").read_text(encoding="utf-8"))["route_vram_budget_mb"], requested)
                (out / "runs/a/raw.json").write_text(json.dumps({
                    "completed": True, "job_id": "job", "run": "a", "control": "none", "dynamics": True, "sampling_only": False,
                    "tests_enabled": True, "ledger_cap_verified": True, "rows": {"P1": {}}, "route_budgets": observed}), encoding="utf-8")
                return 0
            with tempfile.TemporaryDirectory() as temporary, mock.patch.object(lane.dispatch, "_run_logged", run), \
                    mock.patch.object(lane.gpu_state, "Recorder", lambda output: contextlib.nullcontext()):
                out = Path(temporary)
                return lane.run_arm("godot", "project", plan, out, "a")
        for requested, observed, rows, rejection in (
                (4915, [[4915 * mib, "setting"]], {"P1": {}}, None), (0, [[6144 * mib, "device_limit"]], {"P1": {}}, None),
                (4915, [[6144 * mib, "device_limit"]], {}, "FAIL"), (4915, None, {}, "MISSING"),
                (4915, [[4915 * mib, "device_limit"]], {}, "INVALID")):
            with self.subTest(requested=requested, observed=observed):
                raw = arm(requested, observed)
                self.assertEqual((raw["rows"], raw.get("rejection", "").split(":")[0] or None), (rows, rejection))

    def test_the_route_budget_input_reaches_the_renderer_and_is_read_back(self):
        text = (ROOT / ".github/workflows/gs_game_1.yml").read_text(encoding="utf-8")
        workflow = yaml.safe_load(text)
        self.assertEqual(workflow.get("on", workflow.get(True))["workflow_dispatch"]["inputs"]["route_vram_budget_mb"]["default"], "0")
        self.assertEqual(workflow["jobs"]["gs-game-1-gpu"]["env"]["GS_GAME_ROUTE_BUDGET_MB"], "${{ inputs.route_vram_budget_mb || '0' }}")
        self.assertIn('--route-vram-budget-mb "$GS_GAME_ROUTE_BUDGET_MB"', text)
        run = self._harness_function("_run")
        self.assertIn('settings["rendering/gaussian_splatting/hlod/route_vram_budget_mb"] = int(_plan["route_vram_budget_mb"])', run)
        self.assertLess(run.index('hlod/route_vram_budget_mb"]'), run.index("_setting(key, settings[key])"))
        sampling = self._harness_function("_sample_frames")
        self.assertIn('[stats.get("hlod_budget_g_bytes"), stats.get("hlod_budget_g_source")]', sampling)
        self.assertIn('_raw["route_budgets"] = route_budgets', sampling)

    def test_sampling_only_skips_nothing_before_or_inside_the_timing_pass(self):
        run = self._harness_function("_run")
        self.assertIn('"sampling_only": _plan.get("sampling_only", false)', run)
        self.assertRegex(run, r'\n\tawait _sample_frames\(\)\n(\t#[^\n]*\n)*\tif _plan\.get\("sampling_only"\) == true:\n'
                              r'\t\t_raw\["completed"\] = true\n\t\t_save\(\)\n\t\tquit\(0\)\n\t\treturn\n')
        script = (ROOT / "tests/runtime/gs_game_1_harness.gd").read_text(encoding="utf-8")
        self.assertEqual(script.count("sampling_only"), 3)  # The record of it and the one early end.

    def test_t0_world_is_generated_in_the_auto_tree_producer_input_encoding(self):
        # Run 45026893667: the lane generated plain_v3_uncompressed and the native
        # auto-tree source refused it (input_requires_plain_v3_gsq). The encoding the
        # builder accepts is the one dispatch_lane's own auto-tree T0 producer feeds it,
        # so both producers' generator commands are captured, not hand-copied.
        here = ROOT / "tests/runtime"
        sys.path.insert(0, str(here))
        try:
            spec = importlib.util.spec_from_file_location("game_lane_encoding", here / "gs_game_1_lane.py")
            lane = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(lane)
        finally:
            sys.path.remove(str(here))
        dispatch = lane.dispatch
        calls = []

        def record(cmd, log, runner, timeout):
            calls.append(list(cmd))
            return 1  # Stop each producer after its first (generator) command.

        def generated(cmd):
            self.assertEqual(Path(cmd[1]).name, "generate_world.py")
            self.assertEqual(cmd[cmd.index("--tier") + 1], "T0")
            return cmd[cmd.index("--encoding") + 1]

        with tempfile.TemporaryDirectory() as temporary, \
                mock.patch.object(dispatch, "_run_logged", record), \
                mock.patch.object(lane.cache, "cache_lock", lambda root, exclusive: contextlib.nullcontext()), \
                mock.patch.object(lane.shutil, "disk_usage", return_value=SimpleNamespace(free=1 << 62)):
            scratch = Path(temporary)
            with self.assertRaises(dispatch.LaneError), contextlib.ExitStack() as leases:
                lane.prepare_world(Path("godot"), scratch / "cache", scratch / "out", True, leases)
            with self.assertRaises(dispatch.LaneError):
                dispatch.prepare_auto_tree_t0(ROOT, Path("godot"), scratch / "auto", scratch / "auto-out")
        self.assertEqual(len(calls), 2)
        lane_encoding, producer_encoding = generated(calls[0]), generated(calls[1])
        self.assertEqual(producer_encoding, dispatch.ENCODING_GSQ)
        self.assertEqual(lane_encoding, producer_encoding)

    def test_unloadable_world_ends_the_arm_before_any_deadline_wait(self):
        # Run 45046955733: ResourceLoader.load refused the tree, _build carried on
        # with a null world, and every arm burned the 240 s settle deadline before
        # reporting "did not settle". The load result must end the arm first.
        script = (ROOT / "tests/runtime/gs_game_1_harness.gd").read_text(encoding="utf-8")
        build = script.split("func _build() -> String:", 1)
        self.assertEqual(len(build), 2, "_build must return the world load result")
        build = build[1].split("\nfunc ", 1)[0]
        load = build.index('ResourceLoader.load(str(_plan["world"]))')
        check = re.search(r"\n\tif not loaded is GaussianSplatWorld:\n\t\treturn \"NOT_RUN: world failed to load", build[load:])
        self.assertIsNotNone(check, "a null or foreign world load is not checked")
        # Nothing that consumes the world (apply, regions) runs before the check.
        self.assertLess(load + check.start(), build.index("_world.world = loaded"))
        self.assertLess(build.index("_world.world = loaded"), build.index("_world.apply_world()"))
        run = script.split("func _run() -> void:", 1)[1].split("\nfunc ", 1)[0]
        refused = re.search(r"var refused = _build\(\)\n\tif refused != \"\":\n\t\t_raw\[\"reason\"\] = refused\n"
                            r"\t\t_save\(\)\n\t\tquit\(3\)\n\t\treturn", run)
        self.assertIsNotNone(refused, "_run does not end the arm on a refused build")
        # Ends before the first deadline-bounded wait, whose length stays unchanged.
        self.assertLess(refused.start(), run.index("var deadline = Time.get_ticks_msec() + DEADLINE_MS"))
        self.assertLess(refused.start(), run.index("await _settle()"))
        self.assertIn("const DEADLINE_MS = 240000", script)

    @staticmethod
    def _harness_function(name):
        script = (ROOT / "tests/runtime/gs_game_1_harness.gd").read_text(encoding="utf-8")
        parts = re.split(r"\nfunc " + re.escape(name) + r"\(", script, maxsplit=1)
        if len(parts) != 2:
            return ""
        return parts[1].split("\nfunc ", 1)[0]

    def test_stall_push_constant_is_the_16_byte_block_the_pipeline_requires(self):
        # Run 45073045558: "This compute pipeline requires (16) bytes of push
        # constant data, supplied: (4)"; the stall never ran, so every calibration
        # attempt measured the same 6.4e-5 ms and P1's control never stalled.
        stall = self._harness_function("_stall_on_rd")
        self.assertRegex(stall, r"push\.resize\(16\)")
        self.assertRegex(stall, r"compute_list_set_push_constant\(list, push, 16\)")
        self.assertNotRegex(stall, r"compute_list_set_push_constant\(list, push, 4\)")

    def test_incomplete_atlas_reads_make_their_rows_not_run(self):
        # PR #1532 review: _atlas_pages() drops a failed or short page read and
        # returns the rest. W2 then built its merge oracle from a truncated child
        # population and could PASS. Every row that reads atlas pages checks that
        # each requested page arrived and is NOT_RUN, naming the pages, otherwise.
        missing = self._harness_function("_atlas_missing")
        self.assertTrue(missing, "no completeness check for atlas page reads")
        self.assertIn('node["pages"].size() < need', missing)  # Unallocated pages count as missing.
        self.assertIn("not pages.has(page)", missing)
        reason = 'atlas pages not read completely: %s'
        for name, rows in (("_identity", ("W1",)), ("_wind_lod", ("W2",)),
                           ("_deformation_rows", ("W3", "W4")), ("_r2_r3", ("R2", "R3"))):
            body = self._harness_function(name)
            reads = len(re.findall(r"await _atlas_pages\(", body))
            self.assertGreater(reads, 0, name)
            self.assertEqual(len(re.findall(r"_atlas_missing\(", body)), reads, name)
            self.assertIn(reason, body, name)
            for row in rows:
                self.assertRegex(body, r'\["' + row + r'"\][^\n]*not_run_reason|for row in \[[^\]]*"' + row + '"', name + " " + row)
        # W2: the check precedes any use of the pages for the oracle.
        w2 = self._harness_function("_wind_lod")
        self.assertLess(w2.index("_atlas_missing("), w2.index("var center = Vector3("))

    def test_atlas_payload_is_read_by_page_not_as_one_whole_buffer(self):
        # A whole-buffer async readback of the ~320 MB atlas returned zero-filled
        # bytes (every decoded semantic was 0) while a ranged read of the same page
        # returned the record the GPU capture saw (0x80ff0003). W2, W4, R1 and R3
        # selected nothing from the zeros.
        script = (ROOT / "tests/runtime/gs_game_1_harness.gd").read_text(encoding="utf-8")
        self.assertNotRegex(script, r'_buffer_bytes\([^)]*\["atlas_buffer"\]\)')
        pages = self._harness_function("_atlas_pages")
        self.assertIn("_buffer_bytes(buffer, page * PAGE_SPLATS * RAW_STRIDE, PAGE_SPLATS * RAW_STRIDE)", pages)
        self.assertIn("func _raw_splat(pages: Dictionary, node: Dictionary, local_index: int)", script)
        read = self._harness_function("_buffer_bytes")
        self.assertIn("buffer_get_data_async(buffer,", read)
        self.assertIn("p_offset, p_size)", read)

    def test_wind_probes_are_leaf_splats_inside_the_wind_fade(self):
        # The W1/W3 probes were local splat 0 of the first drawn node ids: height-1
        # nodes 300 m away, where gs_wind_distance_level_fade is 0. Frozen wind is
        # non-zero by the ADR (§7 W1 step 1) only where the fade lets it act.
        keys = self._harness_function("_wind_keys")
        self.assertIn("int(node[\"level\"]) != 0", keys)
        self.assertIn("< 64.0", keys)
        self.assertIn("wind > 0", keys)
        self.assertIn("_wind_keys(", self._harness_function("_identity"))
        self.assertIn("_wind_keys(", self._harness_function("_deformation_rows"))
        self.assertNotIn("_world_keys(before)", self._harness_function("_identity"))

    def test_w2_probe_is_non_vacuous_and_its_control_breaks_only_the_parent(self):
        # Run 45231549548: the W2 parent was the first resident one in node order,
        # ~270 m from pose A where the distance fade is 0; 0 px matched 0 px. The
        # old control (interiors at full weight) moved parent and children alike.
        parents = self._harness_function("_w2_parents")
        self.assertIn('int(parent["level"]) != 1', parents)  # Leaf children only.
        self.assertIn('parents.sort_custom(func(a, b): return a["distance"] < b["distance"])', parents)
        w2 = self._harness_function("_wind_lod")
        self.assertIn("for parent in _w2_parents(fine):", w2)
        self.assertIn("if children_px < W2_MIN_CHILD_DISPLACEMENT_PX:", w2)
        self.assertIn('"children_displacement_px": children_px', w2)
        self.assertIn('"not_run_reason": "W2 no non-vacuous probe', w2)
        script = (ROOT / "tests/runtime/gs_game_1_harness.gd").read_text(encoding="utf-8")
        verdict_text = (ROOT / "tests/runtime/gs_game_1_verdict.py").read_text(encoding="utf-8")
        floor = re.search(r"const W2_MIN_CHILD_DISPLACEMENT_PX = ([0-9.]+)", script)
        self.assertIsNotNone(floor)
        self.assertIn(f"W2_MIN_CHILD_DISPLACEMENT_PX = {floor.group(1)}", verdict_text)
        shader = (ROOT / "modules/gaussian_splatting/shaders/includes/gs_deformation.glsl").read_text(encoding="utf-8")
        control = shader.split("#ifdef GS_TEST_COARSE_FADE_ZERO", 1)[1].split("#endif", 1)[0]
        self.assertIn("if (level > 0u) { return 0.0; }", control)
        self.assertNotIn("GS_TEST_COARSE_FADE_OFF", shader)
        header = (ROOT / "modules/gaussian_splatting/renderer/splat_identity_test_control.h").read_text(encoding="utf-8")
        self.assertIn('if (force_coarse_fade_zero.load()) { result += "#define GS_TEST_COARSE_FADE_ZERO 1\\n"; }', header)

    def test_rows_without_full_churn_eviction_name_why(self):
        # Churn never evicts the whole pose-A set (44/63 at best locally), so W1,
        # C1 and R2 have no ADR §7 oracle; they must say so, not just be absent.
        churn = self._harness_function("_churn")
        self.assertIn('"not_run_reason": _churn_reason(ids, old_pages, evidence, last) + "; %d poses skipped as they would redraw pose A" % skipped_redraw.size()', churn)
        reason = self._harness_function("_churn_reason")
        # Run 48600903860 printed "64/64" while the gap was the preoccupation (467/468):
        # both counts, and nodes another owner holds (ADR A7a), are named.
        self.assertIn("churn cannot reach full eviction and preoccupation: evicted %d/%d, preoccupied %d/%d pages; "
                      "%d non-drawn non-ancestor nodes stay resident (%d by another owner's lease, %d by a drawn-cut hold)", reason)
        self.assertIn('best_preoccupied = maxi(best_preoccupied, item["preoccupied"].size())', reason)
        # Run 48733442190 named node 145 "held by another owner": its hold was a draw
        # hold, which counts every owner's drawn cut, this view's included.
        self.assertIn('if int(hold.get("other_leases", 0)) > 0:\n\t\t\t\tother_owner += 1\n\t\t\telif int(hold.get("draw_holds", 0)) > 0:\n\t\t\t\tdrawn_hold += 1', reason)
        self.assertNotIn('or int(hold.get("draw_holds", 0)) > 0', reason)
        identity = self._harness_function("_identity")
        self.assertIn('_raw["rows"]["W1"]["not_run_reason"] = reason', identity)
        self.assertIn('_raw["rows"]["C1"] = {"not_run_reason": reason}', identity)
        self.assertIn('_raw["rows"]["R2"] = {"not_run_reason":', self._harness_function("_r2_r3"))
        # The churn stands behind the pose-A camera and looks away from what pose A
        # draws: poses looking through the centre redrew pose A's nodes, so the LRU
        # (atlas full, no leases) kept them.
        self.assertIn("var poses: Array = _churn_poses()", churn)
        self.assertIn('_camera.look_at_from_position(pose, view["target"], Vector3.UP)', churn)
        # Once every pose-A node was out, the near arc (which redraws pose A) is skipped.
        self.assertIn('if view["near"] and fully_evicted:', churn)
        # ... and so is any pose whose frustum meets a pose-A node's bounding sphere.
        self.assertIn('if fully_evicted and _frustum_meets(before.get("nodes", []), ids):', churn)
        self.assertLess(churn.index('_camera.look_at_from_position(pose, view["target"], Vector3.UP)'),
                        churn.index("_frustum_meets(before"))
        self.assertLess(churn.index("_frustum_meets(before"), churn.index("var settled = await _settle()"))
        meets = self._harness_function("_frustum_meets")
        self.assertIn("if plane.distance_to(center) > radius:", meets)
        self.assertIn('var radius = float(node["edge"]) * sqrt(3.0) * 0.5', meets)
        self.assertIn("fully_evicted = fully_evicted or (not ids.is_empty() and evicted.size() == ids.size())", churn)
        poses = self._harness_function("_churn_poses")
        self.assertIn('"target": Vector3(pose.x, 1, pose.z) + outward * 100, "near": radius < 130', poses)
        self.assertIn("for height in [40.0, 80.0]:", poses)
        self.assertIn('"near": false', poses)
        self.assertIn("for radius in [230.0, 180.0, 120.0, 60.0]:", poses)
        self.assertIn("var angle = deg_to_rad(15.0 * step)", poses)  # Within 60 degrees of +z.
        self.assertIn("for step in range(-4, 5):", poses)
        self.assertIn("if radius < 130 and absi(step) > 3:", poses)
        self.assertNotIn("Vector3(-x * 0.7, 1, -z * 0.7)", churn)
        # The scene's atlas budget is unchanged (P1/M1 keep it): the churn sets nothing.
        self.assertNotIn("_setting(", churn)
        self.assertNotIn("atlas_vram_budget", churn)
        # Per-pose residency counters tell an LRU from pinned or leaked nodes.
        self.assertIn('"residency": _churn_counters(obs, ids)', churn)
        script = (ROOT / "tests/runtime/gs_game_1_harness.gd").read_text(encoding="utf-8")
        for key in ("hlod_stream_pages_free", "hlod_stream_evicted_total", "hlod_stream_allocation_refused_total",
                    "hlod_stream_allocation_protected_capacity_total"):
            self.assertIn(f'"{key}"', script)
        counters = self._harness_function("_churn_counters")
        for key in ("leases", "edit_hold", "drawn_this_frame", "last_drawn_frame", "other_leases", "draw_holds"):
            self.assertIn(f'"{key}": hold.get("{key}")', counters)
        bridge = (ROOT / "modules/gaussian_splatting/renderer/gaussian_splat_renderer_bindings.cpp").read_text(encoding="utf-8")
        self.assertIn("residency.test_hold(node, hold)", bridge)
        for key in ("other_leases", "draw_holds"):
            self.assertIn(f'held["{key}"] = hold.{key};', bridge)
        # Eviction is forced only through the residency's own evict() (refuses protected
        # nodes), after page pressure, for pose-A nodes still resident; recorded per pose.
        self.assertIn('forced = await _native("_test_gs_game_1_evict", [still])', churn)
        self.assertIn('"absent_before_forcing": lru_evicted, "forced": forced', churn)
        evict = bridge.split("Dictionary GaussianSplatRenderer::_test_gs_game_1_evict(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("state.hlod_streamer->_test_evict_node(node) == OK", evict)
        streamer = (ROOT / "modules/gaussian_splatting/renderer/hlod_node_streamer.cpp").read_text(encoding="utf-8")
        self.assertIn("return residency.evict(p_node) ? OK : ERR_BUSY;", streamer)
        self.assertIn('ClassDB::bind_method(D_METHOD("_test_gs_game_1_evict", "nodes")', bridge)

    def test_c1_reference_draws_the_held_first_readmission_set(self):
        # Run 48600903860: the divisor-1 reference followed two frames later from a
        # cut that kept streaming (22 vs 28 drawn nodes), and the cross-fade weights
        # were not in the proof. The first readmission frame now holds uploads.
        bridge = (ROOT / "modules/gaussian_splatting/renderer/gaussian_splat_renderer_bindings.cpp").read_text(encoding="utf-8")
        publish = bridge.split("void GaussianSplatRenderer::_test_gs_game_1_publish_image(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn('box->result["drawn_fades"] = stats.get("hlod_drawn_node_fades", Variant());', publish)
        self.assertIn("if (!box->absent_nodes.is_empty()) {", publish)
        self.assertIn("state.hlod_streamer->_test_set_upload_hold(true) == OK", publish)
        # Set before the readback is scheduled, inside the one-shot submission.
        self.assertLess(publish.index("_test_set_upload_hold(true)"), publish.index("texture_get_data_async"))
        self.assertLess(publish.index("box->submitted = true;"), publish.index("_test_set_upload_hold(true)"))
        identity = self._harness_function("_identity")
        armed = identity.split('if armed.get("armed") == true:', 1)[1].split("\t\telse:", 1)[0]
        # Owner decision 2026-12-11: the fresh SH evaluation is read under the hold.
        self.assertLess(armed.index("sh_reference = await _wait_sh(true)"),
                        armed.index('hold_release = await _native("_test_gs_game_1_release_hold")'))
        # PR #1675 review: the release runs on every armed path, at the request's
        # level (not only when the first image arrived), so an unanswered request
        # cannot set the hold after it. The bridge cancels the request first.
        self.assertIn('\n\t\t\thold_release = await _native("_test_gs_game_1_release_hold")', identity)
        self.assertNotIn("_test_set_shared_layers_saturation", identity)
        release = bridge.split("Dictionary GaussianSplatRenderer::_test_gs_game_1_release_hold(", 1)[1].split("\n}\n", 1)[0]
        self.assertLess(release.index("test_game_image->cancelled = true;"), release.index("_test_set_upload_hold(false)"))
        self.assertIn('result["upload_hold"] = state.hlod_streamer->_test_upload_hold();', release)
        self.assertIn('ClassDB::bind_method(D_METHOD("_test_gs_game_1_release_hold")', bridge)
        clear = bridge.split("void GaussianSplatRenderer::_test_gs_game_1_clear()", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("_test_set_upload_hold(false)", clear)
        observe = bridge.split("Dictionary GaussianSplatRenderer::_test_gs_game_1_observe(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn('result["upload_hold"] = state.hlod_streamer.is_valid() && state.hlod_streamer->_test_upload_hold();', observe)
        self.assertIn('"hold_release": hold_release, "upload_hold_after": after.get("upload_hold")', identity)
        # Every row group measured after C1's window records the hold it saw.
        run = self._harness_function("_run")
        verdict = (ROOT / "tests/runtime/gs_game_1_verdict.py").read_text(encoding="utf-8")
        stamped = re.search(r"HOLD_STAMPED_ROWS = \(([^)]*)\)", verdict).group(1)
        for row in re.findall(r'"([A-Z][0-9])"', stamped):
            self.assertRegex(run, r'await _stamp_hold\(\[[^\]]*"' + row + r'"', row)
        self.assertIn('_raw["rows"][row]["upload_hold_after"] = obs.get("upload_hold")', self._harness_function("_stamp_hold"))
        # Effective fade of what C1 compares.
        self.assertIn('box->result["fade_pairs"] = stats.get("hlod_fade_pairs", Variant());', publish)
        self.assertIn('box->result["readmitted_fades"] = readmitted_fades;', publish)
        self.assertIn('"readmitted_fades": first_proof.get("readmitted_fades"), "fade_pairs": first_proof.get("fade_pairs")', identity)
        self.assertIn('"crossfade": ProjectSettings.get_setting("rendering/gaussian_splatting/lod/hlod_crossfade_enabled", true)',
                      identity)
        # The game default stays: no harness row turns the cross-fade off.
        script = (ROOT / "tests/runtime/gs_game_1_harness.gd").read_text(encoding="utf-8")
        self.assertNotRegex(script, r'(?<![A-Za-z_])_setting\([^)]*hlod_crossfade_enabled')
        self.assertNotRegex(script, r'set_setting\([^)]*hlod_crossfade_enabled')

    def test_churn_revisits_only_poses_that_did_not_readmit_pose_a(self):
        # Run 48901758185: light-view owners (not the camera) readmitted and held pose-A
        # leaves 117/118/145; the camera-frustum skip saw none of it.
        churn = self._harness_function("_churn")
        self.assertIn("for churn_pass in range(2):", churn)
        self.assertIn('if visit["pass"] == 1 and readmitting.has(visit["index"]):\n\t\t\tcontinue', churn)
        # Any owner: a resident pose-A node after the full eviction, read before forcing.
        self.assertIn("var readmitted: Array = still.duplicate() if fully_evicted else []", churn)
        self.assertLess(churn.index("var readmitted: Array = still.duplicate() if fully_evicted else []"),
                        churn.index('forced = await _native("_test_gs_game_1_evict", [still])'))
        self.assertLess(churn.index("readmitting[visit[\"index\"]] = readmitted"),
                        churn.index("fully_evicted = fully_evicted or"))
        self.assertIn('"pass": visit["pass"], "readmitted_after_full_eviction": readmitted', churn)
        self.assertIn('"; %d poses readmitted pose-A nodes after the full eviction (any owner) and were not revisited" % readmitting.size()',
                      churn)
        # The success condition is unchanged: every node out and every old page preoccupied.
        self.assertIn("evicted.size() == ids.size() and not old_pages.is_empty() and occupied.size() == old_pages.size()", churn)

    def test_sh_amortization_reaches_the_renderer(self):
        # Run 48895176811: ProjectSettings alone never reached the pipeline feature set
        # (loaded at start-up and by reload_pipeline_feature_set only), so every
        # "divisor 8" arm ran at divisor 1 with no SH cache.
        helper = self._harness_function("_sh_amortization")
        self.assertLess(helper.index('_setting(PIPE + "sh_amortization_divisor", maxi(divisor, 1))'),
                        helper.index('await _native("reload_pipeline_feature_set")'))
        self.assertIn('_setting(PIPE + "enable_sh_amortization", divisor > 1)', helper)
        script = (ROOT / "tests/runtime/gs_game_1_harness.gd").read_text(encoding="utf-8")
        outside = script.replace(helper, "")
        self.assertNotRegex(outside, r"_setting\(PIPE \+ \"(enable_sh_amortization|sh_amortization_divisor)\"")
        identity = self._harness_function("_identity")
        self.assertIn("await _sh_amortization(8)", identity)
        self.assertIn("await _sh_amortization(divisor)", identity)
        self.assertIn('"effective_sh_divisor": [before.get("sh_frame", {}).get("divisor"), after.get("sh_frame", {}).get("divisor")]',
                      identity)
        self.assertIn("await _sh_amortization(0)", self._harness_function("_regions_rows"))
        bridge = (ROOT / "modules/gaussian_splatting/renderer/gaussian_splat_renderer_bindings.cpp").read_text(encoding="utf-8")
        observe = bridge.split("Dictionary GaussianSplatRenderer::_test_gs_game_1_observe(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn('sh_frame["divisor"] = sh_tile->test_sh_frame.divisor;', observe)
        self.assertIn('ClassDB::bind_method(D_METHOD("reload_pipeline_feature_set")', bridge)

    def test_c1_reads_the_sh_cache_against_a_fresh_evaluation(self):
        # Owner decision 2026-12-11 (ADR §7 C1): a data oracle, not pixels.
        renderer = ROOT / "modules/gaussian_splatting/renderer"
        bridge = (renderer / "gaussian_splat_renderer_bindings.cpp").read_text(encoding="utf-8")
        publish = bridge.split("void GaussianSplatRenderer::_test_gs_game_1_publish_image(", 1)[1].split("\n}\n", 1)[0]
        snap = 'const String refused = _test_gs_game_1_sh_snapshot(box->result, admitted, sh_cache, sh_bytes);'
        self.assertIn(snap, publish)
        # In the first readmission frame, after the hold, inside the one-shot submission.
        self.assertLess(publish.index("_test_set_upload_hold(true)"), publish.index(snap))
        self.assertLess(publish.index(snap), publish.index("buffer_get_data_async(sh_cache,"))
        self.assertIn("_test_gs_game_1_publish_sh_reference(p_output); }", publish)
        snapshot = bridge.split("String GaussianSplatRenderer::_test_gs_game_1_sh_snapshot(", 1)[1].split("\n}\n", 1)[0]
        for text in ('sh_frame["force"] = frame.force;', 'sh_frame["serial"] = int64_t(frame.serial);',
                     "!residency.page_allocation(id, pages, base)) { return \"readmitted_node_without_pages\"; }",
                     'if (!r_cache.is_valid() || r_bytes == 0) { return "sh_cache_absent"; }'):
            self.assertIn(text, snapshot)
        reference = bridge.split("void GaussianSplatRenderer::_test_gs_game_1_publish_sh_reference(", 1)[1].split("\n}\n", 1)[0]
        # Only the frame that consumed the refresh can be the reference. Review #1678: a
        # first rendered frame without it is refused once and recorded, never skipped.
        submitted = reference.index("box->submitted = true;")
        for refusal in ('box->result["sh_error"] = "reference_frame_parameters_from_another_frame";',
                        'if (!tile->test_sh_frame.force) { box->result["sh_error"] = "reference_frame_without_refresh"; return; }'):
            self.assertLess(submitted, reference.index(refusal))
        self.assertLess(reference.index("tile->test_sh_frame.serial != GaussianSplatting::GpuPassTiming::current_frame_serial()"),
                        reference.index("reference_frame_parameters_from_another_frame"))
        self.assertNotIn("test_sh_frame", reference[:submitted])
        # Review #1678: a target node drawn away from the target pose is counted (the
        # verdict refuses > 0), starting from a recorded 0.
        self.assertIn('            if (!admitted.is_empty()) {\n'
                      '                box->result["off_pose_readmission_frames"] = int64_t(box->result.get("off_pose_readmission_frames", 0)) + 1;\n'
                      '            }\n            return;\n        }', publish)
        self.assertLess(publish.index("if (!get_camera_transform().is_equal_approx(box->pose)) {"),
                        publish.index("box->submitted = true;"))
        self.assertIn('test_game_image->result["off_pose_readmission_frames"] = int64_t(0);', bridge)
        # Review #1678: the cache bytes are handed over once and never deep-copied per poll.
        box_result = bridge.split("static Dictionary gs_game_1_box_result(", 1)[1].split("\n}\n", 1)[0]
        self.assertLess(box_result.index('r_box.result.erase("sh_bytes");'), box_result.index("r_box.result.duplicate(true)"))
        self.assertIn('r_box.result["sh_taken"] = true;', box_result)
        image_poll = bridge.split("Dictionary GaussianSplatRenderer::_test_gs_game_1_image_poll(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("return gs_game_1_box_result(*test_game_image.ptr(), false);", image_poll)
        self.assertNotIn(".duplicate(true)", image_poll)
        sh_poll = bridge.split("Dictionary GaussianSplatRenderer::_test_gs_game_1_sh_poll(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("gs_game_1_box_result(*box.ptr(), true)", sh_poll)
        request = bridge.split("Dictionary GaussianSplatRenderer::_test_gs_game_1_sh_reference_request(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn('!state.hlod_streamer->_test_upload_hold()) { result["error"] = "upload_hold_absent"', request)
        self.assertIn("!tile->_test_refresh_sh_cache()", request)
        release = bridge.split("Dictionary GaussianSplatRenderer::_test_gs_game_1_release_hold(", 1)[1].split("\n}\n", 1)[0]
        self.assertLess(release.index("test_game_sh_reference->cancelled = true;"), release.index("_test_set_upload_hold(false)"))
        for name in ("_test_gs_game_1_sh_reference_request", "_test_gs_game_1_sh_poll"):
            self.assertIn(f'ClassDB::bind_method(D_METHOD("{name}"', bridge)
        tile = (renderer / "tile_renderer.cpp").read_text(encoding="utf-8")
        upload = tile.split("bool _upload_param_buffer(", 1)[1].split("\n\t}\n", 1)[0]
        self.assertIn("renderer.test_sh_frame.force = params_gpu.sh_config[3] != 0.0f;", upload)
        self.assertLess(upload.index("build_params("), upload.index("renderer.test_sh_frame.force"))
        refresh = tile.split("bool TileRenderer::_test_refresh_sh_cache() {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("!sh_cache_buffers.clear_color_cache(_get_resource_device())", refresh)
        self.assertIn("sh_cache_needs_full_update = true;", refresh)
        # The control is the production invalidation hook switched off, nothing else.
        publisher = (renderer / "resident_instance_contract_publisher.cpp").read_text(encoding="utf-8")
        hook = publisher.split("void hlod_invalidate_content_range(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("if (GSSplatIdentityTestControl::disable_cache_invalidation.load()) { return; }", hook)
        self.assertIn('disable_cache_invalidation.store(p_control == "C1");', bridge)
        # Harness: every record of every readmitted node; sentinel entries are not compared.
        compare = self._harness_function("_c1_compare")
        for text in ("for local in range(splats):", "if y == 0:", "if x == 0:", "if x == y:",
                     'row["first_only" if x != 0 else "neither_evaluated"] += 1',
                     "(int(pages[slot]) * PAGE_SPLATS + local % PAGE_SPLATS) * 4",
                     "absi((x & 0x7FF) - (y & 0x7FF))", "absi(((x >> 22) & 0x3FF) - ((y >> 22) & 0x3FF))"):
            self.assertIn(text, compare)
        script = (ROOT / "tests/runtime/gs_game_1_harness.gd").read_text(encoding="utf-8")
        self.assertIn("const C1_TOLERANCE_QUANTA = 0\n", script)
        self.assertIn('var result: Dictionary = await _native("_test_gs_game_1_sh_poll", [reference])',
                      self._harness_function("_wait_sh"))
        identity = self._harness_function("_identity")
        self.assertIn('var c1 = {"oracle": "sh_cache_first_readmission_vs_fresh_evaluation"', identity)
        self.assertIn('c1["comparison"] = _c1_compare(sh_first, sh_reference)', identity)
        self.assertNotIn("_count_diff(first, reference)", identity)
        self.assertNotIn('_setting(PIPE + "sh_amortization_divisor", 1)', identity)
        verdict = (ROOT / "tests/runtime/gs_game_1_verdict.py").read_text(encoding="utf-8")
        self.assertIn('C1_ORACLE = "sh_cache_first_readmission_vs_fresh_evaluation"', verdict)

    def test_c1_precondition_and_w1_stable_baseline(self):
        # Decision 2026-12-12 (#1678 phase 2). Run 48914156538: the C1 control read only
        # sentinel zeros on the readmitted pages; the precondition comes through the normal
        # route (evict drawn tenants just before readmission) and is checked, never assumed.
        identity = self._harness_function("_identity")
        vacate_call = "vacate = await _vacate_drawn_pages(before_ids, _pages(before, before_ids))"
        self.assertIn(vacate_call, identity)
        self.assertLess(identity.index("var churn = await _churn(before)"), identity.index(vacate_call))
        self.assertLess(identity.index(vacate_call), identity.index('_native("_test_gs_game_1_image_request", [churn["evicted_nodes"], target_pose])'))
        self.assertIn('"precondition": _c1_precondition(vacate, sh_first)}', identity)
        unmet = 'c1["not_run_reason"] = "C1 precondition unmet: %s" % c1["precondition"]["reason"]'
        self.assertLess(identity.index(unmet), identity.index('c1["comparison"] = _c1_compare(sh_first, sh_reference)'))
        vacate = self._harness_function("_vacate_drawn_pages")
        for text in ("if not node[\"resident\"] or id in drawn_now or id in ids or not _drawn_tenancy.has(id):",
                     "pages != _drawn_tenancy[id] or pages.any(func(p): return p in old_pages)",
                     'await _native("_test_gs_game_1_evict", [candidates])', "var settled = await _settle()"):
            self.assertIn(text, vacate)
        self.assertNotIn("buffer_update", vacate)
        precondition = self._harness_function("_c1_precondition")
        self.assertIn('out["met"] = true', precondition)
        self.assertLess(precondition.index("elif not uncovered.is_empty():"), precondition.index('out["met"] = true'))
        churn = self._harness_function("_churn")
        self.assertLess(churn.index('var obs = await _native("_test_gs_game_1_observe")'), churn.index("_note_drawn_tenancy(obs)"))
        # W1: the baseline is two identical consecutive readbacks, bound by the deadline.
        self.assertIn("var baseline = await _stable_image()", identity)
        self.assertIn('"baseline_stability": baseline["proof"]', identity)
        stable = self._harness_function("_stable_image")
        self.assertIn("if previous != null and sha == previous_sha and Time.get_ticks_msec() - start <= DEADLINE_MS:", stable)
        self.assertIn('return {"image": previous, "proof": {"stable": false', stable)
        # Product fix: the update frame draws the stored (unpacked) colour.
        binning = (ROOT / "modules/gaussian_splatting/shaders/tile_binning.glsl").read_text(encoding="utf-8")
        update = binning.split("        if (use_cache) {\n", 1)[1].split("GS_DEBUG_INCREMENT(sh_cache_updates);", 1)[0]
        self.assertIn("sh_color_cache.colors[gaussian_idx] = packed_sh;", update)
        self.assertIn("sh_color = gs_unpack_color_r11g11b10(packed_sh);", update)

    def test_w1_baseline_follows_a_conditioning_churn_and_keeps_the_first_visit(self):
        # Run 48600903860: first pose-A visit 62 nodes (bc47...), every return 64
        # (5b6b...). The first visit is recorded beside the conditioned baseline.
        identity = self._harness_function("_identity")
        head = identity.split("for divisor in [8, 0]:", 1)[0]
        self.assertIn('var first_visit = await _native("_test_gs_game_1_observe")', head)
        self.assertIn("var conditioning = await _churn(first_visit)", head)
        self.assertLess(head.index("var first_visit ="), head.index("await _churn(first_visit)"))
        self.assertLess(head.index("await _churn(first_visit)"), head.index('var conditioned = await _native("_test_gs_game_1_observe")'))
        for key in ('"first_visit_digest": first_digest', '"conditioned_digest": conditioned_digest',
                    '"differs": first_digest != conditioned_digest', '"first_visit_nodes": _drawn_ids(first_visit)'):
            self.assertIn(key, head)
        self.assertIn('_raw["rows"]["W1"] = {"arms": arms, "path_dependence": path_dependence}', identity)

    def test_r1_unreached_levels_get_a_tree_derived_pose(self):
        # Run 48600903860: levels 5 and 7 never drawn from pose A (camera inside the
        # root's sphere; level-5 nodes behind it). Extra poses come from the tree.
        regions = self._harness_function("_regions_rows")
        extra = regions.split("var extra_poses: Array = []", 1)[1].split('_raw["rows"]["R1"]', 1)[0]
        self.assertIn("if level in observed_lods:", extra)
        self.assertIn("var view = await _r1_view(tree, level)", extra)
        self.assertNotRegex(extra, r"expected_lods\s*(\.append|=|\+=)")
        self.assertIn('"extra_poses": extra_poses', regions)
        view = self._harness_function("_r1_view")
        self.assertIn('obs.get("nodes", [])', view)
        self.assertNotIn("hlod_drawn_node_ids", view)
        self.assertNotIn("_drawn_", view)
        self.assertIn('var radius = float(best["edge"]) * sqrt(3.0) * 0.5', view)
        self.assertIn("var distance = radius * 1.5 + 20.0", view)

    def test_r2_probes_are_in_view_and_spread_over_drawn_nodes(self):
        # Run 48600903860: 32 probes from one node, 0/32 colour-valid in both arms.
        rows = self._harness_function("_r2_r3")
        # A coroutine call without await would let _run() clear the bridge first.
        self.assertIn("\tawait _r2_r3(target)\n", self._harness_function("_regions_rows"))
        self.assertIn('_camera.is_position_in_frustum(splat["position"])', rows)
        self.assertIn("if per_node >= 2 or keys.size() >= 32:", rows)
        self.assertIn('" found no in-frustum target-region probe"', rows)
        self.assertIn('"not_run_reason": "R2 probes not colour-valid: 0/%d, %s" % [keys.size(), where]', rows)
        # Run 48733442190: 0/32 again. A capture without an authored change, first,
        # separates unreachable probes from the tint-change frame; counts on every branch.
        self.assertLess(rows.index("var plain = await _capture(keys, target)\n"),
                        rows.index("var capture = await _capture(keys, target, -1, func(): _overrides[target].tint = Color(0, 1, 0))"))
        self.assertIn('var counts = {"probes": keys.size(), "plain_valid_probes": plain_valid,\n'
                      '\t\t\t"first_valid_probes": first_valid, "return_valid_probes": return_valid}', rows)
        self.assertEqual(rows.count("}.merged(counts)"), 3)

    def test_w4_probes_are_in_view_and_a_missing_row_names_why(self):
        # Locally all 64 W4 probes came from the first drawn node, outside the
        # view: 0/64 colour-valid, so W4 never measured. One in-frustum probe per
        # node gave 21/27 colour-valid.
        rows = self._harness_function("_deformation_rows")
        rock = rows.split("# Rock region:", 1)[1]
        self.assertIn('_camera.is_position_in_frustum(splat["position"])', rock)
        self.assertIn('"not_run_reason": "W4 found no in-frustum zero-weight rock-region probe"', rock)
        self.assertIn('"not_run_reason": "W4 probes not colour-valid: 0/%d" % keys.size()', rock)

    def test_null_drawn_ids_name_why_w3_o2_w4_cannot_run(self):
        # Local O2 control arm: hlod_drawn_node_ids was null at pose A, every
        # helper iterated it ("Unable to iterate on object of type 'Nil'") and
        # W3, O2 and W4 silently disappeared.
        self.assertIn('if ids is Array or ids is PackedInt32Array or ids is PackedInt64Array:', self._harness_function("_drawn_ids"))
        rows = self._harness_function("_deformation_rows")
        self.assertIn('if _drawn_ids(obs).is_empty():', rows)
        self.assertIn('for row in ["W3", "O2", "W4"]:', rows)
        self.assertNotIn('obs.get("stats", {}).get("hlod_drawn_node_ids", [])', rows)

    def test_r1_expected_levels_come_from_the_tree_never_from_the_sweep(self):
        # PR #1532 review: expected_lods built from what the tau sweep drew let a
        # level the sweep never reached (5 and 7 locally) drop out of the oracle, so
        # the remaining levels could PASS. ADR §7 R1 is "at every LOD level".
        regions = self._harness_function("_regions_rows")
        sweep = regions.split("for tau in [", 1)
        self.assertEqual(len(sweep), 2)
        before, inside = sweep[0], sweep[1].split('_raw["rows"]["R1"]', 1)[0]
        # Derived once, before any tau, from the tree's nodes and the asset's region volume.
        self.assertRegex(before, r"var tree = _region_levels\(await _native\(\"_test_gs_game_1_observe\"\), \"mid\"\)\n")
        self.assertIn('var expected_lods: Array = tree.get("levels", [])', before)
        self.assertNotRegex(inside, r"expected_lods\s*(\.append|=|\+=)")
        self.assertNotIn("_has_region(", inside)
        levels = self._harness_function("_region_levels")
        self.assertIn('.get_basename() + ".manifest.json"', levels)
        self.assertIn('obs.get("nodes", [])', levels)
        self.assertNotIn("hlod_drawn_node_ids", levels)
        self.assertNotIn("_drawn_", levels)
        # An unreached level is named and makes the row NOT_RUN, never PASS.
        tail = regions.split('_raw["rows"]["R1"]', 1)[1]
        self.assertIn('"unreached_lods": unreached', tail)
        self.assertIn('"not_run_reason"', tail)

    def test_p1_reports_viewport_gpu_time_beside_the_gs_pass_time(self):
        sample = self._harness_function("_sample_frames")
        self.assertIn("viewport_set_measure_render_time(root.get_viewport_rid(), true)", sample)
        self.assertIn('rec["viewport_gpu_ms"] = RenderingServer.viewport_get_measured_render_time_gpu(root.get_viewport_rid())', sample)
        self.assertIn('target["gpu_frame_ms"] = timing.get("gpu_coherent_total_ms")', sample)
        # The verdict reports the viewport times in P1's breakdown only; that they
        # never decide P1's state is proven in test_gs_game_1_verdict.py
        # (test_p1_breakdown_never_decides_the_state).
        rec = sample.split("var rec = {", 1)[1]
        for key in ("viewport_cpu_ms", "frame_setup_cpu_ms", "process_ms", "physics_ms"):
            self.assertIn(f'rec["{key}"] = ', rec)

    def test_p1_frame_ms_spans_consecutive_post_draw_boundaries(self):
        # #1552: frame_ms ran from the loop top to post_draw, so the harness's own
        # statistics/ledger work after post_draw fell outside every sample (run
        # 45497531161: 23.373 s of samples in a 24.214 s window). Each sample must
        # be the interval between two consecutive post_draw boundaries, so all
        # per-sample work, the harness's included, lands inside some interval.
        sample = self._harness_function("_sample_frames")
        head, loop = sample.split('\tfor sample in range(int(_plan["samples"])):\n', 1)
        loop = loop.split("\tvar sampled_end", 1)[0]
        self.assertRegex(head, r"\n\tawait RenderingServer\.frame_post_draw\n\tvar start = Time\.get_ticks_usec\(\)\n"
                               r"\tvar previous_boundary = start\n")
        self.assertEqual(loop.count("await RenderingServer.frame_post_draw"), 1)
        self.assertIn("\t\tawait RenderingServer.frame_post_draw\n\t\tvar end = Time.get_ticks_usec()\n", loop)
        self.assertEqual(loop.count('"frame_ms":'), 1)
        frame_ms = loop.index('"frame_ms": float(end - previous_boundary) / 1000.0')
        advance = loop.index("\t\tprevious_boundary = end\n")
        self.assertLess(frame_ms, advance)
        # Nothing after the advance may start a new interval of its own.
        self.assertNotIn("previous_boundary =", loop[advance + len("\t\tprevious_boundary = end\n"):])
        # The forcing control's delay sits after the boundary, where the old window
        # never reached; the lane never sets it, so a production arm cannot.
        self.assertLess(advance, loop.index("OS.delay_usec(forcing_delay_usec)"))
        self.assertIn('_plan.get("p1_forcing_out_of_window_delay_ms", 0)', sample)
        lane = (ROOT / "tests/runtime/gs_game_1_lane.py").read_text(encoding="utf-8")
        self.assertNotIn("p1_forcing_out_of_window_delay_ms", lane)
        tail = sample.split('_raw["rows"]["P1"] = ', 1)[1].split("\n", 1)[0]
        for key in ('"frame_basis": "post_draw_to_post_draw"', '"capture_start_usec": start',
                    '"capture_end_usec": previous_boundary', '"forcing_out_of_window_delay_ms"'):
            self.assertIn(key, tail)

    def test_p1_fixture_is_a_capture_of_what_sample_frames_writes(self):
        # The verdict tests' P1 baseline is a trimmed producer capture. It must not
        # drift from the producer: every key it carries is one _sample_frames()
        # writes, and every frame key the verdict reads is in the capture, so the
        # verdict tests exercise each field on real values.
        import gzip
        import json
        fixture = ROOT / "tests/runtime/flythrough/fixtures/gs_game_1/p1_subject_frames.json.gz"
        capture = json.loads(gzip.decompress(fixture.read_bytes()).decode("utf-8"))
        self.assertIn("Producer capture, not hand-authored", capture["capture"])
        m = capture["measurement"]
        sample = self._harness_function("_sample_frames")
        frame_keys = set().union(*(f.keys() for f in m["frames"]))
        self.assertEqual(frame_keys, set(m["frames"][0]), "frames carry different key sets")
        for key in sorted(frame_keys | (set(m) - {"frames"})):
            with self.subTest(key=key):
                self.assertRegex(sample, r'"' + re.escape(key) + r'"\s*:|\["' + re.escape(key) + r'"\]\s*=',
                                 "fixture key the harness never writes")
        spec = importlib.util.spec_from_file_location("gs_game_1_verdict_for_fixture",
                                                      ROOT / "tests/runtime/gs_game_1_verdict.py")
        verdict = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(verdict)
        read = {key for _, key in verdict.P1_BREAKDOWN} | {
            "sample", "frame", "gpu_frame", "gpu_frame_valid", "frame_ms", "gpu_frame_ms", "spawn",
            "boundary_usec", "harness_ms", "drawn_frames", "input_digest"}
        self.assertLessEqual(read, frame_keys, "a frame key the verdict reads is absent from the capture")
        self.assertEqual(m["frame_basis"], verdict.P1_FRAME_BASIS)

    def test_l2_spot_lights_what_pose_a_sees(self):
        # L2 measures spot shadows at pose A. A spot aimed at (0, 0, -10) lit nothing
        # visible from there (a splat wall at about z = 13 hides that ground), so the
        # row read 0 shadow pixels however the shadow path behaved. Like omni[0], the
        # spot must light the splats facing the pose-A camera: its cone must reach the eye.
        script = (ROOT / "tests/runtime/gs_game_1_harness.gd").read_text(encoding="utf-8")
        number = r"(-?\d+(?:\.\d+)?)"
        vector = rf"Vector3\({number}, {number}, {number}\)"

        def vec(match, at=0):
            return [float(match.group(at + k)) for k in (1, 2, 3)]

        pose = script.split("func _pose_a() -> void:", 1)[1].split("\nfunc ", 1)[0]
        eye = vec(re.search(rf"_camera\.look_at_from_position\({vector}", pose))
        position = vec(re.search(rf"\n\t_spot\.position = {vector}\n", script))
        target = vec(re.search(rf"\n\t_spot\.look_at\({vector}, Vector3\.UP\)\n", script))
        spot_range = float(re.search(rf"\n\t_spot\.spot_range = {number}\n", script).group(1))
        self.assertNotIn("_spot.spot_angle", script, "the cone check assumes Godot's default 45 degree spot angle")
        axis = [t - p for t, p in zip(target, position)]
        to_eye = [e - p for e, p in zip(eye, position)]
        length = lambda v: sum(c * c for c in v) ** 0.5
        cosine = sum(a * b for a, b in zip(axis, to_eye)) / (length(axis) * length(to_eye))
        self.assertGreater(cosine, math.cos(math.radians(45.0)), "pose-A eye is outside the spot cone")
        self.assertLess(length(to_eye), spot_range, "pose-A eye is beyond the spot range")

    def test_postflight_finalizes_before_artifacts(self):
        text = (ROOT / ".github/workflows/gs_game_1.yml").read_text(encoding="utf-8")
        self.assertLess(text.index("id: contention_postflight"), text.index("--finalize-postflight"))
        self.assertLess(text.index("--finalize-postflight"), text.index("name: Upload synthetic report"))
        self.assertIn("steps.contention_postflight.outcome", text)

    def test_every_arm_carries_the_clock_of_its_timed_frames(self):
        """#1835: samples before and after the timed frames do not count, and no recording fault ends an arm."""
        import json
        lane = self._lane("game_lane_clock")
        state = {"sources": {"gpu": {"samples": [{"unix_time": t, "graphics_mhz": mhz} for t, mhz in
                                                 ((9.0, 210.0), (11.0, 1965.0), (12.0, 1575.0), (15.0, 975.0))]}}}
        plan = {"job_id": "job", "control": "none", "dynamics": True}

        def arm(timed, recording):
            class Recorder:
                def __init__(self, output):
                    self.output = output

                def __enter__(self):
                    assert not self.output.exists(), "the recording of an earlier arm is still there"

                def __exit__(self, *_exc):
                    if recording:
                        self.output.write_text(json.dumps(state), encoding="utf-8")

            def run(cmd, log, runner, timeout):
                (out / "runs/a/raw.json").write_text(json.dumps({
                    "completed": True, "job_id": "job", "run": "a", "control": "none", "dynamics": True, "sampling_only": False,
                    "tests_enabled": True, "ledger_cap_verified": True, "rows": {"P1": {}}, "frames": [], **timed}), encoding="utf-8")
                return 0
            with tempfile.TemporaryDirectory() as temporary, mock.patch.object(lane.dispatch, "_run_logged", run), \
                    mock.patch.object(lane.gpu_state, "Recorder", Recorder):
                out = Path(temporary)
                (out / "runs/a").mkdir(parents=True)
                (out / "runs/a/gpu_state.json").write_text("{}", encoding="utf-8")
                return lane.run_arm("godot", "project", plan, out, "a")
        raw = arm({"timed_unix": [10.0, 14.0]}, True)
        self.assertEqual(raw["gpu_clock"], {"mhz": [1965.0, 1575.0]})
        self.assertEqual(raw["rows"], {"P1": {}})
        for timed, recording in (({}, True), ({"timed_unix": [10.0, 14.0]}, False)):
            raw = arm(timed, recording)
            self.assertEqual(raw["gpu_clock"]["mhz"], [])
            self.assertTrue(raw["gpu_clock"]["reason"])
            self.assertEqual(raw["rows"], {"P1": {}})

    def test_the_harness_gives_the_timed_window_as_clock_time(self):
        body = self._harness_function("_sample_frames")
        self.assertIn('_raw["timed_unix"] = [ticks_began + float(start) / 1000000.0, ticks_began + float(previous_boundary) / 1000000.0]', body)
        self.assertGreater(body.index("var ticks_began"), body.index("var sampled_end"), "the clock is read within the timed samples")


if __name__ == "__main__":
    unittest.main()
