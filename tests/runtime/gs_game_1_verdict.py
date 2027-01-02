#!/usr/bin/env python3
"""GS-GAME-1, dispatch/report only. Pure evaluation of actual producer evidence.

Threshold quotations are the ADR dynamics §7 table, not a second specification.
Missing evidence is NOT_RUN; malformed evidence is INVALID. Forcing controls are
separate producer runs in the same job, never mutations of a captured record.
The coordinator's 2026-11-21 decisions supplement measurement prerequisites,
not ADR performance thresholds. No number is assigned to M1's upload rate.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import gs_combined_1_gpu_state as gpu_state

O6_LABEL = "APPROXIMATION: RTX 3080 with an 8 GB ledger cap; not the mid-range result"
O1_STATE = "NOT EVALUATED: no triaged tolerance contract (Refs #1520)"
MEASURED = "MEASURED (no ADR threshold)"
R1_EXPECTED_SOURCE = "tree_region_volume"
NO_CONTROL_PASS = "PASS (no forcing control, ADR §7)"
ROW_IDS = ("P1", "P2", "H1", "W1", "W2", "W3", "W4", "C1", "R1", "R2", "R3",
           "S1", "O1", "O2", "L1", "L2", "M1", "F3")
CONTROLLED = ("P1", "H1", "W1", "W2", "W3", "W4", "C1", "R1", "R2", "R3", "S1", "O2")
# W2 probes whose leaf children move less than this on screen are vacuous; the
# harness (gs_game_1_harness.gd) uses the same floor when it selects the probe.
W2_MIN_CHILD_DISPLACEMENT_PX = 1.0
# Rows the harness measures after C1's readmission window opened; each records the
# upload hold as observed after its group (gs_game_1_harness.gd _stamp_hold).
HOLD_STAMPED_ROWS = ("W1", "W2", "W3", "W4", "O2", "L1", "L2", "R1", "R2", "R3")
# ADR §7 C1 is a data oracle (owner decision 2026-12-11): SH cache entries of the
# readmitted nodes in the first frame after admission versus a fresh evaluation of
# the same records at the same pose. Both are gs_pack_color_r11g11b10 of the same
# evaluate_sh_with_bands inputs (tile_binning.glsl), so the R11G11B10 rounding is the
# same on both sides and cancels: the tolerance is 0 quanta, not a chosen margin.
C1_ORACLE = "sh_cache_first_readmission_vs_fresh_evaluation"
C1_TOLERANCE_QUANTA = 0
C1_DIVISOR = 8
# P1 frames are the intervals between consecutive post_draw boundaries (#1552), so
# every cost of a game frame, the harness's own bookkeeping included, lands in
# exactly one sample. frame_ms comes from integer microsecond ticks: per frame only
# float rounding may separate it from its boundary interval, and over the whole
# window the samples must sum to the capture window within P1_WINDOW_TOLERANCE_MS.
# A lost or truncated interval costs at least a frame (several ms), far above it.
P1_FRAME_BASIS = "post_draw_to_post_draw"
P1_INTERVAL_TOLERANCE_MS = 0.001
P1_WINDOW_TOLERANCE_MS = 0.5
# Reported beside P1, never part of its state. Each is the producer's own field;
# a source a producer did not record for every frame is named in not_measured.
P1_BREAKDOWN = (("gs_gpu_passes", "gpu_frame_ms"), ("engine_gpu_viewport", "viewport_gpu_ms"),
                ("engine_cpu_viewport", "viewport_cpu_ms"), ("engine_cpu_frame_setup", "frame_setup_cpu_ms"),
                ("engine_process", "process_ms"), ("engine_physics", "physics_ms"),
                ("script", "script_ms"), ("harness", "harness_ms"), ("engine_main_loop", "engine_ms"))
# Only harness, script and engine_main_loop partition a sample. The engine-reported
# sources overlap them and each other, and are the latest values at the boundary,
# not frame-matched: a local run read engine_process p95 above the frame p95.
P1_BREAKDOWN_NOTE = ("p95 per source. harness + script + engine_main_loop partition each sample; "
                     "gs_gpu_passes is frame-matched; the viewport, frame-setup, process and physics "
                     "values are the engine's latest reported values at each boundary, overlap the "
                     "partition and each other, and are not frame-matched")
P1_NOT_MEASURABLE = {
    "present": "no per-frame swapchain present timing exists in the engine; present is inside engine_main_loop",
}

# ADR §7 P2 (owner decision 2026-12-14, #1690): three on and three off runs per job,
# interleaved in this order. The lane runs exactly this list and the verdict accepts
# nothing else. The first on run is the subject arm, the first off run dynamics-off.
P2_RUNS = (("subject", True), ("dynamics-off", False), ("dynamics-on-2", True), ("dynamics-off-2", False),
           ("dynamics-on-3", True), ("dynamics-off-3", False))
P2_LIMIT_MS = 1.5
# Informational only, never part of P2's state: a run is marked when the mean of its
# three pair values is further than this from each of its two sister runs' means.
# Resampled from five RTX 3080 jobs: marks 0-13 % of the draws without any cost, and
# 91-100 % of those in which one on run costs 2 ms extra.
P2_STANDOUT_MS = 1.0


class Missing(ValueError):
    pass


class Invalid(ValueError):
    pass


def field(obj, key):
    if not isinstance(obj, dict) or key not in obj or obj[key] is None:
        raise Missing(key)
    return obj[key]


def number(obj, key, *, positive=False):
    value = field(obj, key)
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or value < 0:
        raise Invalid(f"{key}: expected finite nonnegative number")
    if positive and value == 0:
        raise Missing(f"{key}: no measured samples")
    return value


def sequence(obj, key):
    value = field(obj, key)
    if not isinstance(value, list):
        raise Invalid(f"{key}: not an array")
    if not value:
        raise Missing(f"{key}: empty")
    return value


def numbers(obj, key):
    return [number({key: v}, key) for v in sequence(obj, key)]


def truth(obj, key):
    value = field(obj, key)
    if not isinstance(value, bool):
        raise Invalid(f"{key}: not boolean")
    return value


def percentile(values, p):
    """Nearest-rank percentile, including every sampled frame."""
    ordered = sorted(values)
    return ordered[max(0, math.ceil(p * len(ordered)) - 1)]


def timed_frames(obj, key="frames"):
    rows = sequence(obj, key)
    seen = set()
    for f in rows:
        frame = number(f, "frame")
        if frame in seen or number(f, "gpu_frame") != frame:
            raise Missing("non-unique or incoherent GPU timestamp frame")
        seen.add(frame)
        if not truth(f, "gpu_frame_valid"):
            raise Missing("gpu_frame_valid=false")
        number(f, "frame_ms", positive=True)
        number(f, "gpu_frame_ms", positive=True)
    return rows


def p1_frame_window(m, frames):
    """Prove the P1 samples are consecutive post_draw intervals that tile the window."""
    if field(m, "frame_basis") != P1_FRAME_BASIS:
        raise Missing(f"P1 frames are not {P1_FRAME_BASIS} intervals (frame_basis={m['frame_basis']!r})")
    start, end = number(m, "capture_start_usec"), number(m, "capture_end_usec")
    previous = start
    for f in frames:
        boundary = number(f, "boundary_usec")
        number(f, "harness_ms")
        if boundary <= previous:
            raise Invalid("P1 boundaries are not strictly increasing from the capture start")
        if abs(f["frame_ms"] - (boundary - previous) / 1000) > P1_INTERVAL_TOLERANCE_MS:
            raise Invalid(f"P1 sample {f.get('sample')} frame_ms is not its post_draw-to-post_draw interval")
        previous = boundary
    window = (end - start) / 1000
    total = sum(f["frame_ms"] for f in frames)
    if abs(total - window) > P1_WINDOW_TOLERANCE_MS:
        raise Invalid(f"P1 samples sum to {total:.3f} ms in a {window:.3f} ms capture window "
                      f"(tolerance {P1_WINDOW_TOLERANCE_MS} ms)")
    return window, total


def p1_breakdown(frames):
    """Per-source p95s, reported separately; absent sources are named, never zero."""
    breakdown, absent = {}, dict(P1_NOT_MEASURABLE)
    for name, key in P1_BREAKDOWN:
        present = [f[key] for f in frames if f.get(key) is not None]
        if len(present) != len(frames):
            absent[name] = f"{key} recorded for {len(present)} of {len(frames)} samples"
            continue
        breakdown[name] = percentile(numbers({key: present}, key), .95)
    return breakdown, absent


def p1_control_ready(m):
    frames = timed_frames(m)
    calibration = field(m, "calibration")
    if not truth(calibration, "calibrated"):
        raise Missing("P1 stall calibration failed")
    attempts = number(calibration, "attempts", positive=True)
    bound = number(calibration, "bounded_attempts", positive=True)
    if attempts > bound or bound > 8:
        raise Missing("P1 calibration exceeded its bounded attempts")
    samples = sequence(calibration, "samples")
    if len(samples) != attempts or number(samples[-1], "iterations", positive=True) != number(calibration, "iterations", positive=True):
        raise Missing("P1 winning calibration sample absent")
    measured = field(samples[-1], "measurement")
    if not truth(measured, "stall_valid") or number(measured, "stall_ms") < 30:
        raise Missing("P1 calibration timestamp not valid/measured >= 30 ms")
    stalls = sequence(m, "stalls")
    stalled_frames = {number(s, "frame") for s in stalls}
    if len(stalled_frames) != len(stalls) or not stalled_frames <= {f["frame"] for f in frames}:
        raise Missing("P1 stalled frames do not belong to the separate control pass")
    if number(m, "stalled_frame_count") != len(stalls) or len(stalls) * 10 < len(frames):
        raise Missing("P1 stalled fewer than 10 % of sampled control frames")
    for stall in stalls:
        if not truth(stall, "stall_valid") or number(stall, "stall_ms") < 30:
            raise Missing("P1 per-frame stall not measured >= 30 ms with valid GPU timestamps")


def w1_path_dependence(m):
    """W1 finding (MEASURED, never a pass): the unconditioned first-visit cut at
    pose A versus the cut after the conditioning churn the baseline is taken from."""
    p = field(m, "path_dependence")
    first, conditioned = field(p, "first_visit_digest"), field(p, "conditioned_digest")
    if not first or not conditioned:
        raise Missing("W1 path_dependence digests empty")
    if truth(p, "differs") != (first != conditioned):
        raise Invalid("W1 path_dependence.differs disagrees with its digests")
    # Two settled cuts and a completed conditioning churn, or the comparison means nothing.
    for key in ("first_visit_settled", "conditioned_settled", "conditioning_churn_complete"):
        if not truth(p, key):
            raise Missing(f"W1 path_dependence {key} false")
    sequence(p, "first_visit_nodes")
    sequence(p, "conditioned_nodes")
    # Reported, not judged: each arm's baseline against the conditioned cut.
    baselines = [a.get("drawn_digest_before") for a in m.get("arms", []) if isinstance(a, dict)]
    return {"state": MEASURED, "first_visit_digest": first, "conditioned_digest": conditioned,
            "differs": first != conditioned, "first_visit_nodes": len(p["first_visit_nodes"]),
            "conditioned_nodes": len(p["conditioned_nodes"]),
            "arm_baselines_equal_conditioned": [b == conditioned for b in baselines]}


def c1_sh_frame(frame, label):
    """The binning parameters the frame's EMIT pass used, recorded in that frame."""
    sh = field(frame, "sh_frame")
    if truth(sh, "valid") is not True:
        raise Missing(f"C1 {label} frame recorded no SH binning parameters")
    if number(sh, "serial", positive=True) != number(sh, "current_serial", positive=True) \
            or sh["serial"] != number(frame, "frame", positive=True):
        raise Missing(f"C1 {label} SH cache read is not from the frame whose parameters it names")
    if number(sh, "divisor") != C1_DIVISOR:
        raise Missing(f"C1 {label} frame ran SH amortization at divisor {sh['divisor']}, not {C1_DIVISOR}")
    return sh


