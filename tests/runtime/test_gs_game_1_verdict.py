"""Constructed verdict inputs, except P1: mutated copies of a real producer capture. ADR dynamics §7."""
import copy
import gzip
import importlib.util
import json
from pathlib import Path
import unittest

HERE = Path(__file__).resolve().parent
SPEC = importlib.util.spec_from_file_location("gs_game_1_verdict", HERE / "gs_game_1_verdict.py")
V = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(V)


def frames(ms=12.0, count=20):
    return [{"sample": i, "input_digest": f"pose-{i}", "frame": i + 1,
             "gpu_frame": i + 1, "frame_ms": ms, "gpu_frame_ms": ms,
             "gpu_frame_valid": True, "spawn": i == 10} for i in range(count)]


# P1 inputs are mutated copies of a real producer capture (tests/AGENTS.md: never
# hand-author a producer-format fixture). See the fixture's own "capture" field;
# test_gs_game_1_contract.py ties its keys to what _sample_frames() writes.
P1_FIXTURE = HERE / "flythrough" / "fixtures" / "gs_game_1" / "p1_subject_frames.json.gz"
P1_CAPTURE = json.loads(gzip.decompress(P1_FIXTURE.read_bytes()).decode("utf-8"))


def p1_captured():
    return copy.deepcopy(P1_CAPTURE["measurement"])


def stretch(m, extra_ms, every=1, only=None):
    """Lengthen captured intervals by extra_ms of harness work after the boundary.

    Every later boundary and the capture end move with it, so the mutated record
    still tiles its window: what changes is only how long the selected samples are.
    """
    extra, shift = round(extra_ms * 1000), 0
    for i, f in enumerate(m["frames"]):
        if (only is None and i % every == 0) or i == only:
            shift += extra
            f["frame_ms"] += extra / 1000
            f["harness_ms"] += extra / 1000
        f["boundary_usec"] += shift
    m["capture_end_usec"] += shift
    return m


def captured_p95(m):
    return V.percentile([f["frame_ms"] for f in m["frames"]], .95)


def p2_runs(on=(13.0, 13.0, 13.0), off=(12.0, 12.0, 12.0)):
    """Six constructed runs. Sample 0 of every run is its own, so no two captures are
    equal; it can only lower the pair's p95 sample set by one of 20 and never sets it."""
    level = {True: iter(on), False: iter(off)}
    runs = []
    for index, (name, dynamics) in enumerate(V.P2_RUNS):
        run = {"run": name, "dynamics": dynamics, "frames": frames(next(level[dynamics]))}
        run["frames"][0]["frame_ms"] = 8.0 + index / 8 if dynamics else 16.0 + index / 8
        runs.append(run)
    return {"runs": runs}


def identity(changed=0):
    return {"arms": [{"divisor": d, "wind_time_scale": 0, "wind_nonzero": True,
                      "hysteresis": "disabled", "settled": True,
                      "drawn_nodes_before": [2], "evicted_nodes": [2], "preoccupied_pages": [3],
                      "pages_before": [3], "pages_after": [7],
                      "drawn_digest_before": "abc", "drawn_digest_after": "abc",
                      "frames_compared": 2, "baseline_sha256": "baseline",
                      "comparisons": [{"changed_pixels": changed, "image_sha256": "image"}, {"changed_pixels": 0, "image_sha256": "image"}], "changed_frames": changed,
                      "upload_hold_after": False, "effective_sh_divisor": [max(d, 1)] * 2,
                      "baseline_stability": {"stable": True, "readbacks": 2, "sha256": "baseline"}} for d in (8, 0)],
            "path_dependence": {"first_visit_digest": "first", "first_visit_nodes": [2, 4],
                                "conditioned_digest": "abc", "conditioned_nodes": [2], "differs": True,
                                "first_visit_settled": True, "conditioned_settled": True,
                                "conditioning_churn_complete": True}}


def c1(mismatched=0):
    """A constructed C1 SH-cache comparison (harness _c1_compare shape)."""
    pages = [{"node": 2, "splats": 4, "pages": [7]}, {"node": 3, "splats": 2, "pages": [9]}]
    first = {"frame": 20, "absent_at_arm": [2, 3, 5], "first_readmitted_nodes": [2, 3], "upload_hold": True, "off_pose_readmission_frames": 0,
             "sh_frame": {"valid": True, "serial": 20, "current_serial": 20, "bands": 3, "divisor": 8,
                          "phase": 4, "force": False},
             "sh_nodes": copy.deepcopy(pages)}
    reference = {"frame": 23, "upload_hold": True, "same_pose": True, "undrawn_nodes": [],
                 "sh_frame": {"valid": True, "serial": 23, "current_serial": 23, "bands": 3, "divisor": 8,
                              "phase": 7, "force": True},
                 "sh_nodes": copy.deepcopy(pages)}
    nodes = [{"node": 2, "splats": 4, "pages": 1, "read": 4, "compared": 3, "mismatched": mismatched,
              "first_unevaluated": 1, "first_only": 0, "neither_evaluated": 0, "max_quanta": [mismatched, 0, 0], "same_pages": True},
             {"node": 3, "splats": 2, "pages": 1, "read": 2, "compared": 1, "mismatched": 0,
              "first_unevaluated": 0, "first_only": 0, "neither_evaluated": 1, "max_quanta": [0, 0, 0], "same_pages": True}]
    return {"oracle": V.C1_ORACLE, "divisor": 8, "crossfade": True, "readmitted_fades": [0.5, 1.0], "fade_pairs": 0,
            "hold_release": {"released": True}, "native_first_frame": first, "native_reference_frame": reference,
            "precondition": {"met": True, "reason": "", "vacate": {"vacated_pages": [7, 9, 11]},
                             "readmitted_pages": [7, 9], "uncovered_pages": []},
            "comparison": {"tolerance_quanta": 0, "page_splats": 1024, "nodes": nodes, "mismatch_samples": []}}


