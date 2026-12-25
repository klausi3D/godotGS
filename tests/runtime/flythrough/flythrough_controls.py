#!/usr/bin/env python3
"""Forcing controls of the beyond-VRAM fly-through (BV-13a, ADR sections 7.3 pass 1 and 8.5).

A control forces one gate family to fire and asserts the exact `(gate, verdict,
reason)` tuple the BV-09 verdict module (`flythrough_verdict.py`) reports for it.
The run is INVALID when any control's observed tuple differs from its expected
one: a wrong verdict, a wrong reason, an unexpected INVALID, or a harness failure
or crash (a probe that wrote no summary has no tuple, so it differs). A control
whose expected verdict is INVALID passes when it ends with exactly that INVALID
and reason: it proves the validity check fires.

ADR 8.5 also asks that every *other* entry in the control process be evaluable.
Here that means its signal was present: the verdict module classifies every entry
(`evidence`, #1390), and an entry whose evidence is not "present" (an absent or
unreadable signal, a checkpoint without its cap_fit record, no evaluator, no tier
value, an unknown status, or no classification at all) is not evaluable and the
control is INVALID. A FAIL or an INVALID the module computed from present
signals is evaluable (the forced setting itself makes V7 INVALID, for example).
V1 is exempt: contention is judged once for the whole job, at postflight.

V10 (BV-13a-2b): every control process writes its own D-14 record (`mincore`
residency of T0 right before the probe, the probe tree's block-read bytes, the
path oracle of the control's summary; `world_cache.cold_cache_record`) and is
judged on it, so the controls never borrow the main probe's cold proof and run
alone with `controls_only`. T0 is warm after the main probe, so V10 is usually a
present-evidence INVALID `cache_warm` for every control; that is evaluable. C-warm
forces it on purpose: it reads every T0 file through the page cache right before
its probe (the per-run verify without the fadvise after it, ADR 8.5 "fadvise
skipped"). A record that cannot be measured (no `mincore`, no `resource`) is
MISSING, so the control is INVALID, never PASS.

Every control runs the BV-07 probe (`run_probe.py --control ID`) on T0, one
repetition, no sweep, and is judged against tier A's frozen values with T0 as
the gate world. The forcing lives in `CONTROLS` below, the only place that
defines it; `run_probe.py` reads it. Controls whose gate or forcing prerequisite
has not landed are listed in `ABSENT` with the package that brings them; they
are never faked (ADR 8.1: a gate without its prerequisite is absent).

**HLOD arm** (`HLOD_CONTROLS`, decision N10): five controls on the admitted Tier A tree, after the cold
probe, one repetition each. They force what the weekly run has to notice: the route draws nothing, detail
stays missing, nothing is evicted, a setting changes during the run, the tree was not cold. T0 is not used, because no HLOD tree of it is admitted in this lane.

Pure except `run_controls()` and `run_hlod_controls()`, which runs the probe per control through an
injectable runner. Standard library only.
"""

from __future__ import annotations

import json
import re
import subprocess
import sys
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import flythrough_verdict as fv  # noqa: E402
import world_cache as wc  # noqa: E402

SCHEMA = "godotgs-flythrough-controls/1"
CONTROLS_FILE = "controls.json"
#: Controls are judged against the only gated tier's frozen values (ADR 8.3: A on the 3080).
THRESHOLDS_TIER = "A"
CONTROL_WORLD = "T0"
CONTROL_PASSES = 1
#: Contention is one record for the whole job, written at postflight, after the controls.
EXEMPT_FROM_EVALUABLE = ("V1",)

BUDGET_KEY = "rendering/gaussian_splatting/streaming/vram_budget_mb"
CAP_KEY = "rendering/gaussian_splatting/streaming/max_chunks_in_vram"