def c1_sh_oracle(m):
    """ADR §7 C1: the readmitted nodes' SH cache in the first frame after admission
    equals a fresh evaluation of the same records at the same pose. 0 compared
    entries, a missing node or a frame that is not the named one is NOT_RUN."""
    if m.get("oracle") != C1_ORACLE:
        raise Missing("C1 SH cache data oracle absent")
    if truth(m, "crossfade") is not True:
        raise Missing("C1 measured with the cross-fade off; only the game default (on) counts")
    first = field(m, "native_first_frame")
    reference = field(m, "native_reference_frame")
    readmitted = sequence(first, "first_readmitted_nodes")
    if not set(readmitted) <= set(sequence(first, "absent_at_arm")):
        raise Invalid("C1 readmission not a previously absent target")
    if truth(first, "upload_hold") is not True or truth(reference, "upload_hold") is not True:
        raise Missing("C1 residency hold absent between the first frame and the fresh evaluation")
    # A target node drawn at another pose before the answered frame evaluated SH
    # there first; the answered frame is then not the first after admission.
    off_pose = number(first, "off_pose_readmission_frames")
    if off_pose > 0:
        raise Missing(f"C1 readmitted nodes were drawn in {off_pose} frame(s) away from the target pose first")
    first_sh = c1_sh_frame(first, "first readmission")
    # A forced full refresh in the first frame re-evaluates every entry whatever the
    # invalidation did, so that frame cannot show a stale entry.
    if truth(first_sh, "force") is not False:
        raise Missing("C1 first readmission frame ran a forced full SH refresh; admission invalidation not observable")
    reference_sh = c1_sh_frame(reference, "fresh evaluation")
    if truth(reference_sh, "force") is not True:
        raise Missing("C1 fresh evaluation frame did not run the full SH refresh")
    # Another SH degree evaluates other bands: not the same evaluation.
    if number(first_sh, "bands") != number(reference_sh, "bands"):
        raise Missing(f"C1 SH bands differ: first {first_sh['bands']}, fresh evaluation {reference_sh['bands']}")
    if reference["frame"] <= first["frame"]:
        raise Missing("C1 fresh evaluation did not follow the first readmission frame")
    if truth(reference, "same_pose") is not True:
        raise Missing("C1 fresh evaluation not at the first readmission frame's pose")
    if not isinstance(reference.get("undrawn_nodes"), list) or reference["undrawn_nodes"]:
        raise Missing(f"C1 readmitted nodes not drawn in the fresh evaluation: {reference.get('undrawn_nodes')}")
    pages = {}
    for label, frame in (("first", first), ("reference", reference)):
        nodes = sequence(frame, "sh_nodes")
        if sorted(number(n, "node") for n in nodes) != sorted(readmitted):
            raise Missing(f"C1 {label} SH read does not cover exactly the readmitted nodes")
        pages[label] = {n["node"]: sequence(n, "pages") for n in nodes}
    if pages["first"] != pages["reference"]:
        raise Missing("C1 readmitted nodes moved pages between the first frame and the fresh evaluation")
    # Precondition (run 48914156538): the readmitted pages must hold a drawn node's SH
    # entries before readmission, or no invalidation defect can show (the control stayed
    # green on sentinel zeros). Recomputed from the raw page lists, never taken on trust.
    precondition = field(m, "precondition")
    if truth(precondition, "met") is not True:
        raise Missing(f"C1 precondition unmet: {precondition.get('reason') or 'no reason recorded'}")
    vacated = set(sequence(field(precondition, "vacate"), "vacated_pages"))
    landed = {p for node_pages in pages["first"].values() for p in node_pages}
    if not landed <= vacated:
        raise Invalid(f"C1 precondition marked met, but pages {sorted(landed - vacated)[:8]} were not vacated by a drawn node")
    comparison = field(m, "comparison")
    if comparison.get("error"):
        raise Missing(f"C1 SH comparison refused: {comparison['error']}")
    if number(comparison, "tolerance_quanta") != C1_TOLERANCE_QUANTA:
        raise Invalid(f"C1 harness tolerance {comparison['tolerance_quanta']} is not the documented {C1_TOLERANCE_QUANTA}")
    rows = sequence(comparison, "nodes")
    if sorted(number(r, "node") for r in rows) != sorted(readmitted):
        raise Missing("C1 comparison does not cover exactly the readmitted nodes")
    # Disjoint classes of the records read: compared (both evaluated), first_unevaluated
    # (only the fresh pass), first_only (only the first frame; reported, no fresh value
    # to compare with) and neither_evaluated.
    totals = {"compared": 0, "mismatched": 0, "first_unevaluated": 0, "first_only": 0, "neither_evaluated": 0}
    worst = [0, 0, 0]
    unread, uncompared = [], []
    for r in rows:
        if truth(r, "same_pages") is not True:
            raise Missing(f"C1 node {r['node']} pages differ between the compared reads")
        if number(r, "read") != number(r, "splats", positive=True):
            unread.append(r["node"])
        if number(r, "compared") == 0:
            uncompared.append(r["node"])
        if number(r, "mismatched") > r["compared"]:
            raise Invalid(f"C1 node {r['node']} mismatches exceed compared entries")
        if r["compared"] + number(r, "first_unevaluated") + number(r, "first_only") \
                + number(r, "neither_evaluated") != r["read"]:
            raise Invalid(f"C1 node {r['node']} entry counts do not add up to the records read")
        for key in totals:
            totals[key] += r[key]
        quanta = numbers(r, "max_quanta")
        if len(quanta) != 3 or (r["mismatched"] == 0) != (max(quanta) == 0):
            raise Invalid(f"C1 node {r['node']} max_quanta disagrees with its mismatch count")
        worst = [max(w, q) for w, q in zip(worst, quanta)]
    if unread:
        raise Missing(f"C1 SH cache entries not read for every record of nodes {unread}")
    if uncompared:
        raise Missing(f"C1 readmitted nodes without a compared SH entry: {uncompared}")
    # ADR §7 C1: 0 quanta between cached and fresh entries in the first frame after admission.
    # A value the first frame holds where the fresh pass evaluated nothing (first_only) was
    # left by the pages' previous tenant: admission did not invalidate it (decision 2026-12-12).
    state = "PASS" if (max(worst) <= C1_TOLERANCE_QUANTA and totals["mismatched"] == 0
                       and totals["first_only"] == 0) else "FAIL"
    return state, {**totals, "max_quanta_rgb": worst, "tolerance_quanta": C1_TOLERANCE_QUANTA,
                   "nodes": len(rows), "first_frame": first["frame"], "reference_frame": reference["frame"],
                   "readmitted_fades": m.get("readmitted_fades"), "fade_pairs": m.get("fade_pairs"),
                   "mismatch_samples": comparison.get("mismatch_samples", [])[:8]}