def record():
    measurements = {
        "P1": p1_captured(),
        "P2": p2_runs(),
        "H1": {"settled": True, "nonresident_drawn": 0, "missing_nodes": 0, "expected_nodes": 8},
        "W1": identity(),
        "W2": {"errors_px": [0.1], "samples": 1, "children_displacement_px": 2.0, "distance_fade": 1.0},
        "W3": {"errors_shadow_texels": [0.1], "samples": 1},
        "W4": {"weight_zero_displacement_px": [0.0], "samples": 1},
        "C1": c1(),
        "R1": {"lods": [{"level": 0, "region_pixels": 8, "tinted_pixels": 8, "foreign_pixels": 0}],
               "expected_lods": [0], "expected_source": "tree_region_volume"},
        "R2": {"set_frame": 20, "same_frame_effect": True, "survives_far_evict_near": True},
        "R3": {"hidden_region_sort_records": 0, "hidden_region_shadow_pixels": 0,
               "visible_region_records": 4},
        "S1": {"before_drawn_nodes": 8, "spawn_drawn_nodes": [8, 8], "root_nodes": 1, "new_asset": True},
        "O2": {"object_offsets_px": [0.1], "caster_colour_offsets_texels": [0.1]},
        "L1": {"lit_pixels": 8, "lighting_verified": True},
        "L2": {"hlod": True, "omni_splat_shadow_pixels": 8, "spot_splat_shadow_pixels": 8,
               "omni_brighter_pixels": 0, "spot_brighter_pixels": 0},
        "M1": {"ledger_bytes": 100, "external_vram_bytes": 120, "upload_bytes_per_second": 10},
        "F3": {"region_keyed_interior_bytes": 110, "single_region_interior_bytes": 100,
               "world": "synthetic T0", "producer": "B2"},
    }
    # The harness stamps every row measured after C1's window with the hold it observed.
    for row in V.HOLD_STAMPED_ROWS:
        measurements[row]["upload_hold_after"] = False
    bad = copy.deepcopy(measurements)
    bad["P1"] = stretch(p1_captured(), 25.0) | {"calibration": {"attempts": 2,
        "bounded_attempts": 8, "calibrated": True, "iterations": 4096,
        "samples": [{"iterations": 1024, "measurement": {"stall_ms": 10, "stall_valid": True}},
                    {"iterations": 4096, "measurement": {"stall_ms": 31, "stall_valid": True}}]}, "stalled_frame_count": len(P1_CAPTURE["measurement"]["frames"][::10]),
        "stalls": [{"frame": f["frame"], "stall_ms": 31, "stall_valid": True}
                   for f in P1_CAPTURE["measurement"]["frames"][::10]]}
    bad["H1"]["nonresident_drawn"] = 1
    bad["W1"] = identity(1) | {"upload_hold_after": False}
    bad["W2"]["errors_px"] = [1]
    bad["W3"]["errors_shadow_texels"] = [2]
    bad["W4"]["weight_zero_displacement_px"] = [1]
    bad["C1"] = c1(mismatched=1)
    bad["R1"]["lods"][0]["foreign_pixels"] = 1
    bad["R2"]["same_frame_effect"] = False
    bad["R3"]["hidden_region_sort_records"] = 2
    bad["S1"]["spawn_drawn_nodes"] = [1]
    bad["O2"]["object_offsets_px"] = [1]
    return {"schema": "gs-game-1/raw/v1", "job_id": "constructed-job",
            "hardware": "RTX 3080", "ledger_cap_bytes": 8_000_000_000,
            "approximation": V.O6_LABEL, "subject_run": "subject",
            "rows": {k: {"measurement": m, "control": {"job_id": "constructed-job",
                "run": "control-" + k, "switch_observed": True,
                "measurement": bad[k]}} for k, m in measurements.items()}}