#: id -> how it is forced, what the probe changes, and the expected tuple.
#: `project_settings` override the tuned settings from the first frame; `inject` changes
#: project settings at runtime once the named checkpoint of the named pass has settled
#: and keeps them for `hold_s` seconds of held frames (they are not restored).
CONTROLS: Dict[str, Dict[str, Any]] = {
    "C-starve": {
        "how": "T0, effective budget 256 MB (ADR 8.5)",
        "project_settings": {BUDGET_KEY: 256},
        "expected": ("G6", fv.FAIL, "settle_deadline_missed"),
    },
    "C-off": {
        "how": "T0 at the tuned settings: the whole world fits the budget and the chunk cap, so the streamer "
               "never evicts (M1 run 42512864344: T0 0 evictions); the flat arm's streaming is idle",
        "expected": ("V9-evictions", fv.INVALID, "not_streaming"),
    },
    "C-settings": {
        "how": "T0, chunk cap 480 -> 400 at runtime while C3 holds (a drift inside a checkpoint hold, #1383 item 2)",
        "inject": {"pass_index": 0, "checkpoint": "C3", "hold_s": 2.0, "project_settings": {CAP_KEY: 400}},
        "expected": ("V7", fv.INVALID, "settings_drifted"),
    },
    "C-warm": {
        "how": "T0 read through the page cache right before the probe and not dropped: the per-run verify "
               "without its fadvise (ADR 8.5 'fadvise skipped', D-14 items 1-3)",
        "warm_cache": True,
        "expected": ("V10", fv.INVALID, fv.CACHE_WARM),
    },
}

PAGE_SPLATS = 1024  # one atlas page (GSQ and chunk route geometry alike)
POOL_KEY = "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb"

#: The HLOD arm's controls. `node` overrides the world node's settings from the first frame.
HLOD_CONTROLS: Dict[str, Dict[str, Any]] = {
    "H-dark": {
        "how": "the world node is hidden at C5 of the only repetition: the next moving segment shows nothing",
        "inject": {"pass_index": 0, "checkpoint": "C5", "hold_s": 0.5, "project_settings": {}, "hide_world": True},
        "expected": ("G16h-view", fv.FAIL, "incomplete_view"),
    },
    "H-starve": {
        "how": "node pool of 256 MB: the detail that the checkpoints ask for does not fit",
        "project_settings": {POOL_KEY: 256},
        "expected": ("M1h-settle", fv.INVALID, "detail_missing"),
    },
    "H-coarse": {
        "how": "an error limit no node reaches: the coarsest level serves every view, and nothing has to be evicted",
        "node": {"hlod_tau_px": 1000000.0},
        "expected": ("V9h-evictions", fv.INVALID, "not_streaming"),
    },
    "H-settings": {
        "how": "node pool set to 1024 MB while C3 holds: the settings of the run change between two measured frames",
        "inject": {"pass_index": 0, "checkpoint": "C3", "hold_s": 2.0, "project_settings": {POOL_KEY: 1024}},
        "expected": ("V7h-settings", fv.INVALID, "settings_drifted"),
    },
    "H-warm": {
        "how": "the tree is read through the page cache right before the probe and not dropped",
        "warm_cache": True,
        "expected": ("V10h-cold", fv.INVALID, fv.CACHE_WARM),
    },
}
#: Measured on the RTX 3080: 242 to 326 s per control. The probe ends its Godot process first; a control that is only
#: killed from outside would leave Godot on the GPU. All five stay inside the workflow step's 60 minutes.
HLOD_GODOT_TIMEOUT_S = 420
HLOD_CONTROL_TIMEOUT_S = 540
#: V10h is judged on the cold main probe only; the controls run on a warm tree.
HLOD_EXEMPT = (*EXEMPT_FROM_EVALUABLE, "V10h-cold")