def p2_pair(a_run, b_run):
    """One pair of runs: p95 of the per-sample paired overhead, and of the ratio."""
    a_frames, b_frames = a_run["frames"], b_run["frames"]
    label = f"{a_run['run']} vs {b_run['run']}"
    if len(a_frames) != len(b_frames):
        raise Missing(f"P2 arms have different samples ({label}: {len(a_frames)} vs {len(b_frames)})")
    ratios, overhead = [], []
    for a, b in zip(a_frames, b_frames):
        if field(a, "sample") != field(b, "sample") or not field(a, "input_digest") \
                or field(a, "input_digest") != field(b, "input_digest"):
            raise Missing(f"P2 arms have nonidentical input samples ({label})")
        ratio = a["frame_ms"] / b["frame_ms"]
        ratios.append(ratio)
        overhead.append((ratio - 1) * b["frame_ms"])
    return percentile(overhead, .95), percentile(ratios, .95)


def p2_standout(pairs):
    """Runs whose pair values differ from their two sister runs' (informational)."""
    marked = []
    for side in ("on", "off"):
        values = {}
        for pair in pairs:
            values.setdefault(pair[side], []).append(pair["overhead_p95_ms"])
        means = {run: math.fsum(v) / len(v) for run, v in values.items()}
        for run, mean in means.items():
            # The nearer sister run: with the sisters' mean instead, one outlier would
            # mark all three runs.
            delta = min((mean - v for other, v in means.items() if other != run), key=abs)
            if abs(delta) > P2_STANDOUT_MS:
                marked.append({"run": run, "dynamics": side, "mean_ms": mean, "versus_nearest_sister_run_ms": delta})
    return marked