class VerdictTests(unittest.TestCase):
    def evaluate(self, r=None):
        return V.verdict(record() if r is None else r)

    def test_all_rows_and_o6(self):
        result = self.evaluate()
        self.assertEqual(set(result["rows"]), set(V.ROW_IDS))
        self.assertIn(V.O6_LABEL, V.markdown(result))
        self.assertIn("16.7", V.markdown(result))
        self.assertEqual(result["rows"]["O1"]["state"], V.O1_STATE)
        for row in V.CONTROLLED:
            expected = V.MEASURED if row in ("R2", "S1") else "PASS"
            self.assertEqual(result["rows"][row]["state"], expected, row)

    def test_a_requested_route_budget_decides_the_report_state(self):
        def report(requested, status, effective=4915 * 1024 ** 2, **other):
            r = record()
            arm = {"route_budget": {"requested_mb": requested, "status": status, "effective_bytes": effective, "source": "setting"}}
            r.update(route_vram_budget_mb=requested, subject=arm, dynamics_off=arm,
                     p2_repeats={name: arm for name, _ in V.P2_RUNS[2:]}, controls={row: arm for row in V.CONTROLLED}, **other)
            return self.evaluate(r)
        baseline = self.evaluate()
        self.assertNotIn(baseline["state"], ("FAIL", "INVALID"))
        self.assertIn("none requested; the renderer used: not known.", V.markdown(baseline))
        for status, state in (("OK", baseline["state"]), ("FAIL", "FAIL"), ("INVALID", "INVALID"), ("MISSING", "NOT_RUN")):
            result = report(4915, status)
            self.assertEqual(result["state"], state, status)
            self.assertEqual(result["rows"], baseline["rows"])
        self.assertIn("4915 MiB requested, **OK**; the renderer used: 4915.0 MiB (setting).", V.markdown(report(4915, "OK")))
        self.assertIn("used: 0.0 MiB (setting)", V.markdown(report(4915, "FAIL", 0)))
        self.assertIn("used: not known", V.markdown(report(4915, "MISSING", None)))
        # Without a request nothing is judged; an arm that flew without the request proves nothing.
        self.assertEqual(report(0, "MISSING")["state"], baseline["state"])
        flown = {"route_budget": {"requested_mb": 0, "status": "OK"}}
        lost = record() | {"route_vram_budget_mb": 4915, "subject": flown, "dynamics_off": flown,
                           "p2_repeats": {name: flown for name, _ in V.P2_RUNS[2:]}, "controls": {row: flown for row in V.CONTROLLED}}
        self.assertEqual(self.evaluate(lost)["route_budget"]["state"], "NOT_RUN")

    def test_each_controlled_row_needs_its_own_red_same_job_control(self):
        for row in V.CONTROLLED:
            for mutation in ("missing", "green", "other_job", "same_run", "unobserved"):
                with self.subTest(row=row, mutation=mutation):
                    r = record()
                    item = r["rows"][row]
                    c = item["control"]
                    if mutation == "missing": del item["control"]
                    if mutation == "green": c["measurement"] = copy.deepcopy(item["measurement"])
                    if mutation == "other_job": c["job_id"] = "other"
                    if mutation == "same_run": c["run"] = r["subject_run"]
                    if mutation == "unobserved": c["switch_observed"] = False
                    self.assertNotIn(self.evaluate(r)["rows"][row]["state"],
                                     ("PASS", V.NO_CONTROL_PASS, V.MEASURED))

    def test_missing_row_or_control_is_not_run(self):
        for row in V.ROW_IDS:
            if row == "O1": continue
            r = record()
            del r["rows"][row]
            self.assertEqual(self.evaluate(r)["rows"][row]["state"], "NOT_RUN", row)
        for row in V.CONTROLLED:
            r = record()
            del r["rows"][row]["control"]
            self.assertEqual(self.evaluate(r)["rows"][row]["state"], "NOT_RUN", row)

    def test_named_not_run_reason_reaches_the_report_and_never_passes(self):
        reason = "churn cannot reach full eviction: 44/63; 13 non-drawn non-ancestor nodes stay resident"
        for row in ("W1", "C1", "R2"):
            r = record()
            r["rows"][row]["measurement"]["not_run_reason"] = reason
            out = self.evaluate(r)["rows"][row]
            self.assertEqual(out["state"], "NOT_RUN", row)
            self.assertEqual(out["measurement"], {"reason": reason}, row)
            self.assertIn(reason, V.markdown(self.evaluate(r)))
        # An empty or non-string reason is not a reason: the row is judged as before.
        baseline = self.evaluate()["rows"]["W1"]["state"]
        for value in ("", None, 0):
            r = record()
            r["rows"]["W1"]["measurement"]["not_run_reason"] = value
            self.assertEqual(self.evaluate(r)["rows"]["W1"]["state"], baseline)

    def test_w1_digest_mismatch_invalid_in_either_arm(self):
        for divisor in (0, 8):
            r = record()
            for arm in r["rows"]["W1"]["measurement"]["arms"]:
                if arm["divisor"] == divisor: arm["drawn_digest_after"] = "different"
            self.assertEqual(self.evaluate(r)["rows"]["W1"]["state"], "INVALID")

    def test_w1_arm_counts_only_at_the_divisor_the_renderer_ran(self):
        # Run 48895176811: the "divisor 8" arm ran at divisor 1 (setting never reloaded).
        for index, value in ((0, [1, 1]), (0, [8, 1]), (1, [8, 8]), (0, None)):
            with self.subTest(index=index, value=value):
                r = record()
                arm = r["rows"]["W1"]["measurement"]["arms"][index]
                if value is None:
                    del arm["effective_sh_divisor"]
                else:
                    arm["effective_sh_divisor"] = value
                self.assertEqual(self.evaluate(r)["rows"]["W1"]["state"], "NOT_RUN")

    def test_w1_requires_the_entire_oracle(self):
        for field, value in (("preoccupied_pages", []), ("pages_after", [3]),
                             ("drawn_nodes_before", [2, 3]), ("baseline_sha256", ""),
                             ("comparisons", [{"changed_pixels": -1, "image_sha256": ""}]),
                             ("wind_time_scale", 1), ("wind_nonzero", False),
                             ("hysteresis", "unknown"), ("settled", False)):
            r = record()
            r["rows"]["W1"]["measurement"]["arms"][0][field] = value
            self.assertNotEqual(self.evaluate(r)["rows"]["W1"]["state"], "PASS", field)

    def test_w1_baseline_must_be_stable_at_the_static_camera(self):
        # Lane C1 (#1678): the divisor-0 arm's first image after the reload differed by
        # 434 px from the next ones. A baseline that never repeats is a changed frame.
        for arm in (0, 1):
            for value, expected in ((None, "NOT_RUN"), ({"stable": False, "readbacks": 9, "last_sha256": ["a", "b"]}, "FAIL"),
                                    ({"stable": True, "readbacks": 2, "sha256": "other"}, "INVALID"),
                                    ({"stable": True, "readbacks": 2}, "NOT_RUN"), ({"readbacks": 2}, "NOT_RUN")):
                with self.subTest(arm=arm, value=value):
                    r = record()
                    a = r["rows"]["W1"]["measurement"]["arms"][arm]
                    if value is None:
                        a.pop("baseline_stability")
                    else:
                        a["baseline_stability"] = value
                    out = self.evaluate(r)["rows"]["W1"]
                    self.assertEqual(out["state"], expected)
                    if expected == "FAIL":
                        self.assertEqual(out["measurement"]["unstable_baseline_divisors"], [(8, 0)[arm]])

    def test_w1_path_dependence_is_required_and_reported_never_a_pass(self):
        # Run 48600903860: the first pose-A visit drew 62 nodes, every return 64. The
        # baseline follows a conditioning churn; the first visit stays on record.
        result = self.evaluate()["rows"]["W1"]
        self.assertEqual(result["state"], "PASS")
        self.assertEqual(result["path_dependence"]["state"], V.MEASURED)
        self.assertTrue(result["path_dependence"]["differs"])
        self.assertIn("W1 path dependence (finding, never a pass)", V.markdown(self.evaluate()))
        for mutation in ("absent", "empty_digest", "lying_differs", "no_nodes"):
            with self.subTest(mutation=mutation):
                r = record()
                p = r["rows"]["W1"]["measurement"]["path_dependence"]
                if mutation == "absent": del r["rows"]["W1"]["measurement"]["path_dependence"]
                if mutation == "empty_digest": p["first_visit_digest"] = ""
                if mutation == "lying_differs": p["differs"] = False
                if mutation == "no_nodes": p["first_visit_nodes"] = []
                out = self.evaluate(r)["rows"]["W1"]
                self.assertIn(out["state"], ("NOT_RUN", "INVALID"), mutation)
                self.assertNotEqual(out["path_dependence"]["state"], V.MEASURED, mutation)
        # The finding is reported even when the row itself cannot run.
        r = record()
        r["rows"]["W1"]["measurement"]["not_run_reason"] = "churn"
        self.assertEqual(self.evaluate(r)["rows"]["W1"]["path_dependence"]["state"], V.MEASURED)

    def test_rows_measured_under_a_leaked_c1_hold_are_invalid(self):
        # PR #1675 review: an unanswered readmission request could set the hold after
        # its release and freeze the residency for every later row.
        for row in V.HOLD_STAMPED_ROWS:
            with self.subTest(row=row):
                r = record()
                r["rows"][row]["measurement"]["upload_hold_after"] = True
                self.assertEqual(self.evaluate(r)["rows"][row]["state"], "INVALID", row)
                r = record()
                del r["rows"][row]["measurement"]["upload_hold_after"]
                self.assertEqual(self.evaluate(r)["rows"][row]["state"], "NOT_RUN", row)
        # Also a named NOT_RUN row turns INVALID when it ran under the hold.
        r = record()
        r["rows"]["R2"]["measurement"] = {"not_run_reason": "R2 probes not colour-valid: 0/4", "upload_hold_after": True}
        self.assertEqual(self.evaluate(r)["rows"]["R2"]["state"], "INVALID")
        for arm_index in (0, 1):
            for value in (True, None):
                r = record()
                arm = r["rows"]["W1"]["measurement"]["arms"][arm_index]
                if value is None:
                    del arm["upload_hold_after"]
                else:
                    arm["upload_hold_after"] = value
                self.assertIn(self.evaluate(r)["rows"]["W1"]["state"], ("INVALID", "NOT_RUN"))
        # C1 itself is measured inside its own window.
        r = record()
        r["rows"]["C1"]["measurement"]["upload_hold_after"] = True
        self.assertEqual(self.evaluate(r)["rows"]["C1"]["state"], "PASS")

    def test_w1_path_dependence_needs_settled_cuts_and_a_complete_conditioning(self):
        for key in ("first_visit_settled", "conditioned_settled", "conditioning_churn_complete"):
            with self.subTest(key=key):
                r = record()
                r["rows"]["W1"]["measurement"]["path_dependence"][key] = False
                out = self.evaluate(r)["rows"]["W1"]
                self.assertEqual(out["path_dependence"]["state"], "NOT_RUN", key)
                self.assertEqual(out["state"], "NOT_RUN", key)
        out = self.evaluate()["rows"]["W1"]["path_dependence"]
        self.assertEqual(out["arm_baselines_equal_conditioned"], [True, True])

    def test_c1_sh_oracle_passes_only_on_equal_entries_and_reports_counts(self):
        out = self.evaluate()["rows"]["C1"]
        self.assertEqual(out["state"], "PASS")
        self.assertEqual((out["measurement"]["compared"], out["measurement"]["mismatched"]), (4, 0))
        # Entries neither pass evaluated are not compared, but visible.
        self.assertEqual((out["measurement"]["first_only"], out["measurement"]["neither_evaluated"]), (0, 1))
        self.assertEqual(out["measurement"]["tolerance_quanta"], 0)
        self.assertEqual(V.C1_TOLERANCE_QUANTA, 0)
        r = record()
        r["rows"]["C1"]["measurement"] = c1(mismatched=1)
        out = self.evaluate(r)["rows"]["C1"]
        self.assertEqual(out["state"], "FAIL")
        self.assertEqual(out["measurement"]["max_quanta_rgb"], [1, 0, 0])
        # Owner decision 2026-12-11: the fade does not enter the SH colour; fades are
        # reported, not judged (a pixel oracle needed them, the data oracle does not).
        r = record()
        r["rows"]["C1"]["measurement"]["readmitted_fades"] = [0.0]
        out = self.evaluate(r)["rows"]["C1"]
        self.assertEqual(out["state"], "PASS")
        self.assertEqual(out["measurement"]["readmitted_fades"], [0.0])

    def test_c1_control_that_stays_green_fails_the_row(self):
        # Invalidation switched off must show stale entries; if it does not, the
        # oracle could not see the defect and the row is FAIL, never PASS.
        r = record()
        r["rows"]["C1"]["control"]["measurement"] = c1()
        out = self.evaluate(r)["rows"]["C1"]
        self.assertEqual(out["state"], "FAIL")
        self.assertEqual(out["control_state"], "PASS")
        r = record()
        r["rows"]["C1"]["control"]["measurement"]["comparison"]["nodes"][0]["compared"] = 0
        r["rows"]["C1"]["control"]["measurement"]["comparison"]["nodes"][0]["first_unevaluated"] = 4
        r["rows"]["C1"]["control"]["measurement"]["comparison"]["nodes"][0]["mismatched"] = 0
        r["rows"]["C1"]["control"]["measurement"]["comparison"]["nodes"][0]["max_quanta"] = [0, 0, 0]
        self.assertEqual(self.evaluate(r)["rows"]["C1"]["state"], "NOT_RUN")

    def test_c1_every_check_of_the_sh_oracle_is_load_bearing(self):
        def first(m): return m["native_first_frame"]
        def ref(m): return m["native_reference_frame"]
        def node(m, i): return m["comparison"]["nodes"][i]
        mutations = {
            "oracle": (lambda m: m.pop("oracle"), "NOT_RUN"),
            "crossfade": (lambda m: m.update(crossfade=False), "NOT_RUN"),
            "not_absent": (lambda m: first(m).update(absent_at_arm=[2]), "INVALID"),
            "first_hold": (lambda m: first(m).update(upload_hold=False), "NOT_RUN"),
            "reference_hold": (lambda m: ref(m).update(upload_hold=False), "NOT_RUN"),
            "first_sh_frame": (lambda m: first(m).pop("sh_frame"), "NOT_RUN"),
            "first_sh_invalid": (lambda m: first(m)["sh_frame"].update(valid=False), "NOT_RUN"),
            "first_other_frame": (lambda m: first(m)["sh_frame"].update(serial=19), "NOT_RUN"),
            "first_stale_record": (lambda m: first(m)["sh_frame"].update(current_serial=21), "NOT_RUN"),
            "first_divisor": (lambda m: first(m)["sh_frame"].update(divisor=1), "NOT_RUN"),
            "first_forced": (lambda m: first(m)["sh_frame"].update(force=True), "NOT_RUN"),
            "reference_not_forced": (lambda m: ref(m)["sh_frame"].update(force=False), "NOT_RUN"),
            "reference_other_frame": (lambda m: ref(m)["sh_frame"].update(serial=22), "NOT_RUN"),
            "reference_divisor": (lambda m: ref(m)["sh_frame"].update(divisor=1), "NOT_RUN"),
            "reference_before": (lambda m: (ref(m).update(frame=20), ref(m)["sh_frame"].update(serial=20, current_serial=20)), "NOT_RUN"),
            "reference_pose": (lambda m: ref(m).update(same_pose=False), "NOT_RUN"),
            "reference_undrawn": (lambda m: ref(m).update(undrawn_nodes=[3]), "NOT_RUN"),
            "reference_undrawn_absent": (lambda m: ref(m).pop("undrawn_nodes"), "NOT_RUN"),
            "first_node_missing": (lambda m: first(m)["sh_nodes"].pop(), "NOT_RUN"),
            "reference_node_missing": (lambda m: ref(m)["sh_nodes"].pop(), "NOT_RUN"),
            "pages_moved": (lambda m: ref(m)["sh_nodes"][0].update(pages=[8]), "NOT_RUN"),
            "comparison": (lambda m: m.pop("comparison"), "NOT_RUN"),
            "comparison_error": (lambda m: m["comparison"].update(error="sizes differ"), "NOT_RUN"),
            "tolerance": (lambda m: m["comparison"].update(tolerance_quanta=1), "INVALID"),
            "comparison_node_missing": (lambda m: m["comparison"]["nodes"].pop(), "NOT_RUN"),
            "same_pages": (lambda m: node(m, 0).update(same_pages=False), "NOT_RUN"),
            "unread": (lambda m: node(m, 0).update(read=3, first_unevaluated=0), "NOT_RUN"),
            "uncompared_node": (lambda m: node(m, 1).update(compared=0, first_only=0, neither_evaluated=2), "NOT_RUN"),
            "counts": (lambda m: node(m, 0).update(first_unevaluated=0), "INVALID"),
            "mismatch_over_compared": (lambda m: node(m, 1).update(mismatched=2, max_quanta=[1, 0, 0]), "INVALID"),
            "quanta_lie": (lambda m: node(m, 0).update(mismatched=1), "INVALID"),
            # Review round 1 (#1678).
            "bands_differ": (lambda m: ref(m)["sh_frame"].update(bands=2), "NOT_RUN"),
            "bands_absent": (lambda m: ref(m)["sh_frame"].pop("bands"), "NOT_RUN"),
            "off_pose_frames": (lambda m: first(m).update(off_pose_readmission_frames=1), "NOT_RUN"),
            "off_pose_unrecorded": (lambda m: first(m).pop("off_pose_readmission_frames"), "NOT_RUN"),
            "first_only_unrecorded": (lambda m: node(m, 1).pop("first_only"), "NOT_RUN"),
            # Decision 2026-12-12 (#1678 phase 2): precondition and stale first-only entries.
            "first_only_stale": (lambda m: node(m, 1).update(first_only=1, neither_evaluated=0), "FAIL"),
            "precondition_absent": (lambda m: m.pop("precondition"), "NOT_RUN"),
            "precondition_unmet": (lambda m: m["precondition"].update(met=False, reason="uncovered"), "NOT_RUN"),
            "precondition_met_absent": (lambda m: m["precondition"].pop("met"), "NOT_RUN"),
            "precondition_vacate_absent": (lambda m: m["precondition"].pop("vacate"), "NOT_RUN"),
            "precondition_nothing_vacated": (lambda m: m["precondition"]["vacate"].update(vacated_pages=[]), "NOT_RUN"),
            "precondition_uncovered": (lambda m: m["precondition"]["vacate"].update(vacated_pages=[7]), "INVALID"),
        }
        for name, (mutate, expected) in mutations.items():
            with self.subTest(mutation=name):
                r = record()
                mutate(r["rows"]["C1"]["measurement"])
                self.assertEqual(self.evaluate(r)["rows"]["C1"]["state"], expected, name)

    def test_w2_vacuous_probe_is_not_run_in_either_arm(self):
        # Run 45231549548: a probe 270 m from pose A compared 0 px with 0 px and
        # "passed"; its control could not be red either. Neither arm is evidence.
        for arm in ("subject", "control"):
            for field, value in (("children_displacement_px", 0.0), ("children_displacement_px", 0.999),
                                 ("distance_fade", 0.0), ("children_displacement_px", None)):
                with self.subTest(arm=arm, field=field, value=value):
                    r = record()
                    item = r["rows"]["W2"]
                    m = item["measurement"] if arm == "subject" else item["control"]["measurement"]
                    if value is None:
                        del m[field]
                    else:
                        m[field] = value
                    self.assertEqual(self.evaluate(r)["rows"]["W2"]["state"], "NOT_RUN")
        # The floor itself is a pass condition, not a threshold change.
        r = record()
        r["rows"]["W2"]["measurement"]["children_displacement_px"] = 1.0
        self.assertEqual(self.evaluate(r)["rows"]["W2"]["state"], "PASS")

    def test_c1_needs_native_first_readmission_and_reference(self):
        for field in ("native_first_frame", "native_reference_frame", "comparison"):
            r = record()
            del r["rows"]["C1"]["measurement"][field]
            self.assertEqual(self.evaluate(r)["rows"]["C1"]["state"], "NOT_RUN")

    def test_postflight_void_overrides_all_evaluated_rows(self):
        r = record()
        r["invalid_reason"] = "VOID: contention"
        result = self.evaluate(r)
        self.assertEqual(result["state"], "INVALID")
        for row in V.ROW_IDS:
            self.assertEqual(result["rows"][row]["state"], V.O1_STATE if row == "O1" else "INVALID")

    def test_p1_calibration_sampling_and_separation(self):
        for field, value in (("stalled_frame_count", 1), ("stalls", []),
                             ("calibration", {"calibrated": False})):
            r = record()
            r["rows"]["P1"]["control"]["measurement"][field] = value
            self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "NOT_RUN")
        r = record()
        r["rows"]["P1"]["control"]["measurement"]["calibration"]["samples"][-1]["measurement"]["stall_valid"] = False
        self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "NOT_RUN")
        for field, value in (("stall_ms", 29.9), ("stall_valid", False)):
            r = record()
            r["rows"]["P1"]["control"]["measurement"]["stalls"][0][field] = value
            self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "NOT_RUN")

    def test_p1_old_window_frames_are_not_evidence(self):
        # #1552: frames timed from the loop top to post_draw leave the harness's own
        # per-sample work out of P1. A record without the post_draw-to-post_draw
        # basis cannot say what its frame_ms covers, so it never passes.
        for key in ("frame_basis", "capture_start_usec", "capture_end_usec"):
            with self.subTest(missing=key):
                r = record()
                del r["rows"]["P1"]["measurement"][key]
                self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "NOT_RUN")
        r = record()
        r["rows"]["P1"]["measurement"]["frame_basis"] = "loop_top_to_post_draw"
        self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "NOT_RUN")

    def test_p1_frames_must_tile_the_capture_window(self):
        # Run 45497531161: 1,200 samples summed to 23.373 s in a 24.214 s window.
        # A lost interval, or a frame_ms that is not its boundary interval, is a
        # population that does not cover the window: INVALID, never PASS.
        r = record()
        del r["rows"]["P1"]["measurement"]["frames"][5]  # a lost interval
        self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "INVALID")
        # The old loop-top window, rebuilt from the capture: a sample without the
        # harness work that ran after the previous boundary.
        r = record()
        frames = r["rows"]["P1"]["measurement"]["frames"]
        busy = next(f for f in frames if f["harness_ms"] >= 0.5)
        busy["frame_ms"] -= busy["harness_ms"]
        self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "INVALID")
        r = record()
        for f in r["rows"]["P1"]["measurement"]["frames"]:
            f["frame_ms"] -= f["harness_ms"]
        self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "INVALID")
        for key, value in (("boundary_usec", None), ("boundary_usec", -1), ("harness_ms", "1"),
                           ("frame_ms", float("nan"))):
            with self.subTest(malformed=key, value=value):
                r = record()
                r["rows"]["P1"]["measurement"]["frames"][7][key] = value
                self.assertIn(self.evaluate(r)["rows"]["P1"]["state"], ("NOT_RUN", "INVALID"))
        r = record()
        frames = r["rows"]["P1"]["measurement"]["frames"]
        frames[8]["boundary_usec"], frames[9]["boundary_usec"] = frames[9]["boundary_usec"], frames[8]["boundary_usec"]
        self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "INVALID")
        r = record()
        r["rows"]["P1"]["measurement"]["capture_end_usec"] += 841
        self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "INVALID")
        result = self.evaluate()["rows"]["P1"]["measurement"]
        self.assertAlmostEqual(result["interval_sum_ms"], result["capture_window_ms"], places=6)
        self.assertEqual(result["window_tolerance_ms"], V.P1_WINDOW_TOLERANCE_MS)

    def test_p1_out_of_window_delay_worsens_p1_and_is_reported_as_harness_overhead(self):
        # The forcing control's arithmetic: 15 ms of harness work after the boundary
        # (outside the old window) must move P1 from PASS to FAIL, and must show up
        # as harness overhead, not vanish.
        clean = self.evaluate()["rows"]["P1"]
        self.assertEqual(clean["state"], "PASS")
        captured = p1_captured()
        r = record()
        r["rows"]["P1"]["measurement"] = stretch(p1_captured(), 15.0)
        forced = self.evaluate(r)["rows"]["P1"]
        self.assertAlmostEqual(forced["measurement"]["p95_ms"], captured_p95(captured) + 15.0, places=6)
        self.assertNotEqual(forced["state"], "PASS")
        added = 15.0 * len(captured["frames"])
        self.assertAlmostEqual(forced["measurement"]["harness_overhead_ms"]["total"],
                               clean["measurement"]["harness_overhead_ms"]["total"] + added, places=3)
        self.assertGreater(clean["measurement"]["harness_overhead_ms"]["total"], 0.0)

    def test_p1_thresholds_on_the_captured_population(self):
        # ADR §7 P1: p95 <= 25 ms and max at spawn <= 50 ms. Each case moves the
        # real capture just inside and just outside one limit.
        captured = p1_captured()
        p95 = captured_p95(captured)
        self.assertLess(p95, 25.0)
        for margin, state in ((-0.002, "PASS"), (0.002, "FAIL")):
            with self.subTest(p95_margin=margin):
                r = record()
                r["rows"]["P1"]["measurement"] = stretch(p1_captured(), 25.0 - p95 + margin)
                self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], state)
        frames = captured["frames"]
        spawn = max((i for i, f in enumerate(frames) if f["spawn"]), key=lambda i: frames[i]["frame_ms"])
        for margin, state in ((-0.002, "PASS"), (0.002, "FAIL")):
            with self.subTest(spawn_margin=margin):
                r = record()
                extra = 50.0 - frames[spawn]["frame_ms"] + margin
                r["rows"]["P1"]["measurement"] = stretch(p1_captured(), extra, only=spawn)
                self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], state)
        r = record()
        for f in r["rows"]["P1"]["measurement"]["frames"]:
            f["spawn"] = False
        self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "NOT_RUN")

    def test_the_captured_p1_baseline_passes_and_tiles_its_window(self):
        m = p1_captured()
        self.assertEqual(P1_CAPTURE["control"], "none")
        self.assertEqual(m["forcing_out_of_window_delay_ms"], 0)
        self.assertEqual(len(m["frames"]), 1200)
        self.assertEqual({f["drawn_frames"] for f in m["frames"]}, {1})
        out = self.evaluate()["rows"]["P1"]
        self.assertEqual(out["state"], "PASS")
        values = out["measurement"]
        self.assertLessEqual(abs(values["interval_sum_ms"] - values["capture_window_ms"]), V.P1_WINDOW_TOLERANCE_MS)
        self.assertEqual(values["capture_window_ms"], (m["capture_end_usec"] - m["capture_start_usec"]) / 1000)

    def test_p1_reports_each_timing_source_separately_and_names_what_is_absent(self):
        values = self.evaluate()["rows"]["P1"]["measurement"]
        breakdown = values["breakdown_p95_ms"]
        for key in ("gs_gpu_passes", "engine_gpu_viewport", "engine_cpu_viewport", "engine_cpu_frame_setup",
                    "script", "harness", "engine_main_loop"):
            self.assertIn(key, breakdown)
        self.assertEqual(breakdown["gs_gpu_passes"],
                         V.percentile([f["gpu_frame_ms"] for f in P1_CAPTURE["measurement"]["frames"]], .95))
        self.assertIn("present", values["not_measured"])
        # A source the producer did not record is named, never reported as zero.
        r = record()
        for f in r["rows"]["P1"]["measurement"]["frames"]:
            del f["viewport_cpu_ms"]
        values = self.evaluate(r)["rows"]["P1"]["measurement"]
        self.assertNotIn("engine_cpu_viewport", values["breakdown_p95_ms"])
        self.assertIn("engine_cpu_viewport", values["not_measured"])

    def test_p1_breakdown_never_decides_the_state(self):
        r = record()
        for f in r["rows"]["P1"]["measurement"]["frames"]:
            f.update(viewport_gpu_ms=500.0, viewport_cpu_ms=500.0, frame_setup_cpu_ms=500.0,
                     process_ms=500.0, physics_ms=500.0)
        self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "PASS")

    def test_uncontrolled_rows_need_measurement_proof(self):
        for row, field in (("P2", "runs"), ("L1", "lit_pixels"),
                           ("L2", "spot_splat_shadow_pixels"), ("M1", "external_vram_bytes"),
                           ("F3", "single_region_interior_bytes")):
            r = record()
            del r["rows"][row]["measurement"][field]
            self.assertNotIn(self.evaluate(r)["rows"][row]["state"], ("PASS", V.NO_CONTROL_PASS))

    def p2(self, measurement):
        r = record()
        r["rows"]["P2"]["measurement"] = measurement
        out = self.evaluate(r)["rows"]["P2"]
        return out["state"], out["measurement"]

    def test_p2_is_the_mean_over_all_nine_pairs(self):
        # Hand-computed: on 12.5, 14, 13.75 minus off 12, 12.25, 11.5 ms.
        state, m = self.p2(p2_runs(on=(12.5, 14.0, 13.75), off=(12.0, 12.25, 11.5)))
        expected = [0.5, 0.25, 1.0, 2.0, 1.75, 2.5, 1.75, 1.5, 2.25]
        self.assertEqual([(p["on"], p["off"]) for p in m["pairs"]],
                         [(a, b) for a in ("subject", "dynamics-on-2", "dynamics-on-3")
                          for b in ("dynamics-off", "dynamics-off-2", "dynamics-off-3")])
        for pair, value in zip(m["pairs"], expected):
            self.assertAlmostEqual(pair["overhead_p95_ms"], value, places=9)
        self.assertAlmostEqual(m["paired_overhead_p95_ms"], 1.5, places=9)  # 13.5 / 9
        self.assertEqual(sum(v > 1.6 for v in expected), 5)
        # Away from the limit the state follows the mean, not the best or worst pair.
        state, m = self.p2(p2_runs(on=(12.5, 13.0, 15.0)))
        self.assertAlmostEqual(m["paired_overhead_p95_ms"], 1.5, places=9)
        self.assertEqual(m["pairs_above_limit"], 3)
        state, m = self.p2(p2_runs(on=(12.5, 13.0, 14.5)))
        self.assertEqual((state, m["pairs_above_limit"]), (V.NO_CONTROL_PASS, 3))
        state, m = self.p2(p2_runs(on=(12.5, 13.0, 16.0)))
        self.assertEqual((state, m["pairs_above_limit"]), ("FAIL", 3))

    def test_p2_limit_is_inclusive_at_exactly_one_and_a_half(self):
        state, m = self.p2(p2_runs(on=(13.5,) * 3))
        self.assertEqual((state, m["paired_overhead_p95_ms"], m["pairs_above_limit"]), (V.NO_CONTROL_PASS, 1.5, 0))
        state, m = self.p2(p2_runs(on=(13.5 + 1 / 1024,) * 3))
        self.assertEqual((state, m["pairs_above_limit"]), ("FAIL", 9))
        self.assertLess(m["paired_overhead_p95_ms"], 1.501)

    def test_p2_direction_is_on_minus_off(self):
        state, m = self.p2(p2_runs(on=(12.0,) * 3, off=(15.0,) * 3))
        self.assertEqual(state, V.NO_CONTROL_PASS)
        self.assertLess(m["paired_overhead_p95_ms"], 0)
        self.assertEqual(self.p2(p2_runs(on=(15.0,) * 3, off=(12.0,) * 3))[0], "FAIL")

    def test_p2_noise_is_reported_and_never_subtracted(self):
        # Each off run is 1 ms slower on two samples of its own: off/off p95 is 1 ms in
        # both directions. On is 2 ms above the quiet off level: the pair p95 stays 2 ms.
        m = p2_runs(on=(14.0,) * 3)
        off = [r for r in m["runs"] if not r["dynamics"]]
        for i, run in enumerate(off):
            for s in (1 + 2 * i, 2 + 2 * i):
                run["frames"][s]["frame_ms"] = 13.0
        state, out = self.p2(m)
        self.assertEqual(len(out["noise_p95_ms"]["off_off"]["values_ms"]), 6)
        self.assertEqual(len(out["noise_p95_ms"]["on_on"]["values_ms"]), 6)
        self.assertAlmostEqual(out["noise_p95_ms"]["off_off"]["mean_ms"], 1.0, places=9)
        self.assertAlmostEqual(out["noise_p95_ms"]["on_on"]["mean_ms"], 0.0, places=9)
        self.assertAlmostEqual(out["paired_overhead_p95_ms"], 2.0, places=9)
        self.assertEqual(state, "FAIL")

    def test_p2_never_averages_over_fewer_than_nine_valid_pairs(self):
        def drop(m): del m["runs"][3]
        def drop_pair(m): del m["runs"][4:]
        def empty(m): m["runs"][4].update(frames=[], reason="NOT_RUN: producer did not complete successfully")
        def short(m): m["runs"][5]["frames"].pop()
        def digest(m): m["runs"][2]["frames"][7]["input_digest"] = "other"
        def sample(m): m["runs"][3]["frames"][7]["sample"] = 99
        def gpu(m): m["runs"][1]["frames"][0]["gpu_frame_valid"] = False
        def same_name(m): m["runs"][4] = copy.deepcopy(m["runs"][2])
        def same_capture(m): m["runs"][4]["frames"] = copy.deepcopy(m["runs"][2]["frames"])
        def same_off_capture(m): m["runs"][5]["frames"] = copy.deepcopy(m["runs"][1]["frames"])
        def not_interleaved(m): m["runs"].sort(key=lambda r: not r["dynamics"])
        def swapped(m):
            for r in m["runs"]: r["dynamics"] = not r["dynamics"]
        def seventh(m): m["runs"].append(dict(copy.deepcopy(m["runs"][0]), run="dynamics-on-4"))
        def unnamed(m): del m["runs"][0]["run"]
        self.assertEqual(self.p2(p2_runs())[0], V.NO_CONTROL_PASS)
        for mutate in (drop, drop_pair, empty, short, digest, sample, gpu, same_name, same_capture,
                       same_off_capture, not_interleaved, swapped, seventh, unnamed):
            with self.subTest(mutate.__name__):
                m = p2_runs()
                mutate(m)
                state, out = self.p2(m)
                self.assertEqual(state, "NOT_RUN")
                self.assertEqual(set(out), {"reason"})
        m = p2_runs()
        empty(m)
        self.assertIn("dynamics-on-3: NOT_RUN: producer did not complete", self.p2(m)[1]["reason"])

    def test_p2_marks_one_run_that_stands_out_without_judging_it(self):
        self.assertEqual(self.p2(p2_runs())[1]["one_run_stands_out"], [])
        r = record()
        r["rows"]["P2"]["measurement"] = p2_runs(on=(12.0, 15.0, 12.0))
        result = self.evaluate(r)
        out = result["rows"]["P2"]
        self.assertEqual(out["state"], V.NO_CONTROL_PASS)  # Mean 1.0: the dilution the mark exists for.
        self.assertEqual([(s["run"], s["dynamics"]) for s in out["measurement"]["one_run_stands_out"]], [("dynamics-on-2", "on")])
        self.assertAlmostEqual(out["measurement"]["one_run_stands_out"][0]["versus_nearest_sister_run_ms"], 3.0, places=9)
        text = V.markdown(result)
        self.assertIn("**P2 ONE RUN STANDS OUT:** dynamics-on-2 differs from the nearer of its two sister runs by +3.000 ms", text)
        self.assertIn("P2: mean of nine on/off pairs 1.000 ms (limit 1.5 ms); pairs 0.000, 0.000, 0.000, 3.000, 3.000, 3.000, "
                      "0.000, 0.000, 0.000; 3 of 9 above the limit.", text)
        self.assertIn("not subtracted: off/off 0.000 ms, on/on ", text)
        # A slow off run hides overhead; it is marked as well.
        marked = self.p2(p2_runs(off=(12.0, 12.0, 14.0)))[1]["one_run_stands_out"]
        self.assertEqual([(s["run"], s["dynamics"]) for s in marked], [("dynamics-off-3", "off")])
        self.assertNotIn("STANDS OUT", V.markdown(self.evaluate()))

    def test_r1_skipped_level_never_passes(self):
        # PR #1532 review: a level the sweep never reached must stay missing coverage.
        good = {"level": 0, "region_pixels": 8, "tinted_pixels": 8, "foreign_pixels": 0}
        # (a) The tree expects 0, 5 and 7; only 0 was measured: NOT_RUN naming 5 and 7.
        r = record()
        r["rows"]["R1"]["measurement"] = {"lods": [good], "expected_lods": [0, 5, 7], "expected_source": "tree_region_volume",
                                          "upload_hold_after": False}
        out = self.evaluate(r)["rows"]["R1"]
        self.assertEqual(out["state"], "NOT_RUN")
        self.assertIn("[5, 7]", out["measurement"]["reason"])
        # (b) An expected set that is not tree-derived (the circular sweep-derived one)
        # cannot pass, even when it equals what was measured.
        for source in (None, "sweep"):
            r = record()
            m = {"lods": [good], "expected_lods": [0], "upload_hold_after": False}
            if source:
                m["expected_source"] = source
            r["rows"]["R1"]["measurement"] = m
            self.assertEqual(self.evaluate(r)["rows"]["R1"]["state"], "NOT_RUN", source)
        # (c) A measured level outside the tree's set is not coverage either.
        r = record()
        r["rows"]["R1"]["measurement"]["lods"].append(dict(good, level=3))
        self.assertEqual(self.evaluate(r)["rows"]["R1"]["state"], "NOT_RUN")

    def test_l2_missing_shadow_is_fail(self):
        r = record()
        r["rows"]["L2"]["measurement"]["spot_splat_shadow_pixels"] = 0
        self.assertEqual(self.evaluate(r)["rows"]["L2"]["state"], "FAIL")

    def test_l2_shadow_only_takes_light_away(self):
        # The run of 25 December passed with these pixel counts. Its report had no brighter pixels yet. The same steps with a program
        # of that day changed 487199 pixels, and in all of them the picture with the shadow was the brighter one.
        r = record()
        r["rows"]["L2"]["measurement"].update(omni_splat_shadow_pixels=486446, omni_brighter_pixels=486446, spot_splat_shadow_pixels=66225)
        self.assertEqual(self.evaluate(r)["rows"]["L2"]["state"], "FAIL")
        for light in ("omni", "spot"):
            r = record()
            r["rows"]["L2"]["measurement"][light + "_brighter_pixels"] = 1
            self.assertEqual(self.evaluate(r)["rows"]["L2"]["state"], "FAIL", light)
            for unmeasured, state in ((None, "NOT_RUN"), (-1, "INVALID")):  # -1: the two pictures could not be compared.
                r["rows"]["L2"]["measurement"][light + "_brighter_pixels"] = unmeasured
                self.assertEqual(self.evaluate(r)["rows"]["L2"]["state"], state, light)

    def test_no_adr_number_never_passes(self):
        for row in ("L1", "L2", "M1", "R2", "S1"):
            self.assertEqual(self.evaluate()["rows"][row]["state"], V.MEASURED, row)
        self.assertEqual(self.evaluate()["rows"]["P2"]["state"], V.NO_CONTROL_PASS)
        self.assertEqual(self.evaluate()["rows"]["F3"]["state"], V.NO_CONTROL_PASS)

    def test_numeric_boundaries_and_missing_validity(self):
        for row, field, bad in (("W2", "errors_px", [0.5001]),
                                ("W3", "errors_shadow_texels", [1.0001]),
                                ("W4", "weight_zero_displacement_px", [0.0001])):
            r = record()
            r["rows"][row]["measurement"][field] = bad
            self.assertEqual(self.evaluate(r)["rows"][row]["state"], "FAIL")
        r = record()
        r["rows"]["P1"]["measurement"]["frames"][0]["gpu_frame_valid"] = False
        self.assertEqual(self.evaluate(r)["rows"]["P1"]["state"], "NOT_RUN")

    def test_threshold_quotes_are_verbatim(self):
        text = (HERE.parents[1] / "docs/architecture/adr-dynamics-on-hlod.md").read_text(encoding="utf-8")
        result = self.evaluate()
        for row in V.ROW_IDS:
            line = next(s for s in text.splitlines() if s.startswith(f"| {row} |"))
            quote = line.split("|")[3].strip()
            self.assertEqual(result["rows"][row]["adr_threshold"], quote)
        expectations = json.loads((HERE / "gs_game_1_expectations.json").read_text(encoding="utf-8"))
        self.assertNotIn("upload_threshold", expectations)
        # The control column too: a rewritten ADR control must reach the contract.
        for row, contract in expectations["rows"].items():
            line = next(s for s in text.splitlines() if s.startswith(f"| {row} |"))
            self.assertEqual(contract["control_verbatim"], line.split("|")[4].strip(), row)