#: Controls of ADR 8.5 that do not run here, and why. Never counted as passing.
ABSENT: Dict[str, str] = {
    "C-blind": "V9 drawn floor absent from the thresholds: the manifest's checkpoint count is a no-LOD upper bound "
               "(M1 drawn/expected 0.14-0.82), the LOD-aware expected count comes with BV-13b's settle oracle",
    "C-lod": "G11 / G11q need T-ref and the quality module (BV-13b, BV-26a)",
    "C-drop": "G6 missing_chunks needs the manifest's expected set as the settle oracle (BV-13b); "
              "the flat settle uses the engine's own needed set",
    "C-shift/C-flip": "G12 beacons (BV-13b)",
    "C-read": "G9 absent: the flat chunk route publishes no read-error counter yet",
    "C-decode": "G9 absent: the flat chunk route publishes no gsq_* decode-error counter yet",
    "C-cap": "G10 judges overlap-record drops at the checkpoints since #1393, but the instance-count clamp a "
             "100k visible cap forces (instance_count_overflow_events) is not in G10's signal yet",
    "C-cap-h": "HLOD arm, G10h (M3, BV-16c)",
    "C-revisit": "G13 needs pass B captures (BV-13b)",
    "C-codec-D": "codec arms (BV-C6)",
}

#: ADR 8.5 proofs that are doctests, run by the lane's `doctest_proofs` step on the
#: release-tests producer binary (D-10: `optimize=speed_trace dev_build=no tests=yes`):
#: name -> the exact doctest case (no wildcard, so the filter selects that case alone)
#: and the file that defines it.
DOCTEST: Dict[str, Dict[str, str]] = {
    "C-thrash": {
        "case": "[GaussianSplatting][VRAMBudgetRegulator] BV-08a thrash is visible-set refetch in a "
                "wall-clock window (C-thrash)",
        "file": "modules/gaussian_splatting/tests/test_vram_budget_regulator.h",
    },
}

#: ADR 8.5 release-build doctest mutation proofs whose counter or fault injection does not
#: exist yet. Listed, never counted as passing (ADR 8.1: absent until the prerequisite).
DOCTEST_ABSENT: Dict[str, str] = {
    "G7": "no retire counter with an injected-fault doctest; G7 is absent from the thresholds (BV-14)",
    "G8": "no generation counter is published; G8 is absent from the thresholds",
    "G9": "no invariant / read / decode counter on the flat route; G9 is absent from the thresholds",
    "G3": "HLOD arm (M3)",
    "G2a": "no injected budget-overrun doctest yet; G2a is judged live from peak VRAM over the effective budget",
    "G10h-a": "HLOD arm renderer overflow (BV-16c, M3)",
}

_DOCTEST_CASES = re.compile(
    r"\[doctest\] test cases:\s*(\d+)\s*\|\s*(\d+)\s+passed\s*\|\s*(\d+)\s+failed(?:\s*\|\s*(\d+)\s+skipped)?")
_DOCTEST_ASSERTIONS = re.compile(r"\[doctest\] assertions:\s*(\d+)\s*\|\s*(\d+)\s+passed\s*\|\s*(\d+)\s+failed")
_DOCTEST_STATUS = re.compile(r"\[doctest\] Status:\s*(\w+)")
#: A case that skips itself is counted as passed by doctest (#817): never a proof.
DOCTEST_SKIP_MARKERS = ("GS_ENV_SKIP", "Skipping test")