def p2_overhead(m):
    """ADR §7 P2: mean over all nine on/off pairs of the paired-overhead p95, limit 1.5 ms.

    Exactly the six runs of P2_RUNS, each a capture of its own, or no value: a missing,
    failed, short or repeated run is never averaged away."""
    runs = sequence(m, "runs")
    named = [(field(r, "run"), truth(r, "dynamics")) for r in runs]
    if named != list(P2_RUNS):
        raise Missing(f"P2 needs the runs {[n for n, _ in P2_RUNS]} in this order, on/off alternating; got {named}")
    for r in runs:
        try:
            timed_frames(r)
        except Missing as exc:
            raise Missing(f"P2 run {r['run']}: {r.get('reason') or exc}") from exc
    # Two processes never time 1200 frames identically to the microsecond: equal
    # sequences are one capture under two names.
    seen = {}
    for r in runs:
        capture = tuple(f["frame_ms"] for f in r["frames"])
        if capture in seen:
            raise Missing(f"P2 runs {seen[capture]} and {r['run']} are the same capture")
        seen[capture] = r["run"]
    on, off = [r for r in runs if r["dynamics"]], [r for r in runs if not r["dynamics"]]
    pairs = []
    for a in on:
        for b in off:
            value, ratio = p2_pair(a, b)
            pairs.append({"on": a["run"], "off": b["run"], "overhead_p95_ms": value, "ratio_p95": ratio})
    values = [p["overhead_p95_ms"] for p in pairs]
    mean = math.fsum(values) / len(values)
    # Same statistic between runs that differ in nothing, both directions: the job's own
    # noise. Shown beside the value, never subtracted from it (#1690).
    noise = {}
    for name, side in (("off_off", off), ("on_on", on)):
        null = [p2_pair(a, b)[0] for a in side for b in side if a is not b]
        noise[name] = {"mean_ms": math.fsum(null) / len(null), "values_ms": null}
    # ADR §7 P2: ≤ +1.5 ms p95; paired per sample, never subtract percentiles.
    return (NO_CONTROL_PASS if mean <= P2_LIMIT_MS else "FAIL"), {
        "paired_overhead_p95_ms": mean, "pairs_above_limit": sum(v > P2_LIMIT_MS for v in values),
        "one_run_stands_out": p2_standout(pairs), "pairs": pairs,
        "noise_p95_ms": noise, "samples": len(on[0]["frames"])}