class ClockNoteTests(unittest.TestCase):
    """#1835: P1 and P2 with the GPU clock of their timed frames. A note, never a state."""

    def record(self, **changed):
        clock = {name: {"gpu_clock": {"mhz": [1965.0, 1950.0]}} for name, _ in V.P2_RUNS}
        clock.update({name.replace("_", "-"): {"gpu_clock": {"mhz": mhz}} for name, mhz in changed.items()})
        return {"schema": "gs-game-1/raw/v1", "rows": {}, "subject": clock.pop("subject"), "dynamics_off": clock.pop("dynamics-off"),
                "p2_repeats": clock}

    def test_a_steady_clock(self):
        p1, p2 = V.clock_notes(self.record())
        self.assertTrue(p1.startswith("P1 at 1950 to 1965 MHz (2 samples"), p1)
        self.assertTrue(p2.startswith("P2 at 1950 to 1965 MHz (12 samples"), p2)
        self.assertNotIn("**", p1 + p2)

    def test_p2_needs_one_clock_across_all_its_runs(self):
        """Each run is steady for itself, but one ran at a lower clock than the others."""
        p1, p2 = V.clock_notes(self.record(dynamics_on_3=[1575.0, 1575.0]))
        self.assertNotIn("**", p1)
        self.assertIn("**clock not stable**, it varied by 20 %", p2)
        self.assertIn("the row keeps its state", p2)
        self.assertIn("dynamics-on-3 1575 to 1575", p2)

    def test_a_run_without_samples_is_not_a_steady_clock(self):
        p1, p2 = V.clock_notes(self.record(dynamics_off_2=[]))
        self.assertNotIn("**", p1)
        self.assertIn("P2, **clock not known** in dynamics-off-2", p2)
        for note in V.clock_notes({"rows": {}}):
            self.assertIn("**clock not known**", note)

    def test_the_report_shows_the_notes_and_no_state_changes(self):
        import tempfile
        with tempfile.TemporaryDirectory() as folder:
            results = [V.write_report(r, Path(folder)) for r in (self.record(), self.record(subject=[1965.0, 1575.0]), {"rows": {}, "subject": 5})]
            shown = (Path(folder) / "verdict.md").read_text(encoding="utf-8")
        self.assertIn("P1 and P2, **clock not known**: AttributeError", shown)
        self.assertIn("**clock not stable**", V.markdown(results[1]))
        self.assertEqual(results[0]["state"], results[1]["state"])
        self.assertEqual({k: v["state"] for k, v in results[0]["rows"].items()}, {k: v["state"] for k, v in results[1]["rows"].items()})


if __name__ == "__main__":
    unittest.main()