def judge_doctest(proof: str, case: str, exit_code: Optional[int], output: str) -> Dict[str, Any]:
    """One doctest proof from the binary's output. PASS needs exactly the one case run, with assertions."""
    rec: Dict[str, Any] = {"proof": proof, "case": case, "exit_code": exit_code}
    cases, asserts, status = (_DOCTEST_CASES.search(output), _DOCTEST_ASSERTIONS.search(output),
                              _DOCTEST_STATUS.search(output))
    if not (cases and asserts and status):
        rec.update(status=fv.INVALID, reason=f"no doctest summary (exit {exit_code}): the case did not run")
        return rec
    run, passed, failed = (int(cases.group(i)) for i in (1, 2, 3))
    rec.update(cases_run=run, cases_passed=passed, cases_failed=failed,
               assertions=int(asserts.group(1)), assertions_failed=int(asserts.group(3)), doctest_status=status.group(1))
    if run != 1:
        rec.update(status=fv.INVALID, reason=f"the filter selected {run} cases, needs exactly this one")
    elif any(marker in output for marker in DOCTEST_SKIP_MARKERS):
        rec.update(status=fv.INVALID, reason="the case skipped itself: a skip is not a proof")
    elif failed or rec["assertions_failed"] or passed != 1 or status.group(1) != "SUCCESS" or exit_code != 0:
        rec.update(status=fv.FAIL, reason=f"the proof failed: {failed} case(s), {rec['assertions_failed']} "
                                          f"assertion(s) failed, status {status.group(1)}, exit {exit_code}")
    elif rec["assertions"] == 0:
        rec.update(status=fv.INVALID, reason="the case ran no assertion")
    else:
        rec.update(status="PASS", reason=f"{rec['assertions']} assertions passed")
    return rec


def combine_doctests(records: Sequence[dict]) -> Tuple[str, str]:
    """INVALID (a proof that did not run) > FAIL (a proof that failed) > PASS; nothing run: NOT_RUN."""
    if not records:
        return fv.NOT_RUN, "no doctest proof ran"
    for verdict in (fv.INVALID, fv.FAIL):
        bad = [r for r in records if r.get("status") == verdict]
        if bad:
            return verdict, "; ".join(f"{r['proof']}: {r['reason']}" for r in bad)
    if any(r.get("status") != "PASS" for r in records):
        return fv.INVALID, "a proof without a known status"
    return "PASS", f"{len(records)} doctest proofs passed on the release-tests binary"

_REASON_CODE = re.compile(r"^([A-Za-z0-9_]+)")


def reason_code(reason: Any) -> str:
    """The leading token of a verdict reason (`not_streaming: 0 evictions` -> `not_streaming`)."""
    match = _REASON_CODE.match(str(reason or ""))
    return match.group(1) if match else ""


def _evaluated(row: dict) -> bool:
    """#1390: the module's structured classification, never the wording of the reason. Fails closed."""
    return row.get("evidence") == fv.EVIDENCE_PRESENT


def definition(control_id: str) -> Dict[str, Any]:
    return CONTROLS.get(control_id) or HLOD_CONTROLS[control_id]


def forcing_problem(control_id: str, summary: dict, thresholds: dict, cache: Optional[dict] = None) -> Optional[str]:
    """Why the values that the run itself measured do not show the forcing, or None. A control that ends as
    expected without it would prove nothing about the gate."""
    spec = HLOD_CONTROLS[control_id]

    try:
        if "warm_cache" in spec:
            # The gate also says cache_warm for a flight that read nothing. Only pages that were measured in the cache prove
            # the forcing: a mincore that reports none would otherwise pass on the warm tree it failed to see.
            resident, limit = cache["residency"]["resident_fraction"], thresholds["validity"]["V10h-cold"]["tiers"][THRESHOLDS_TIER]
            return None if resident > limit else f"{resident:.2%} of the tree's pages were resident after reading it, a warm tree has over {limit:.0%}"
        world = summary["worlds"][THRESHOLDS_TIER]
        driver = world["driver"]
        if "inject" in spec:
            want = {k: spec["inject"][k] for k in ("checkpoint", "pass_index", "project_settings")}
            done = {k: (driver.get("injected") or {}).get(k) for k in want}
            return None if done == want else f"injected {done}, wanted {want}"
        if "node" in spec:
            off = {k: driver["node_readback"].get(k) for k, v in spec["node"].items() if driver["node_readback"].get(k) != v}
            return f"the node reports {off}, wanted {spec['node']}" if off else None
        pool_mb = spec["project_settings"][POOL_KEY]
        pages = {p["hlod_coverage"]["page_budget"][end] for p in world["flythrough"]["passes"] for end in ("min", "max")}
        page_bytes = PAGE_SPLATS * thresholds["globals"]["gpu_bytes_per_splat"]
        if not pages or not all(0 < n * page_bytes <= pool_mb * 1024 * 1024 for n in pages):
            return f"a page budget of {sorted(pages)} pages is not a pool of {pool_mb} MB"
        return None
    except (KeyError, TypeError, ValueError, AttributeError) as exc:
        return f"not measured: {type(exc).__name__}: {exc}"