def judge(row, m, cap):
    """Return measurement state + raw-derived statistics; all limits cite §7 row."""
    # A producer that could not build the row's oracle names why. This can only
    # make a row NOT_RUN; it never passes one.
    # C1's readmission hold freezes the residency; a row measured while it was still
    # set did not measure the streamed world, whatever else it recorded.
    if isinstance(m, dict) and row != "C1" and m.get("upload_hold_after") is True:
        raise Invalid(f"{row} measured while the C1 upload hold was still set")
    if isinstance(m, dict) and isinstance(m.get("not_run_reason"), str) and m["not_run_reason"]:
        raise Missing(m["not_run_reason"])
    if row in HOLD_STAMPED_ROWS and not isinstance(m.get("upload_hold_after") if isinstance(m, dict) else None, bool):
        raise Missing(f"{row} upload hold state not recorded")
    if row == "P1":
        fs = timed_frames(m)
        window, total = p1_frame_window(m, fs)
        ms = [f["frame_ms"] for f in fs]
        spawn = [f["frame_ms"] for f in fs if truth(f, "spawn")]
        if not spawn:
            raise Missing("P1 spawn samples absent")
        harness = [f["harness_ms"] for f in fs]
        breakdown, absent = p1_breakdown(fs)
        values = {"p95_ms": percentile(ms, .95), "p99_ms": percentile(ms, .99),
                  "spawn_max_ms": max(spawn), "target_p95_ms": 16.7,
                  "frame_basis": P1_FRAME_BASIS, "capture_window_ms": window, "interval_sum_ms": total,
                  "window_tolerance_ms": P1_WINDOW_TOLERANCE_MS,
                  "harness_overhead_ms": {"total": sum(harness), "p95": percentile(harness, .95),
                                          "share_of_window": sum(harness) / window if window else None},
                  "breakdown_p95_ms": breakdown, "breakdown_note": P1_BREAKDOWN_NOTE,
                  "not_measured": absent}
        drawn = [f["drawn_frames"] for f in fs if isinstance(f.get("drawn_frames"), int)]
        if len(drawn) == len(fs):
            values["drawn_frames_per_sample"] = {"min": min(drawn), "max": max(drawn)}
        if m.get("forcing_out_of_window_delay_ms"):
            values["forcing_out_of_window_delay_ms"] = m["forcing_out_of_window_delay_ms"]
        # ADR §7 P1: hard gate 25/33.3, max 50; target 16.7 is always reported.
        ok = values["p95_ms"] <= 25 and values["p99_ms"] <= 33.3 and max(spawn) <= 50
        return ("PASS" if ok else "FAIL"), values
    if row == "P2":
        return p2_overhead(m)
    if row == "H1":
        if not truth(m, "settled"):
            raise Missing("H1 not settled")
        nonresident = number(m, "nonresident_drawn")
        fraction = number(m, "missing_nodes") / number(m, "expected_nodes", positive=True)
        # ADR §7 H1: 0 / 0 %.
        return ("PASS" if nonresident == 0 and fraction == 0 else "FAIL"), {
            "nonresident_drawn": nonresident, "missing_node_fraction": fraction}
    if row == "W1":
        # The baseline follows a conditioning churn; the unconditioned first visit
        # must be on record (w1_path_dependence), or the row has no basis.
        w1_path_dependence(m)
        arms = sequence(m, "arms")
        if sorted(number(a, "divisor") for a in arms) != [0, 8]:
            raise Missing("W1 needs divisor 8 and amortization off")
        changed = []
        unstable = []
        for a in arms:
            if a.get("upload_hold_after") is True:
                raise Invalid("W1 arm measured while the C1 upload hold was still set")
            if not isinstance(a.get("upload_hold_after"), bool):
                raise Missing("W1 arm upload hold state not recorded")
            # Run 48895176811: the requested divisor never reached the renderer; both
            # arms ran at divisor 1. The arm counts only at the divisor it ran.
            ran = numbers(a, "effective_sh_divisor")
            if ran != [max(a["divisor"], 1)] * 2:
                raise Missing(f"W1 arm divisor {a['divisor']} ran at SH divisor {ran}")
            if field(a, "drawn_digest_before") != field(a, "drawn_digest_after"):
                raise Invalid("W1 drawn digest differs; path-dependent cut, ADR §7 oracle step 4")
            if not field(a, "drawn_digest_before"):
                raise Missing("W1 empty drawn digest")
            if number(a, "wind_time_scale") != 0 or not truth(a, "wind_nonzero") or not truth(a, "settled"):
                raise Missing("W1 requires frozen non-zero wind and resettlement")
            if set(sequence(a, "evicted_nodes")) != set(sequence(a, "drawn_nodes_before")):
                raise Missing("W1 full drawn-set eviction unproven")
            if not set(sequence(a, "pages_before")) <= set(sequence(a, "preoccupied_pages")):
                raise Missing("W1 all freed runs must be preoccupied")
            if sequence(a, "pages_before") == sequence(a, "pages_after"):
                raise Missing("W1 readmission did not relocate pages")
            hysteresis = field(a, "hysteresis")
            if hysteresis != "disabled" and (hysteresis != "after >= 2 frames" or number(a, "frames_after_readmission") < 2):
                raise Missing("W1 hysteresis rule unproven")
            compared = number(a, "frames_compared", positive=True)
            count = number(a, "changed_frames")
            if count > compared:
                raise Invalid("W1 changed_frames exceeds comparisons")
            comparisons = sequence(a, "comparisons")
            if len(comparisons) != compared or not field(a, "baseline_sha256"):
                raise Missing("W1 image comparisons/baseline absent")
            observed_changed = sum(number(c, "changed_pixels") > 0 for c in comparisons)
            if any(not field(c, "image_sha256") for c in comparisons):
                raise Missing("W1 image readback absent")
            if observed_changed != count:
                raise Invalid("W1 changed-frame counter disagrees with image comparisons")
            # The baseline must be an image the static camera reproduces (two identical
            # consecutive readbacks). One that never settles is a changed static frame.
            stability = field(a, "baseline_stability")
            if truth(stability, "stable"):
                if field(stability, "sha256") != a["baseline_sha256"]:
                    raise Invalid("W1 stable baseline is not the compared baseline")
            else:
                unstable.append(a["divisor"])
            changed.append(count)
        # ADR §7 W1: **0 changed frames**, on both required arms, against a stable baseline.
        state = "PASS" if max(changed) == 0 and not unstable else "FAIL"
        return state, {"changed_frames": changed, "unstable_baseline_divisors": unstable, "arms": arms}
    if row == "W2":
        # A probe whose children do not move compares 0 px with 0 px (run
        # 45231549548: 270 m from pose A, outside the distance fade). Such a
        # probe cannot fail, so it is no evidence for either arm.
        if number(m, "children_displacement_px") < W2_MIN_CHILD_DISPLACEMENT_PX or number(m, "distance_fade") <= 0:
            raise Missing("W2 probe vacuous: children displacement below 1 px or outside the distance fade")
    if row in ("W2", "W3", "W4", "O2"):
        # ADR §7 W2 ≤ 0.5 px; W3 ≤ 1 shadow texel; W4 0 px;
        # O2 ≤ 0.5 px object offset, moving caster vs colour ≤ 1 texel.
        limits = {"W2": [("errors_px", .5)], "W3": [("errors_shadow_texels", 1)],
                  "W4": [("weight_zero_displacement_px", 0)],
                  "O2": [("object_offsets_px", .5), ("caster_colour_offsets_texels", 1)]}
        maxima = {key: max(numbers(m, key)) for key, _ in limits[row]}
        return ("PASS" if all(maxima[k] <= limit for k, limit in limits[row]) else "FAIL"), maxima
    if row == "C1":
        return c1_sh_oracle(m)
    if row == "R1":
        # ADR §7 R1 "at every LOD level": the expected set must come from the tree,
        # never from what the sweep drew, or an unreached level leaves the oracle.
        if m.get("expected_source") != R1_EXPECTED_SOURCE:
            raise Missing(f"R1 expected levels are not tree-derived (expected_source={m.get('expected_source')!r})")
        lods = sequence(m, "lods")
        measured = sorted(number(l, "level") for l in lods)
        expected = sorted(numbers(m, "expected_lods"))
        if measured != expected:
            missing = sorted(set(expected) - set(measured))
            extra = sorted(set(measured) - set(expected))
            raise Missing(f"R1 LOD levels not measured: {missing}; measured outside the tree set: {extra}")
        ok = True
        for l in lods:
            eligible = number(l, "region_pixels", positive=True)
            ok &= number(l, "tinted_pixels") == eligible and number(l, "foreign_pixels") == 0
        # ADR §7 R1: 100 % of region pixels tinted, 0 foreign pixels.
        return ("PASS" if ok else "FAIL"), {"lods": lods}
    if row == "R2":
        number(m, "set_frame", positive=True)
        ok = truth(m, "same_frame_effect") and truth(m, "survives_far_evict_near")
        # ADR §7 R2 gives a qualitative requirement, no numeric threshold.
        return (MEASURED if ok else "FAIL"), m
    if row == "R3":
        number(m, "visible_region_records", positive=True)
        # ADR §7 R3: 0 sort records for the hidden region; no shadow.
        ok = number(m, "hidden_region_sort_records") == 0 and number(m, "hidden_region_shadow_pixels") == 0
        return ("PASS" if ok else "FAIL"), m
    if row == "S1":
        before, root = number(m, "before_drawn_nodes", positive=True), number(m, "root_nodes", positive=True)
        if before <= root or not truth(m, "new_asset"):
            raise Missing("S1 no refined world/new asset opportunity")
        # ADR §7 S1 qualitative requirement; no new numeric threshold.
        return (MEASURED if min(numbers(m, "spawn_drawn_nodes")) > root else "FAIL"), m
    if row == "L1":
        number(m, "lit_pixels", positive=True)
        if not truth(m, "lighting_verified"):
            raise Missing("L1 lighting not verified")
        return MEASURED, m  # ADR §7 L1: pass (no ADR number).
    if row == "L2":
        # Coordinator: missing omni/spot shadows on HLOD are FAIL, never skipped.
        if not truth(m, "hlod"):
            return "FAIL", m
        omni, spot = number(m, "omni_splat_shadow_pixels"), number(m, "spot_splat_shadow_pixels")
        # The picture with the shadow is nowhere brighter than the one without. Otherwise the difference is something else, such as
        # a false shadow in the other picture. No tolerance: two settled pictures of one view are equal byte for byte.
        brighter = number(m, "omni_brighter_pixels") + number(m, "spot_brighter_pixels")
        return (MEASURED if omni > 0 and spot > 0 and brighter == 0 else "FAIL"), m  # ADR §7 L2 has no ADR number.
    if row == "M1":
        ledger, external = number(m, "ledger_bytes"), number(m, "external_vram_bytes")
        upload = number(m, "upload_bytes_per_second")
        # ADR §7 M1: within budget; upload ≤ a threshold fixed before the first run.
        # Coordinator: absent ADR upload number => MEASURED, never invent one.
        return (MEASURED if ledger <= cap and external <= cap else "FAIL"), {
            "ledger_bytes": ledger, "external_vram_bytes": external, "budget_bytes": cap,
            "upload_bytes_per_second": upload, "upload_state": MEASURED}
    if row == "F3":
        if field(m, "world") != "synthetic T0" or field(m, "producer") != "B2":
            raise Missing("F3 requires the B2 bake counters on synthetic T0")
        keyed = number(m, "region_keyed_interior_bytes", positive=True)
        single = number(m, "single_region_interior_bytes", positive=True)
        # ADR §7 F3: interior bytes ≤ +10 % versus single-region.
        return (NO_CONTROL_PASS if keyed <= single * 1.1 else "FAIL"), {
            "region_keyed_interior_bytes": keyed, "single_region_interior_bytes": single,
            "interior_byte_overhead_percent": 100 * (keyed / single - 1)}
    raise Invalid(f"unknown row {row}")