def judge(control_id: str, result: Optional[dict], harness_problem: Optional[str] = None) -> Dict[str, Any]:
    """Compare one control's gate verdict with its expected tuple. Pure."""
    gate, verdict, reason = definition(control_id)["expected"]
    exempt = HLOD_EXEMPT if control_id in HLOD_CONTROLS else EXEMPT_FROM_EVALUABLE
    record: Dict[str, Any] = {"control": control_id, "how": definition(control_id)["how"],
                              "expected": [gate, verdict, reason], "observed": None, "not_evaluable": []}
    problems: List[str] = []
    if harness_problem:
        problems.append(harness_problem)
    rows = (result or {}).get("entries") or []
    match = [r for r in rows if r.get("id") == gate]
    if len(match) != 1:
        problems.append(f"no {gate} entry in the gate verdict ({(result or {}).get('reason', 'no verdict')})")
    else:
        row = match[0]
        observed = [gate, row.get("status"), reason_code(row.get("reason"))]
        record["observed"] = observed
        record["observed_reason"] = row.get("reason")
        if observed != [gate, verdict, reason]:
            problems.append(f"observed {tuple(observed)}, expected {(gate, verdict, reason)}")
    for row in rows:
        if row.get("id") in exempt or row.get("id") == gate or row.get("status") == fv.NOT_APPLICABLE:
            continue
        if not _evaluated(row):
            record["not_evaluable"].append(f"{row.get('id')}: {row.get('reason')}")
    if record["not_evaluable"]:
        problems.append(f"{len(record['not_evaluable'])} other entries not evaluable")
    record["status"] = "PASS" if not problems else fv.INVALID
    record["reason"] = "observed tuple equals expected" if not problems else "; ".join(problems)
    return record


def combine(records: Sequence[dict]) -> Tuple[str, str]:
    """INVALID if any control differs from its tuple; with no control run, NOT_RUN, never PASS."""
    if not records:
        return fv.NOT_RUN, "no control ran"
    bad = [r for r in records if r.get("status") != "PASS"]
    if bad:
        return fv.INVALID, "; ".join(f"{r['control']}: {r['reason']}" for r in bad)
    return "PASS", f"{len(records)} controls fired with their expected tuples"


def report(records: Sequence[dict]) -> Dict[str, Any]:
    verdict, reason = combine(records)
    return {"schema": SCHEMA, "verdict": verdict, "reason": reason, "controls": list(records),
            "absent": dict(ABSENT), "doctest": dict(DOCTEST)}


Runner = Callable[..., subprocess.CompletedProcess]


def _host_cache(base_inputs: dict) -> str:
    """D-14 item 4: the disk step's label; without one, `present` (never more than guest-cold)."""
    rec = (base_inputs.get("steps") or {}).get("disk_throughput")
    data = rec.get("data") if isinstance(rec, dict) else None
    label = data.get("host_cache") if isinstance(data, dict) else None
    return label if isinstance(label, str) and label else wc.host_cache_label(None)