def attempt(row, measurement, cap):
    try:
        return judge(row, measurement, cap)
    except Missing as exc:
        return "NOT_RUN", {"reason": str(exc)}
    except (Invalid, TypeError, KeyError, ValueError) as exc:
        return "INVALID", {"reason": str(exc)}


def route_budget(record):
    """#2051: the memory limit of the route in every arm. A requested one (`route_vram_budget_mb`) must be proven in all of
    them (probe_summary.route_budget_record); an arm without its record is NOT_RUN. Without a request it is only reported."""
    requested = record.get("route_vram_budget_mb") or 0
    arms = {"subject": record.get("subject"), "dynamics-off": record.get("dynamics_off"), **(record.get("p2_repeats") or {}),
            **{"control-" + row: arm for row, arm in (record.get("controls") or {}).items()}}
    names = [name for name, _ in P2_RUNS] + ["control-" + row for row in CONTROLLED]
    arms = {name: arm for name, arm in arms.items() if isinstance(arm, dict)}
    budgets = {name: arms.get(name, {}).get("route_budget") or {} for name in names}
    out = {"requested_mb": requested, "arms": {
        name: {k: b.get(k) for k in ("status", "effective_bytes", "source", "reason")} for name, b in budgets.items()}}
    if requested:
        states = ["MISSING" if b.get("requested_mb") != requested else b.get("status") for b in budgets.values()]
        out["state"] = next((s for s in ("FAIL", "INVALID") if s in states), "OK" if set(states) == {"OK"} else "NOT_RUN")
    return out


def verdict(record, expectations=None):
    if expectations is None:
        expectations = json.loads((HERE / "gs_game_1_expectations.json").read_text(encoding="utf-8"))
    result = {"schema": "gs-game-1/verdict/v1", "hardware": record.get("hardware", "NOT_RUN"),
              "approximation": O6_LABEL, "report_only": True, "rows": {}}
    header_ok = (record.get("schema") == "gs-game-1/raw/v1" and bool(record.get("job_id"))
                 and record.get("hardware") == "RTX 3080" and record.get("ledger_cap_bytes") == 8_000_000_000
                 and record.get("approximation") == O6_LABEL and bool(record.get("subject_run")))
    for row in ROW_IDS:
        contract = expectations["rows"][row]
        out = {"state": "NOT_RUN", "adr_source": f"ADR §7 {row}",
               "adr_threshold": contract["threshold_verbatim"],
               "control_required": row in CONTROLLED}
        result["rows"][row] = out
        if row == "O1":
            out["state"] = O1_STATE
            continue
        if record.get("invalid_reason"):
            out.update(state="INVALID", reason=record["invalid_reason"])
            continue
        if not header_ok:
            out["reason"] = "hardware/job/schema/O6 provenance absent or incorrect"
            continue
        item = record.get("rows", {}).get(row, {})
        state, details = attempt(row, item.get("measurement", {}), record["ledger_cap_bytes"])
        out.update(state=state, measurement=details)
        if row == "W1":
            # Reported whatever the row state: the first-visit vs conditioned cut.
            try:
                out["path_dependence"] = w1_path_dependence(item.get("measurement", {}))
            except (Missing, Invalid, TypeError, KeyError, ValueError) as exc:
                out["path_dependence"] = {"state": "NOT_RUN", "reason": str(exc)}
        if row not in CONTROLLED:
            continue
        c = item.get("control", {})
        if (c.get("job_id") != record["job_id"] or not c.get("run")
                or c.get("run") == record["subject_run"] or c.get("switch_observed") is not True):
            if state != "INVALID":
                out.update(state="NOT_RUN", reason="missing observable separate control in the same job")
            continue
        if row == "P1":
            try:
                p1_control_ready(c.get("measurement", {}))
            except (Missing, Invalid, TypeError, KeyError, ValueError) as exc:
                out.update(state="NOT_RUN", reason=str(exc), control_state="NOT_RUN")
                continue
        control_state, control_details = attempt(row, c.get("measurement", {}), record["ledger_cap_bytes"])
        out.update(control_state=control_state, control=control_details)
        if control_state in ("NOT_RUN", "INVALID") and state != "INVALID":
            out["state"] = control_state
        elif control_state != "FAIL" and state not in ("NOT_RUN", "INVALID"):
            out.update(state="FAIL", reason="forcing control did not turn its own row red")
    states = [r["state"] for r in result["rows"].values()]
    result["route_budget"] = route_budget(record)
    states.append(result["route_budget"].get("state"))
    result["state"] = next((s for s in ("INVALID", "FAIL", "NOT_RUN") if s in states), MEASURED)
    return result