def run_controls(
    probe_entry: Path,
    godot_binary: Path,
    world_dir: Path,
    out: Path,
    base_inputs: dict,
    runner: Runner = subprocess.run,
    only: Optional[Sequence[str]] = None,
    thresholds: Any = None,
    timeout_s: float = 2400.0,
    residency_probe: Optional[Callable[[Path], Tuple[int, int]]] = None,
    read_bytes: Callable[[], Optional[int]] = wc.children_read_bytes,
    warm: Callable[[Sequence[Path]], int] = wc.warm_page_cache,
    world_files: Callable[[Path], List[Path]] = wc.world_files,
) -> Dict[str, Any]:
    """Run every control's probe, judge it, write `out/controls.json`. Returns the report.

    `base_inputs` are the lane's verdict inputs (build_info, step records, sha); each
    control's own probe summary replaces the summary in them, and its own D-14 record
    (residency before, read bytes during, its oracle) replaces the probe step's for V10.
    """
    thresholds = fv.load_thresholds() if thresholds is None else thresholds
    host_cache = _host_cache(base_inputs)
    records = []
    for cid in (only or list(CONTROLS)):
        cout = out / cid
        probe_out = cout / "probe"
        probe_out.mkdir(parents=True, exist_ok=True)
        cmd = [sys.executable, str(probe_entry), "--godot-binary", str(godot_binary),
               "--world", f"{CONTROL_WORLD}={world_dir}", "--out", str(probe_out),
               "--no-sweep", "--passes", str(CONTROL_PASSES), "--control", cid]
        harness = None
        residency: Optional[Dict[str, object]] = None
        cache_error: Optional[str] = None
        try:
            files = world_files(world_dir)
            if CONTROLS[cid].get("warm_cache"):
                warm(files)
            residency = wc.residency(files, residency_probe)
        except (OSError, wc.CacheError) as exc:
            cache_error = f"residency unmeasured: {type(exc).__name__}: {exc}"
        before = read_bytes()
        try:
            with (cout / "probe.log").open("w", encoding="utf-8") as log:
                rc = runner(cmd, stdout=log, stderr=subprocess.STDOUT, timeout=timeout_s, check=False).returncode
        except (OSError, subprocess.TimeoutExpired) as exc:
            rc, harness = None, f"harness failure: {type(exc).__name__}: {exc}"
        after = read_bytes()
        summary, summary_error = fv._read_json(probe_out / "summary.json")  # noqa: SLF001
        if rc not in (0, 2) and harness is None:
            # 2 is INVALID, which a control is meant to provoke; 1 is a crashed or failed Godot
            # process and 3 is NOT_RUN: both are harness failures.
            harness = f"harness failure: probe exited {rc}"
        if summary is None and harness is None:
            harness = f"harness failure: {summary_error}"
        delta = after - before if before is not None and after is not None else None
        # Unmeasured residency leaves no record: V10 is MISSING and the control INVALID.
        cold = (wc.cold_cache_record(residency, delta, summary, [CONTROL_WORLD], host_cache)
                if residency is not None else None)
        inputs = dict(base_inputs, summary=summary, summary_error=summary_error, gate_world=CONTROL_WORLD,
                      cold_cache=cold)
        result = fv.evaluate(thresholds, THRESHOLDS_TIER, "flat", inputs)
        (cout / fv.GATE_VERDICT_FILE).write_text(json.dumps(result, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        record = judge(cid, result, harness)
        record["probe_exit_code"] = rc
        record["cold_cache"] = cold if cold is not None else {"error": cache_error}
        records.append(record)
    rep = report(records)
    out.mkdir(parents=True, exist_ok=True)
    (out / CONTROLS_FILE).write_text(json.dumps(rep, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return rep


def run_hlod_controls(probe_cmd: Sequence[str], tree: Path, out: Path, base_inputs: dict, runner: Runner = subprocess.run,
                      only: Optional[Sequence[str]] = None, thresholds: Any = None,
                      residency_probe: Optional[Callable[[Path], Tuple[int, int]]] = None,
                      warm: Callable[[Sequence[Path]], int] = wc.warm_page_cache) -> Dict[str, Any]:
    """Every HLOD control on the admitted tree; `probe_cmd` is the main probe's command without `--out`."""
    thresholds = fv.load_thresholds() if thresholds is None else thresholds
    records = []
    for cid in (only or list(HLOD_CONTROLS)):
        probe_out = out / cid / "probe"
        probe_out.mkdir(parents=True, exist_ok=True)
        cmd = [*probe_cmd, "--passes", str(CONTROL_PASSES), "--control", cid, "--out", str(probe_out),
               "--timeout-s", str(HLOD_GODOT_TIMEOUT_S)]
        rc, harness = None, None
        inputs = dict(base_inputs)
        cache = None
        if HLOD_CONTROLS[cid].get("warm_cache"):
            # Judged on its own record, never on the main probe's. Without a measurement V10h is missing: INVALID.
            try:
                files = wc.world_files(tree)
                warm(files)
                cache = {"residency": wc.residency(files, residency_probe), "host_cache": _host_cache(base_inputs)}
            except (OSError, wc.CacheError) as exc:
                harness = f"harness failure: residency unmeasured: {type(exc).__name__}: {exc}"
            inputs["cold_cache"] = cache
        try:
            with (out / cid / "probe.log").open("w", encoding="utf-8") as log:
                rc = runner(cmd, stdout=log, stderr=subprocess.STDOUT, timeout=HLOD_CONTROL_TIMEOUT_S, check=False).returncode
        except (OSError, subprocess.TimeoutExpired) as exc:
            harness = f"harness failure: {type(exc).__name__}: {exc}"
        summary, summary_error = fv._read_json(probe_out / "summary.json")  # noqa: SLF001
        if rc not in (0, 1, 2) and harness is None:
            harness = f"harness failure: probe exited {rc}"  # 1 is a missed settle or a crash; G1 below tells them apart.
        if summary is None and harness is None:
            harness = f"harness failure: {summary_error}"
        if harness is None and ((summary.get("control") or {}).get("id") != cid or summary.get("arm") != "hlod"):
            harness = "harness failure: the summary does not belong to this control"
        if cache is not None:
            cache["cold_read_bytes"], cache["read_source"] = wc.cold_pass_read_bytes(summary, [THRESHOLDS_TIER])
        result = fv.evaluate(thresholds, THRESHOLDS_TIER, "hlod", dict(inputs, summary=summary, summary_error=summary_error))
        (out / cid / fv.GATE_VERDICT_FILE).write_text(json.dumps(result, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        if harness is None and [r.get("status") for r in result["entries"] if r.get("id") == "G1"] != [fv.PASS]:
            harness = "harness failure: the Godot process did not end cleanly (G1)"
        unforced = None if harness else forcing_problem(cid, summary, thresholds, cache)
        if unforced:
            harness = f"the forcing was not active: {unforced}"
        records.append(dict(judge(cid, result, harness), probe_exit_code=rc, forced=harness is None))
    verdict, reason = combine(records)
    rep = {"schema": SCHEMA, "verdict": verdict, "reason": reason, "controls": records, "absent": {}, "doctest": {}}
    out.mkdir(parents=True, exist_ok=True)
    (out / CONTROLS_FILE).write_text(json.dumps(rep, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return rep


def markdown(rep: dict) -> str:
    lines = [f"Controls (ADR 8.5): **{rep.get('verdict')}** ({rep.get('reason', '')})", "",
             "| Control | Expected | Observed | Status |", "| --- | --- | --- | --- |"]
    for r in rep.get("controls", []):
        lines.append(f"| {r['control']} | {' '.join(map(str, r['expected']))} | "
                     f"{' '.join(map(str, r['observed'] or ['-']))} | {r['status']} |")
    for cid, why in sorted(rep.get("absent", {}).items()):
        lines.append(f"| {cid} | absent | {why.replace('|', '/')} | NOT_RUN |")
    return "\n".join(lines) + "\n"