def clock_notes(record):
    """P1 and P2 with the GPU clock of their timed frames (#1835). For the reader; no state or limit uses it.

    P2 compares runs with each other, so there the clock must hold across all of them."""
    arms = {"subject": record.get("subject"), "dynamics-off": record.get("dynamics_off"), **(record.get("p2_repeats") or {})}
    clocks = {name: list(((arms.get(name) or {}).get("gpu_clock") or {}).get("mhz") or []) for name, _ in P2_RUNS}
    notes = [gpu_state.clock_text("P1", clocks["subject"])]
    unknown = [name for name, mhz in clocks.items() if len(mhz) < 2]
    if unknown:
        return notes + [f"P2, **clock not known** in {', '.join(unknown)}: fewer than 2 clock samples within the timed frames."]
    each = "; ".join(f"{name} {min(mhz):g} to {max(mhz):g}" for name, mhz in clocks.items())
    advice = "P2 compares these runs with each other, so a person has to judge its value; the row keeps its state."
    return notes + [gpu_state.clock_text("P2", [v for mhz in clocks.values() for v in mhz], advice) + f" By run: {each}."]


def budget_text(budget):
    used = sorted({"not known" if arm["effective_bytes"] is None else f"{arm['effective_bytes'] / 1024 ** 2:.1f} MiB ({arm['source']})"
                   for arm in budget["arms"].values()})
    asked = f"{budget['requested_mb']} MiB requested, **{budget['state']}**" if budget["requested_mb"] else "none requested"
    return f"Memory budget of the splat route: {asked}; the renderer used: {', '.join(used)}."


def markdown(result):
    lines = ["# GS-GAME-1 — report-only", "", f"Hardware: {result['hardware']}",
             O6_LABEL, "", "This lane does not establish game alpha.",
             "P1 hard gate: p95 ≤ 25 ms; p99 ≤ 33.3 ms; max at spawn ≤ 50 ms. Target: p95 ≤ 16.7 ms.",
             "", f"Report state: **{result['state']}**", "", budget_text(result["route_budget"]), "",
             "| Row | State | Control | ADR §7 threshold (verbatim) | Evidence |",
             "| --- | --- | --- | --- | --- |"]
    for row, value in result["rows"].items():
        details = json.dumps(value.get("measurement", {"reason": value.get("reason", "")}), ensure_ascii=False)
        details = details.replace("|", "\\|").replace("\n", " ")
        if len(details) > 500:
            details = "See raw.json rows." + row + " and verdict.json for full measurement; " + details[:400] + "…"
        lines.append(f"| {row} | {value['state']} | {value.get('control_state', 'none' if not value['control_required'] else 'NOT_RUN')} | {value['adr_threshold']} ({value['adr_source']}) | {details} |")
    p2 = result["rows"].get("P2", {}).get("measurement", {})
    if "pairs" in p2:
        lines += ["", f"P2: mean of nine on/off pairs {p2['paired_overhead_p95_ms']:.3f} ms (limit {P2_LIMIT_MS} ms); pairs "
                  + ", ".join(f"{p['overhead_p95_ms']:.3f}" for p in p2["pairs"])
                  + f"; {p2['pairs_above_limit']} of {len(p2['pairs'])} above the limit.",
                  "P2 noise of this job, same statistic between equal runs, not subtracted: off/off "
                  + f"{p2['noise_p95_ms']['off_off']['mean_ms']:.3f} ms, on/on {p2['noise_p95_ms']['on_on']['mean_ms']:.3f} ms."]
        for run in p2["one_run_stands_out"]:
            lines.append(f"**P2 ONE RUN STANDS OUT:** {run['run']} differs from the nearer of its two sister runs by "
                         f"{run['versus_nearest_sister_run_ms']:+.3f} ms; the mean dilutes a cost that occurs in one run only. "
                         "Informational, not part of the state.")
    for note in result.get("clock_notes", []):
        lines += ["", note]
    finding = result["rows"].get("W1", {}).get("path_dependence")
    if finding:
        lines += ["", "W1 path dependence (finding, never a pass): "
                  + json.dumps(finding, ensure_ascii=False).replace("|", "\\|")]
    return "\n".join(lines) + "\n"


def write_report(record, out):
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    result = verdict(record)
    try:
        result["clock_notes"] = clock_notes(record)
    except (AttributeError, TypeError, ValueError) as exc:  # A note must not cost the report.
        result["clock_notes"] = [f"P1 and P2, **clock not known**: {type(exc).__name__}: {exc}"]
    (out / "verdict.json").write_text(json.dumps(result, indent=2, ensure_ascii=False), encoding="utf-8")
    data = markdown(result).encode("utf-8")
    (out / "verdict.md").write_bytes(data)
    (out / "verdict.md.sha256").write_text(hashlib.sha256(data).hexdigest() + "  verdict.md\n", encoding="ascii")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("raw", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    result = write_report(json.loads(args.raw.read_text(encoding="utf-8")), args.out)
    return {"INVALID": 2, "FAIL": 1, "NOT_RUN": 3}.get(result["state"], 0)


if __name__ == "__main__":
    raise SystemExit(main())
