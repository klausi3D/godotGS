#!/usr/bin/env python3
"""Gate verdict of the beyond-VRAM fly-through (BV-09, ADR section 8).

ADR: docs/architecture/adr-beyond-vram-worlds.md, sections 8.1-8.4 and the M1
checkpoint criterion in section 10. Pure: `evaluate()` reads a thresholds
document and the lane's outputs (already parsed) and returns the verdict; it
runs nothing and writes nothing. `evaluate_out_dir()` loads the outputs of one
lane run from disk; `dispatch_lane.py summarize` calls it and writes
`gate_verdict.json` next to the lane's own `verdict.json`.

Every entry of `flythrough_thresholds.json` (`validity` and `gates`) has one
evaluator here, keyed by its ID. The rules:

* An absent, unreadable or non-OK signal is INVALID with a reason, never PASS
  (`docs/governance/evidence-integrity.md`, "fail-open on absence").
* An entry without an evaluator, an entry that does not list the run's tier,
  and any status this module does not know are INVALID.
* A validity condition that does not hold makes the run INVALID (ADR 8.2); a
  contention record of VOID makes it VOID.
* Precedence: VOID > INVALID (validity) > FAIL (gates) > INVALID (gates) >
  PASS. Without a summary there is nothing to judge: NOT_RUN.
* `verdict` covers every entry. `enforced_verdict` covers only entries whose
  `mode` is `hard`; with none it is NOT_RUN, never PASS. Until BV-14 makes the
  correctness gates hard every entry is `report_only`. `verdict` is still
  required: `dispatch_lane.py summarize` fails a full run's job unless it is
  PASS (`job_verdict`); `enforced_verdict` is reported alongside unchanged.

V7 is judged on the measured rows of each repetition
(`passes[].settings`). The load rows before the first pass
(`settings_whole_run`) are reported under `startup_rows` and never counted:
M1 run 42512864344 has them INVALID (cap 256 -> 480 while loading, one row
without a signal) while every measured row is OK, and the verdict keeps the
two apart instead of blending them. Since BV-13a (#1383) V7 also judges
`passes[].settings_measured` (moving rows plus every checkpoint settle and
hold, without the load interval) and the node's own readback of the visible
cap and far plane. G6/G6t report a checkpoint that never settled within a
deadline at or above the limit as FAIL `settle_deadline_missed` (ADR 8.5, C-starve).
`inputs["gate_world"]` judges another world than the tier's gate world: the
BV-13a controls (`flythrough_controls.py`) run on T0.
G16 (gate repair) judges every moving row and every checkpoint's drawn fraction
(`passes[].moving_coverage`, `checkpoints[].drawn_fraction_of_expected`); the settle
gates see only the checkpoints. V10 (BV-13a-2b) judges the D-14 record of the probe step (`steps/probe.json`
`data.cache`); `inputs["cold_cache"]` replaces it with a control's own record.

The HLOD arm (decision N10) is judged by the same entries and values. Where the chunk route's signal does
not exist there, `HLOD_EVALUATORS` reads the HLOD counterpart. An entry of arm `both` that has no counterpart
is named in the thresholds' `retired_entries` with the entry that replaces it; its row says so and is not
counted. An entry of arm `both` with neither is INVALID, so none can drop out unnoticed.

CLI: ``python3 tests/runtime/flythrough/flythrough_verdict.py --out DIR --tier A``
writes ``DIR/gate_verdict.json`` and exits with the section 9.1 code of the
enforced verdict (PASS 0, FAIL 1, INVALID 2, NOT_RUN 3, VOID 75).
"""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

HERE = Path(__file__).resolve().parent
THRESHOLDS_FILE = HERE / "flythrough_thresholds.json"
THRESHOLDS_SCHEMA = "godotgs-flythrough-thresholds/1"
SCHEMA = "godotgs-flythrough-gate-verdict/1"
GATE_VERDICT_FILE = "gate_verdict.json"
SUMMARY_PATH = Path("probe") / "summary.json"
BUILD_INFO_FILE = "build_info.json"

PASS, FAIL, INVALID, NOT_RUN, VOID = "PASS", "FAIL", "INVALID", "NOT_RUN", "VOID"
NOT_APPLICABLE = "NOT_APPLICABLE"
VERDICT_EXIT = {PASS: 0, FAIL: 1, INVALID: 2, NOT_RUN: 3, VOID: 75}
OK = "OK"
GIB = 1024**3
MIB = 1024**2
FINAL_MARKER = "plan completed"
SECTIONS = ("validity", "gates")
ARMS = ("flat", "hlod", "both")


class Missing(Exception):
    """A signal the entry needs is absent or unusable: the entry is INVALID."""


# --------------------------------------------------------------------------
# signal access
# --------------------------------------------------------------------------


def _get(obj: Any, path: str) -> Any:
    cur = obj
    for key in path.split("."):
        if not isinstance(cur, dict) or key not in cur:
            raise Missing(f"{path}: absent")
        cur = cur[key]
    return cur


def _finite(value: Any, what: str) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        raise Missing(f"{what}: not a finite number ({value!r})")
    return float(value)


def _metric(obj: Any, what: str) -> float:
    """A probe metric {"status": "OK", "value": x}. Any other status is not a value."""
    if not isinstance(obj, dict):
        raise Missing(f"{what}: absent")
    status = obj.get("status")
    if status != OK:
        raise Missing(f"{what}: status {status!r} ({obj.get('reason', 'no reason given')})")
    return _finite(obj.get("value"), what)


def _int(value: Any, what: str) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise Missing(f"{what}: not an integer ({value!r})")
    return value


def _compare(op: str, observed: float, limit: float) -> bool:
    if op == "<=":
        return observed <= limit
    if op == ">=":
        return observed >= limit
    if op == "==":
        return observed == limit
    raise Missing(f"unknown op {op!r}")


class Ctx:
    def __init__(self, thresholds: dict, tier: str, arm: str, inputs: dict) -> None:
        self.th = thresholds
        self.tier = tier
        self.arm = arm
        self.summary = inputs.get("summary")
        self.build_info = inputs.get("build_info")
        self.steps: Dict[str, Any] = inputs.get("steps") or {}
        self.sha: Optional[str] = inputs.get("sha")
        self.glob = thresholds.get("globals") or {}
        self.tier_cfg = (self.glob.get("tiers") or {}).get(tier)
        # BV-13a controls (ADR 8.5) run on T0 and are judged against tier A's frozen values.
        self.gate_world_override: Optional[str] = inputs.get("gate_world")
        # V10 (BV-13a-2b): a control process passes its own D-14 record; the lane's is in
        # the probe step record.
        self._cold_cache_given = "cold_cache" in inputs
        self._cold_cache = inputs.get("cold_cache")

    def cold_cache(self) -> Any:
        if self._cold_cache_given:
            return self._cold_cache
        rec = self.steps.get("probe")
        data = rec.get("data") if isinstance(rec, dict) else None
        return data.get("cache") if isinstance(data, dict) else None

    def gate_world_name(self) -> str:
        if self.gate_world_override:
            return str(self.gate_world_override)
        if not isinstance(self.tier_cfg, dict) or not self.tier_cfg.get("gate_world"):
            raise Missing(f"thresholds: no gate world for tier {self.tier}")
        return str(self.tier_cfg["gate_world"])

    def world(self, name: Optional[str] = None) -> dict:
        name = name or self.gate_world_name()
        ws = _get(self.summary, f"worlds.{name}")
        if not isinstance(ws, dict):
            raise Missing(f"worlds.{name}: not an object")
        return ws

    def passes(self) -> List[dict]:
        fl = _get(self.world(), "flythrough")
        if not isinstance(fl, dict) or fl.get("status") not in (None, OK):
            raise Missing(f"flythrough: status {fl.get('status') if isinstance(fl, dict) else fl!r} "
                          f"({fl.get('reason', '') if isinstance(fl, dict) else ''})")
        passes = fl.get("passes")
        if not isinstance(passes, list) or not passes:
            raise Missing("flythrough.passes: absent or empty")
        return passes

    def step_status(self, name: str) -> Optional[str]:
        rec = self.steps.get(name)
        if not isinstance(rec, dict):
            return None
        return str(rec.get("status"))


Result = Tuple[str, Any, str]
Evaluator = Callable[[dict, Any, Ctx], Result]


# --------------------------------------------------------------------------
# validity (ADR 8.2): a condition that does not hold is INVALID
# --------------------------------------------------------------------------


def v1_contention(entry: dict, limit: Any, ctx: Ctx) -> Result:
    status = ctx.step_status("contention")
    if status is None:
        return INVALID, None, "no contention record: contention CLEAN is not proven"
    if status == "VOID":
        return VOID, status, "contention postflight voided the run"
    if status != limit:
        return INVALID, status, f"contention record {status}, expected {limit}"
    return PASS, status, "contention CLEAN"


WORLD_DIGEST_FIELDS = (
    ("file_sha256", "world_file_sha256"),
    ("generator_params_sha", "generator_params_sha"),
    ("splat_count", "splat_count"),
    ("chunk_count", "chunk_count"),
    ("file_bytes", "file_bytes"),
)


def v2_committed_digests(entry: dict, limit: Any, ctx: Ctx) -> Result:
    """#1376 item 3: against the digests committed in the thresholds, not the world's own manifest."""
    committed_all = ctx.glob.get("worlds")
    if not isinstance(committed_all, dict):
        raise Missing("thresholds: globals.worlds absent")
    names = (ctx.tier_cfg or {}).get("worlds") or []
    if ctx.gate_world_override:
        # A control process (BV-13a) loads its one world only.
        names = [ctx.gate_world_override]
    if not names:
        raise Missing(f"thresholds: no worlds for tier {ctx.tier}")
    problems, observed = [], {}
    for name in names:
        committed = committed_all.get(name)
        if not isinstance(committed, dict):
            raise Missing(f"thresholds: no committed digests for world {name}")
        ws = ctx.world(name)
        for frozen_key, summary_key in WORLD_DIGEST_FIELDS:
            if summary_key not in ws:
                raise Missing(f"worlds.{name}.{summary_key}: absent")
            if ws[summary_key] != committed.get(frozen_key):
                problems.append(f"{name}.{frozen_key} {ws[summary_key]!r} != committed {committed.get(frozen_key)!r}")
        observed[name] = str(ws.get("world_file_sha256"))[:12]
    # The file itself must have been checked against the manifest the summary echoes:
    # the per-run cache verify (BV-06b) or, on a run that generated its worlds, the generator.
    verified_by = next((s for s in ("cache_check", "generate") if ctx.step_status(s) == OK), None)
    if problems:
        return INVALID, observed, "world_digest_mismatch: " + "; ".join(problems)
    if verified_by is None:
        return INVALID, observed, "no OK cache_check or generate record: the world file was not verified this run"
    return PASS, observed, f"every world matches the committed digests (file verified by {verified_by})"


def v3_vram_ratio(entry: dict, limit: Any, ctx: Ctx) -> Result:
    device = (ctx.glob.get("devices") or {}).get((ctx.tier_cfg or {}).get("device"))
    if not isinstance(device, dict):
        raise Missing(f"thresholds: no device for tier {ctx.tier}")
    min_ratio = _finite(ctx.glob.get("min_vram_ratio"), "globals.min_vram_ratio")
    per_splat = _finite(ctx.glob.get("gpu_bytes_per_splat"), "globals.gpu_bytes_per_splat")
    vram = _finite(device.get("vram_bytes"), "device vram_bytes")
    ws = ctx.world()
    adapter = _get(ws, "driver.adapter")
    splats = _int(ws.get("splat_count"), "splat_count")
    ratio = splats * per_splat / vram
    observed = {"adapter": adapter, "ratio": round(ratio, 4)}
    if adapter != device.get("adapter"):
        return INVALID, observed, f"tier_device_mismatch: adapter {adapter!r}, tier {ctx.tier} needs {device.get('adapter')!r}"
    if ratio < min_ratio:
        return INVALID, observed, f"world_too_small: {ratio:.3f} x VRAM < {min_ratio}"
    return PASS, observed, f"{ratio:.2f} x VRAM (GPU-equivalent) >= {min_ratio} on {adapter}"


def v5_path_coverage(entry: dict, limit: Any, ctx: Ctx) -> Result:
    ws = ctx.world()
    committed = (ctx.glob.get("worlds") or {}).get(ctx.gate_world_name()) or {}
    problems = []
    if ws.get("path_sha256") != committed.get("path_sha256"):
        problems.append(f"path_sha256 {ws.get('path_sha256')!r} != committed {committed.get('path_sha256')!r}")
    trace = _get(ws, "trace")
    if trace.get("status") != OK:
        problems.append(f"trace {trace.get('status')!r}: {trace.get('reason', '')}")
    rows = _int(trace.get("rows_written"), "trace.rows_written")
    frames = _int(trace.get("frames_rendered"), "trace.frames_rendered")
    in_file = _int(trace.get("rows_in_file"), "trace.rows_in_file")
    if not rows == frames == in_file:
        problems.append(f"rows_written {rows}, frames_rendered {frames}, rows_in_file {in_file}")
    passes = ctx.passes()
    if len(passes) != limit:
        problems.append(f"{len(passes)} repetitions, expected {limit}")
    expected_cps = entry.get("checkpoints")
    for p in passes:
        got = [c.get("checkpoint") for c in p.get("checkpoints") or []]
        if got != expected_cps:
            problems.append(f"pass {p.get('pass_index')}: checkpoints {got}, expected {expected_cps}")
        segments = p.get("segments")
        if not isinstance(segments, dict) or not segments:
            raise Missing(f"pass {p.get('pass_index')}: no segments")
        for sid, seg in sorted(segments.items()):
            length = _finite(seg.get("length_m"), f"segment {sid} length_m")
            cov = _metric(seg.get("coverage_m"), f"pass {p.get('pass_index')} segment {sid} coverage_m")
            if length <= 0 or cov < length * (1.0 - 1e-9):
                problems.append(f"pass {p.get('pass_index')} {sid}: coverage {cov} of {length} m")
    observed = {"repetitions": len(passes), "rows": rows}
    if problems:
        return INVALID, observed, "; ".join(problems)
    return PASS, observed, f"committed path, {len(passes)} repetitions, coverage 1.0, rows_written == frames_rendered == {rows}"


def _same_setting(observed: Any, frozen: Any) -> bool:
    if isinstance(frozen, bool) or isinstance(observed, bool):
        return isinstance(observed, bool) and isinstance(frozen, bool) and observed == frozen
    if isinstance(frozen, (int, float)) and isinstance(observed, (int, float)):
        return math.isfinite(observed) and float(observed) == float(frozen)
    return observed == frozen


#: #1383 item 1: (key in `driver.node_readback`, key in `globals.settings`).
NODE_READBACK_KEYS = (("max_splat_count", "visible_cap"), ("max_render_distance", "far_m"))


def v7_settings(entry: dict, limit: Any, ctx: Ctx) -> Result:
    frozen = ctx.glob.get("settings")
    if not isinstance(frozen, dict) or not isinstance(frozen.get("tuned"), dict):
        raise Missing("thresholds: globals.settings.tuned absent")
    tuned = frozen["tuned"]
    run_settings = _get(ctx.summary, "settings")
    problems = []
    run_tuned = run_settings.get("tuned")
    if not isinstance(run_tuned, dict):
        raise Missing("settings.tuned: absent")
    for key in sorted(set(tuned) | set(run_tuned)):
        if key not in run_tuned or key not in tuned or not _same_setting(run_tuned[key], tuned[key]):
            problems.append(f"tuned {key}: run {run_tuned.get(key)!r}, frozen {tuned.get(key)!r}")
    for key in ("visible_cap", "far_m"):
        if not _same_setting(run_settings.get(key), frozen.get(key)):
            problems.append(f"{key}: run {run_settings.get(key)!r}, frozen {frozen.get(key)!r}")
    # #1383 item 1: the cap and far plane the node reports back, not only the requested ones.
    node = _get(ctx.world(), "driver.node_readback")
    if not isinstance(node, dict):
        raise Missing("driver.node_readback: not an object")
    absent: List[str] = []
    for key, frozen_key in NODE_READBACK_KEYS:
        if key not in node:
            absent.append(f"node readback {key}: absent")
        elif not _same_setting(node[key], frozen.get(frozen_key)):
            problems.append(f"node readback {key}: {node.get(key)!r}, frozen {frozen_key} {frozen.get(frozen_key)!r}")
    readback = _get(ctx.world(), "driver.project_settings_readback")
    for key, value in tuned.items():
        if key not in readback:
            absent.append(f"readback {key}: absent")
        elif not _same_setting(readback[key], value):
            problems.append(f"readback {key}: {readback.get(key)!r}, frozen {value!r}")
    cap = tuned.get("rendering/gaussian_splatting/streaming/max_chunks_in_vram")
    budget = tuned.get("rendering/gaussian_splatting/streaming/vram_budget_mb")
    lod = frozen.get("lod_distance_multiplier")
    for p in ctx.passes():
        # `settings`: the moving rows. `settings_measured` (#1383 item 2, BV-13a): the moving
        # rows plus every checkpoint settle and hold, without the load interval. Both are
        # judged. Without the second the holds go unjudged, which is INVALID, never a pass.
        # Absent evidence is never reported as drift: `settings_drifted` is C-settings'
        # expected reason, so a lost signal must not satisfy that control (Codex on #1388).
        for field in ("settings", "settings_measured"):
            s = p.get(field)
            label = f"pass {p.get('pass_index')} {field}"
            if not isinstance(s, dict):
                absent.append(f"{label}: absent, the rows it covers were not judged")
                continue
            if s.get("rows_without_signal") != 0 or (s.get("status") != OK and s.get("settings_drifted") is not True):
                absent.append(f"{label}: measured rows {s.get('status')!r}, rows_without_signal "
                              f"{s.get('rows_without_signal')!r} ({s.get('reason', 'no reason')})")
                continue
            if s.get("status") != OK:
                problems.append(f"{label}: measured rows {s.get('status')!r} ({s.get('reason', 'no reason')})")
                continue
            if s.get("settings_drifted") is not False:
                problems.append(f"{label}: settings_drifted {s.get('settings_drifted')!r}")
            for key, want in (("effective_max_chunks", cap), ("effective_vram_budget_mb", budget),
                              ("lod_distance_multiplier", lod)):
                got = s.get(key)
                if not isinstance(got, list) or len(got) != 1 or not _same_setting(got[0], want):
                    problems.append(f"{label}: {key} {got!r}, frozen [{want!r}]")
    startup = ctx.world().get("flythrough", {}).get("settings_whole_run")
    observed = {
        "startup_rows": {
            "status": startup.get("status") if isinstance(startup, dict) else "MISSING",
            "reason": startup.get("reason", "") if isinstance(startup, dict) else "absent",
            "counted_in_verdict": False,
            "why": "ADR V7 applies to measured frames; the load rows before the first pass are reported, never counted",
        }
    }
    if absent:
        raise Missing("; ".join(absent))
    if problems:
        return INVALID, observed, "settings_drifted: " + "; ".join(problems)
    return PASS, observed, "measured rows of every repetition carry the frozen settings"


_HEX40 = re.compile(r"^[0-9a-f]{40}$")


def v8_binary(entry: dict, limit: Any, ctx: Ctx) -> Result:
    frozen = ctx.glob.get("binary")
    if not isinstance(frozen, dict):
        raise Missing("thresholds: globals.binary absent")
    bi = ctx.build_info
    if not isinstance(bi, dict):
        raise Missing(f"{BUILD_INFO_FILE}: absent")
    problems = []
    if bi.get("binary_kind") != frozen.get("kind"):
        problems.append(f"binary_kind {bi.get('binary_kind')!r}, frozen {frozen.get('kind')!r}")
    args = str(bi.get("scons_args", "")).split()
    for arg in frozen.get("required_scons_args") or []:
        if arg not in args:
            problems.append(f"scons arg {arg} missing")
    sha = bi.get("sha256")
    prov = bi.get("provenance") or {}
    run_sha = _get(ctx.summary, "binary.sha256")
    if not sha or sha != run_sha or sha != prov.get("sha256"):
        problems.append(f"sha256 build_info {sha!r}, probe {run_sha!r}, provenance {prov.get('sha256')!r}")
    commit = str(prov.get("commit", ""))
    if not _HEX40.match(commit):
        problems.append(f"provenance commit {commit!r} is not a full sha")
    elif ctx.sha and commit != ctx.sha:
        problems.append(f"provenance commit {commit} != run commit {ctx.sha}")
    observed = {"kind": bi.get("binary_kind"), "sha256": str(sha)[:12], "commit": commit[:12]}
    if problems:
        return INVALID, observed, "binary_identity: " + "; ".join(problems)
    return PASS, observed, f"{bi.get('binary_kind')} {str(sha)[:12]} at {commit[:12]}"


def v9_evictions(entry: dict, limit: Any, ctx: Ctx) -> Result:
    value = _metric(_get(ctx.world(), "flythrough.streaming_whole_run.chunks_evicted_sampled"), "chunks_evicted_sampled")
    if not _compare(entry["op"], value, _finite(limit, "limit")):
        return INVALID, value, f"not_streaming: {value:.0f} evictions, needs {entry['op']} {limit}"
    return PASS, value, f"{value:.0f} evictions"


def v9_peak_resident(entry: dict, limit: Any, ctx: Ctx) -> Result:
    ws = ctx.world()
    peak_mib = _metric(_get(ws, "flythrough.streaming_whole_run.peak_vram_mb"), "peak_vram_mb")
    per_splat = _finite(ctx.glob.get("gpu_bytes_per_splat"), "globals.gpu_bytes_per_splat")
    world_bytes = _int(ws.get("splat_count"), "splat_count") * per_splat
    fraction = peak_mib * MIB / world_bytes
    if not _compare(entry["op"], fraction, _finite(limit, "limit")):
        return INVALID, round(fraction, 4), f"resident_too_large: peak {fraction:.1%} of the world"
    return PASS, round(fraction, 4), f"peak resident {fraction:.1%} of the world"


def m1_settle(entry: dict, limit: Any, ctx: Ctx) -> Result:
    # #1390: a checkpoint without its needed/cap evidence is MISSING (raised below, so the
    # entry carries evidence "missing"), never a judged INVALID. A cap_fit of INVALID is
    # present evidence: the needed set was measured and does not fit the cap.
    problems, absent, seen = [], [], 0
    for p in ctx.passes():
        for c in p.get("checkpoints") or []:
            seen += 1
            label = f"pass {p.get('pass_index')} {c.get('checkpoint')}"
            if c.get("evidence_verdict", "VALID") != "VALID":
                problems.append(f"{label}: {c['evidence_verdict']}")
            fit = c.get("cap_fit")
            if not isinstance(fit, dict):
                absent.append(f"{label}: no needed/cap record")
                continue
            if fit.get("status") not in (OK, INVALID):
                absent.append(f"{label}: cap_fit {fit.get('status')!r} ({fit.get('reason', 'no reason')})")
                continue
            if fit.get("status") != OK:
                problems.append(f"{label}: cap_fit {fit.get('status')!r} ({fit.get('reason', 'no reason')})")
                continue
            try:
                needed = _int(fit.get("needed_chunks"), "needed_chunks")
                cap = _int(fit.get("chunk_cap"), "chunk_cap")
            except Missing as exc:
                absent.append(f"{label}: {exc}")
                continue
            if needed > cap:
                problems.append(f"{label}: priority_proof_missing (needed {needed} > cap {cap})")
            elif c.get("settled") is not True:
                problems.append(f"{label}: settle_deadline_missed (needed {needed} <= cap {cap})")
    if seen == 0:
        raise Missing("no checkpoint in any repetition")
    if absent:
        raise Missing("; ".join(absent + problems))
    if problems:
        return INVALID, seen, "; ".join(problems)
    return PASS, seen, f"{seen} checkpoints: needed <= cap and settled"


CACHE_WARM = "cache_warm"


def v10_cold_cache(entry: dict, limit: Any, ctx: Ctx) -> Result:
    """ADR V10 / D-14 items 2-4 (BV-13a-2b): the cold pass was proven cold.

    Judged from the D-14 record with the frozen values, not from the record's own
    `status`: residency <= `residency_max_fraction` before the probe, read bytes
    >= the limit x the path oracle's expected unique stored bytes, and a recorded
    `host_cache` label. A record without either number is MISSING (evidence
    "missing"), never a pass and never a judged cache_warm.
    """
    cache = ctx.cold_cache()
    if not isinstance(cache, dict):
        raise Missing("no D-14 cold-cache record: the probe did not run on the cached worlds")
    max_resident = _finite(entry.get("residency_max_fraction"), "residency_max_fraction")
    resident = _finite(_get(cache, "residency.resident_fraction"), "residency.resident_fraction")
    rec = cache.get("v10")
    if not isinstance(rec, dict):
        raise Missing("cache.v10 absent")
    if rec.get("read_bytes") is None:
        raise Missing(f"read_bytes unmeasured ({rec.get('why', 'no reason')})")
    if rec.get("expected_unique_stored_bytes") is None:
        raise Missing(f"no expected unique stored bytes ({rec.get('expected_source', rec.get('why', 'no reason'))})")
    read = _int(rec.get("read_bytes"), "read_bytes")
    expected = _int(rec.get("expected_unique_stored_bytes"), "expected_unique_stored_bytes")
    if read < 0 or expected <= 0:
        raise Missing(f"read_bytes {read} / expected {expected}: not a measurement")
    host = cache.get("host_cache")
    if not isinstance(host, str) or not host:
        raise Missing("host_cache label not recorded (D-14 item 4)")
    fraction = read / expected
    observed = {"resident_fraction": resident, "read_fraction": round(fraction, 4), "host_cache": host}
    problems = []
    if resident > max_resident:
        problems.append(f"{resident:.2%} of the world pages resident before the probe > {max_resident:.0%}")
    if not _compare(entry["op"], fraction, _finite(limit, "limit")):
        problems.append(f"read {read} B = {fraction:.3f} x the oracle's {expected} B, needs {entry['op']} {limit}")
    if problems:
        return INVALID, observed, f"{CACHE_WARM}: " + "; ".join(problems)
    return PASS, observed, (f"cold: {resident:.2%} resident before, read {fraction:.2f} x the oracle; "
                            f"host_cache {host} (present: guest-cold only)")


# --------------------------------------------------------------------------
# gates (ADR 8.3)
# --------------------------------------------------------------------------


def g1_exit(entry: dict, limit: Any, ctx: Ctx) -> Result:
    ws = ctx.world()
    code = _int(_get(ws, "process.exit_code"), "process.exit_code")
    timed_out = _get(ws, "process.timed_out")
    marker = _get(ws, "driver.reason")
    if timed_out is not False:
        return FAIL, code, f"timed_out {timed_out!r}"
    if code != limit:
        return FAIL, code, f"exit code {code}"
    if marker != FINAL_MARKER:
        return FAIL, code, f"no final marker (driver reason {marker!r})"
    return PASS, code, f"exit {code}, final marker '{FINAL_MARKER}'"


def g2a_budget(entry: dict, limit: Any, ctx: Ctx) -> Result:
    fl = _get(ctx.world(), "flythrough")
    peak = _metric(_get(fl, "streaming_whole_run.peak_vram_mb"), "peak_vram_mb")
    budgets = _get(fl, "settings_whole_run.effective_vram_budget_mb")
    if not isinstance(budgets, list) or not budgets:
        raise Missing("settings_whole_run.effective_vram_budget_mb: absent or empty")
    budget = min(_finite(b, "effective_vram_budget_mb") for b in budgets)
    pct = 100.0 * peak / budget
    status = PASS if _compare(entry["op"], pct, _finite(limit, "limit")) else FAIL
    return status, round(pct, 3), f"peak {peak:.1f} MiB of {budget:.0f} MiB effective budget ({pct:.2f} %)"


def g4_rss(entry: dict, limit: Any, ctx: Ctx) -> Result:
    rss = _metric(_get(ctx.world(), "rss.peak_rss_bytes"), "peak_rss_bytes") / GIB
    status = PASS if _compare(entry["op"], rss, _finite(limit, "limit")) else FAIL
    return status, round(rss, 3), f"peak RSS {rss:.2f} GiB"


SETTLE_DEADLINE_MISSED = "settle_deadline_missed"


def g6_settle(entry: dict, limit: Any, ctx: Ctx) -> Result:
    wanted = entry.get("checkpoints")
    if not isinstance(wanted, list) or not wanted:
        raise Missing("entry lists no checkpoints")
    if entry.get("op") != "<=":
        raise Missing(f"op {entry.get('op')!r}: a settle gate is an upper bound")
    bound = _finite(limit, "limit")
    worst, worst_at, found, missed = None, "", set(), []
    for p in ctx.passes():
        for c in p.get("checkpoints") or []:
            if c.get("checkpoint") not in wanted:
                continue
            label = f"pass {p.get('pass_index')} {c.get('checkpoint')}"
            found.add(c.get("checkpoint"))
            settle = c.get("settle_s")
            if (c.get("settled") is False and isinstance(settle, dict)
                    and settle.get("reason") == SETTLE_DEADLINE_MISSED):
                # BV-13a (C-starve, ADR 8.5): never settled within a deadline at or above the
                # limit is a measured failure. A deadline inside the limit proves nothing.
                deadline = _finite(c.get("settle_deadline_s"), f"{label} settle_deadline_s")
                if deadline < bound:
                    raise Missing(f"{label}: deadline {deadline:g} s is inside the limit {bound:g} s")
                missed.append(f"{label} (deadline {deadline:g} s)")
                continue
            value = _metric(settle, f"{label} settle_s")
            if worst is None or value > worst:
                worst, worst_at = value, label
    absent = [cp for cp in wanted if cp not in found]
    if absent:
        raise Missing(f"checkpoints {absent} absent")
    if missed:
        return FAIL, None, f"{SETTLE_DEADLINE_MISSED}: never settled at {', '.join(missed)}"
    if worst is None:
        raise Missing("no settle time")
    status = PASS if _compare(entry["op"], worst, bound) else FAIL
    return status, round(worst, 3), f"worst settle {worst:.2f} s at {worst_at}"


OVERFLOW_AT_CHECKPOINT = "overflow_at_checkpoint"


def _checkpoint_split_detail(passes: Any) -> str:
    """#1457 (report-only): the checkpoint drop intervals named by where they were observed, the
    settle window or the settled pose. The verdict above counts both; a part that was not
    measured is said so, never read as 0."""
    parts = []
    for key, text in (("overlap_drops_checkpoints_settle_window", "settle window"),
                      ("overlap_drops_checkpoints_settled_pose", "settled pose")):
        windows = [p.get(key) if isinstance(p, dict) else None for p in passes]
        if windows and all(isinstance(w, dict) and w.get("status") == OK and type(w.get("drop_events")) is int
                           for w in windows):
            parts.append(f"{text} {sum(w['drop_events'] for w in windows)}")
        else:
            parts.append(f"{text} not measured")
    return ", ".join(parts)


def g10_overflow(entry: dict, limit: Any, ctx: Ctx) -> Result:
    """#1393, ADR G10: overlap records dropped (missing splats) at the checkpoints.

    Reads `passes[].overlap_drops_checkpoints` (probe_summary.overlap_drops). A pass whose window
    is not OK (no drop columns, no readback completed in the window, a counter that went
    backwards) is MISSING: zero drops are never inferred from an absent signal. The observed
    value is the number of readback intervals with a drop on any channel.
    """
    events, records, samples, sites, absent = 0, 0, 0, {"tile_range": 0, "budget": 0, "raster_cap": 0}, []
    for p in ctx.passes():
        label = f"pass {p.get('pass_index')}"
        win = p.get("overlap_drops_checkpoints")
        if not isinstance(win, dict) or win.get("status") != OK:
            absent.append(f"{label}: overlap_drops_checkpoints "
                          f"{win.get('status') if isinstance(win, dict) else 'absent'} "
                          f"({win.get('reason', 'no reason') if isinstance(win, dict) else 'not published'})")
            continue
        n = _int(win.get("drop_events"), f"{label} drop_events")
        got = _int(win.get("readback_samples"), f"{label} readback_samples")
        if n < 0 or got <= 0:
            absent.append(f"{label}: drop_events {n}, readback_samples {got}")
            continue
        events += n
        samples += got
        records += _int(win.get("sampled_dropped_records"), f"{label} sampled_dropped_records")
        sites["tile_range"] += _int(win.get("binning_tile_range_drop_events"), f"{label} binning_tile_range_drop_events")
        sites["budget"] += _int(win.get("binning_budget_drop_events"), f"{label} binning_budget_drop_events")
        sites["raster_cap"] += _int(win.get("raster_tile_cap_drop_events"), f"{label} raster_tile_cap_drop_events")
    if absent:
        raise Missing("; ".join(absent))
    detail = (f"{events} drop intervals in {samples} readbacks at the checkpoints (binning tile range "
              f"{sites['tile_range']}, binning budget {sites['budget']}, raster cap {sites['raster_cap']}; "
              f">= {records} records dropped in the sampled frames; {_checkpoint_split_detail(ctx.passes())})")
    if not _compare(entry["op"], events, _finite(limit, "limit")):
        return FAIL, events, f"{OVERFLOW_AT_CHECKPOINT}: {detail}"
    return PASS, events, detail


INCOMPLETE_VIEW = "incomplete_view"


def g16_view_coverage(entry: dict, limit: Any, ctx: Ctx) -> Result:
    """Gate repair (report-only until BV-14): how complete the view was, moving and at the stops.

    The settle gates (G6, G6t, M1-settle) only see the eight checkpoints, and only through the
    settle condition. This entry reads every moving row of every repetition
    (`passes[].moving_coverage`, probe_summary.moving_coverage) and every checkpoint:

    * the share of moving frames in which a needed chunk was not GPU-resident (queued and in
      flight included);
    * the share of sampled moving frames whose drawn count is below `drawn_floor` x the no-LOD
      expected count at that pose (ADR V9's 50 % floor), and each checkpoint's
      `drawn_fraction_of_expected` against the same floor. The expected count has no LOD, so
      LOD thinning falls below the floor as well as missing chunks do (G11 compares against a
      same-LOD reference and cannot see it).

    Both shares are compared with the limit (% of frames). Any record that is absent or not OK
    is MISSING, never a pass.
    """
    if entry.get("op") != "<=":
        raise Missing(f"op {entry.get('op')!r}: a share of incomplete frames is an upper bound")
    bound = _finite(limit, "limit")
    floor = _finite(entry.get("drawn_floor"), "drawn_floor")
    absent: List[str] = []
    frames = holes = samples = below = 0
    checkpoints: Dict[str, float] = {}
    for p in ctx.passes():
        label = f"pass {p.get('pass_index')}"
        mc = p.get("moving_coverage")
        if not isinstance(mc, dict) or mc.get("status") != OK:
            absent.append(f"{label}: moving_coverage {mc.get('status') if isinstance(mc, dict) else 'absent'} "
                          f"({mc.get('reason', 'no reason') if isinstance(mc, dict) else 'not published'})")
        else:
            nnr = mc.get("needed_not_resident") if isinstance(mc.get("needed_not_resident"), dict) else {}
            drawn = mc.get("drawn_fraction") if isinstance(mc.get("drawn_fraction"), dict) else {}
            try:
                frames += _int(nnr.get("frames_with_signal"), f"{label} frames_with_signal")
                holes += _int(nnr.get("frames_gt0"), f"{label} needed_not_resident frames_gt0")
                if drawn.get("status") != OK:
                    raise Missing(f"{label}: drawn_fraction {drawn.get('status')!r} "
                                  f"({drawn.get('reason', 'no reason')})")
                samples += _int(drawn.get("samples"), f"{label} drawn samples")
                below += _int(drawn.get("frames_below_floor"), f"{label} frames_below_floor")
            except Missing as exc:
                absent.append(str(exc))
        for c in p.get("checkpoints") or []:
            where = f"{label} {c.get('checkpoint')}"
            try:
                checkpoints[where] = _metric(c.get("drawn_fraction_of_expected"), f"{where} drawn_fraction_of_expected")
            except Missing as exc:
                absent.append(str(exc))
    if absent:
        raise Missing("; ".join(absent))
    if frames <= 0 or samples <= 0 or not checkpoints:
        raise Missing(f"{frames} moving frames, {samples} drawn samples, {len(checkpoints)} checkpoints: "
                      "nothing to judge")
    hole_pct = 100.0 * holes / frames
    below_pct = 100.0 * below / samples
    cps_below = [k for k, v in checkpoints.items() if v < floor]
    observed = {
        "moving_needed_not_resident_pct": round(hole_pct, 3), "moving_frames": frames,
        "moving_drawn_below_floor_pct": round(below_pct, 3), "drawn_samples": samples, "drawn_floor": floor,
        "checkpoints_below_floor": len(cps_below), "checkpoint_drawn_fraction": {k: round(v, 3) for k, v in checkpoints.items()},
    }
    detail = (f"needed chunk not GPU-resident in {holes} of {frames} moving frames ({hole_pct:.2f} %); "
              f"drawn < {floor:g} x expected in {below} of {samples} sampled moving frames ({below_pct:.2f} %) "
              f"and at {len(cps_below)} of {len(checkpoints)} checkpoints")
    problems = []
    if not _compare(entry["op"], hole_pct, bound):
        problems.append("needed_not_resident")
    if not _compare(entry["op"], below_pct, bound):
        problems.append("moving_drawn_below_floor")
    if cps_below:
        problems.append("checkpoint_drawn_below_floor")
    if problems:
        return FAIL, observed, f"{INCOMPLETE_VIEW}: {detail} [{', '.join(problems)}]"
    return PASS, observed, detail


# --------------------------------------------------------------------------
# the HLOD arm (N10): the counterpart signal of an entry, and the entries that exist for this arm only
# --------------------------------------------------------------------------


def _hlod(ctx: Ctx, path: str) -> Any:
    return _get(ctx.world(), "hlod." + path)


def _source_identity(ctx: Ctx) -> dict:
    ws = ctx.world()
    identity = _get(ws, "source_identity")
    if identity.get("verified") is not True or identity.get("leaf_splat_count") != ws.get("splat_count"):
        raise Missing("source_identity: the tree's leaves are not proven to be the committed world's splats")
    return identity


def hlod_route(entry: dict, limit: Any, ctx: Ctx) -> Result:
    status = _hlod(ctx, "route_evidence.status")
    if status != limit:
        return INVALID, status, "route_unproven: native flags, payload epoch, loaded digest or fresh counts are missing"
    return PASS, status, "the HLOD route drew the admitted tree"


def hlod_v2_digests(entry: dict, limit: Any, ctx: Ctx) -> Result:
    """The tree is built from the committed plain world. Its own digest follows the tree sources, so it is not
    committed: the cache check verified it, and the route proof ties the loaded file to it."""
    name = ctx.gate_world_name()
    committed = _get(ctx.glob, f"worlds.{name}")
    identity, ws = _source_identity(ctx), ctx.world()
    observed = {"source": str(identity.get("file_sha256"))[:12], "tree": str(ws.get("tree_sha"))[:12]}
    problems = [f"{key} {got!r} != committed {committed.get(key)!r}" for key, got in (
        ("file_sha256", identity.get("file_sha256")), ("generator_params_sha", ws.get("generator_params_sha")),
        ("splat_count", ws.get("splat_count"))) if got != committed.get(key)]
    if problems:
        return INVALID, observed, "world_digest_mismatch: " + "; ".join(problems)
    if ctx.step_status("cache_check") != OK:
        return INVALID, observed, "no OK cache_check record: the tree was not verified this run"
    return PASS, observed, f"the tree of {name} comes from the committed world; both files verified by cache_check"


def hlod_v3_vram_ratio(entry: dict, limit: Any, ctx: Ctx) -> Result:
    _source_identity(ctx)
    return v3_vram_ratio(entry, limit, ctx)


def hlod_peak_resident(entry: dict, limit: Any, ctx: Ctx) -> Result:
    pool = _metric(_hlod(ctx, "diagnostics.hlod_bundle_device_bytes"), "hlod_bundle_device_bytes")
    per_splat = _finite(ctx.glob.get("gpu_bytes_per_splat"), "globals.gpu_bytes_per_splat")
    fraction = pool / (_int(ctx.world().get("splat_count"), "splat_count") * per_splat)
    if not _compare(entry["op"], fraction, _finite(limit, "limit")):
        return INVALID, round(fraction, 4), f"resident_too_large: the node pool holds {fraction:.1%} of the world"
    return PASS, round(fraction, 4), f"the node pool holds {fraction:.1%} of the world"


def hlod_g2a_budget(entry: dict, limit: Any, ctx: Ctx) -> Result:
    """Everything the route owns against the limit it admits against, not only the node pool."""
    owned = _metric(_hlod(ctx, "diagnostics.hlod_route_owned_bytes"), "hlod_route_owned_bytes")
    budget = _metric(_hlod(ctx, "diagnostics.hlod_ledger_limit_bytes"), "hlod_ledger_limit_bytes")
    if budget <= 0:
        raise Missing(f"hlod_ledger_limit_bytes {budget}")
    pct = 100.0 * owned / budget
    status = PASS if _compare(entry["op"], pct, _finite(limit, "limit")) else FAIL
    return status, round(pct, 3), f"route peak {owned / MIB:.0f} MiB of {budget / MIB:.0f} MiB ledger limit ({pct:.2f} %)"


def hlod_g10_overflow(entry: dict, limit: Any, ctx: Ctx) -> Result:
    """A drop measured in one repetition is a FAIL even when the other repetition's window is missing."""
    for p in ctx.passes():
        single = Ctx(ctx.th, ctx.tier, ctx.arm, {})
        single.passes = lambda p=p: [p]  # type: ignore[method-assign]
        try:
            result = g10_overflow(entry, limit, single)
        except Missing:
            continue
        if result[0] == FAIL:
            return result
    return g10_overflow(entry, limit, ctx)


def _coverage(ctx: Ctx) -> List[Tuple[str, dict]]:
    out = []
    for p in ctx.passes():
        rec = p.get("hlod_coverage")
        if not isinstance(rec, dict) or rec.get("status") != OK:
            raise Missing(f"pass {p.get('pass_index')}: hlod_coverage "
                          f"{rec.get('reason', rec.get('status')) if isinstance(rec, dict) else 'absent'}")
        out.append((f"pass {p.get('pass_index')}", rec))
    return out


def hlod_settings(entry: dict, limit: Any, ctx: Ctx) -> Result:
    if not isinstance(limit, dict) or not limit:
        raise Missing("thresholds: globals.settings.hlod absent")
    node = _get(ctx.world(), "driver.node_readback")
    absent = [key for key in limit if key not in node]
    if absent:
        raise Missing(f"node readback lacks {absent}")
    problems = [f"node {key} {node[key]!r}, frozen {want!r}" for key, want in limit.items()
                if not _same_setting(node[key], want)]
    budgets = set()
    for label, rec in _coverage(ctx):
        budgets |= {_get(rec, "page_budget.min"), _get(rec, "page_budget.max")}
    if len(budgets) != 1:
        problems.append(f"page budget moved between {min(budgets)} and {max(budgets)} pages")
    observed = {"page_budget": sorted(budgets)}
    if problems:
        return INVALID, observed, "settings_drifted: " + "; ".join(problems)
    return PASS, observed, "the node reports the frozen settings; one page budget in every measured row"


def hlod_evictions(entry: dict, limit: Any, ctx: Ctx) -> Result:
    value = _metric(_hlod(ctx, "counters.hlod_stream_evicted_total"), "hlod_stream_evicted_total")
    if not _compare(entry["op"], value, _finite(limit, "limit")):
        return INVALID, value, f"not_streaming: {value:.0f} evicted nodes, needs {entry['op']} {limit}"
    return PASS, value, f"{value:.0f} evicted nodes"


def hlod_stop_gap(checkpoint: dict, label: str = "checkpoint") -> Optional[str]:
    """What a settled stop still lacks of the detail its error limit asks for; None for a complete one.

    A refinement can be left out in three ways, and each has its own signal: its nodes are wanted
    (`hlod_desired_nodes`), it is named as missed, or a page, splat or record limit ended the walk before
    it, which leaves neither a demand nor a miss but only the refused node and `budget_bound`.
    """
    missed, bound, refused = (checkpoint.get(f"hlod_cut_{key}")
                              for key in ("residency_missed", "budget_bound", "first_cap_refused_node"))
    if not isinstance(missed, list) or type(bound) is not bool or type(refused) is not int:
        raise Missing(f"{label}: no cut residency record")
    if (wanted := _int(checkpoint.get("hlod_desired_nodes"), f"{label} hlod_desired_nodes")) or missed:
        return f"{wanted} nodes still wanted, {len(missed)} refinements not loaded"
    if bound or refused != -1:
        return f"a limit cut the detail short, first at node {refused}"
    return None


def hlod_settle(entry: dict, limit: Any, ctx: Ctx) -> Result:
    problems, seen = [], 0
    for p in ctx.passes():
        for c in p.get("checkpoints") or []:
            seen += 1
            label = f"pass {p.get('pass_index')} {c.get('checkpoint')}"
            if c.get("evidence_verdict") is None or not isinstance(c.get("settled"), bool):
                raise Missing(f"{label}: no settle record")
            if c["evidence_verdict"] != "VALID":
                problems.append(f"evidence_invalid: {label} {c['evidence_verdict']}")
            elif c.get("settled") is not True:
                problems.append(f"settle_deadline_missed: {label}")
            elif (gap := hlod_stop_gap(c, label)) is not None:
                problems.append(f"detail_missing: {label} ({gap})")
    if seen == 0:
        raise Missing("no checkpoint in any repetition")
    if problems:
        return INVALID, seen, "; ".join(problems)
    return PASS, seen, f"{seen} checkpoints settled in full detail: nothing wanted, nothing missed, no limit in the way"


def hlod_cold(entry: dict, limit: Any, ctx: Ctx) -> Result:
    """V10 without its second half: no oracle says how many bytes the flown path must read from the tree."""
    cache = ctx.cold_cache()
    if not isinstance(cache, dict):
        raise Missing("no D-14 cold-cache record")
    resident = _finite(_get(cache, "residency.resident_fraction"), "residency.resident_fraction")
    read = _int(cache.get("cold_read_bytes"), "cold_read_bytes")
    observed = {"resident_fraction": resident, "cold_read_bytes": read, "host_cache": cache.get("host_cache")}
    if not _compare(entry["op"], resident, _finite(limit, "limit")):
        return INVALID, observed, f"{CACHE_WARM}: {resident:.2%} of the tree's pages resident before the probe"
    if read <= 0:
        return INVALID, observed, f"{CACHE_WARM}: the first repetition read nothing from the disk"
    return PASS, observed, f"{resident:.2%} resident before; the first repetition read {read / GIB:.2f} GiB from the disk"


def hlod_view(entry: dict, limit: Any, ctx: Ctx) -> Result:
    """G16's question for a route that draws a coarser node while a finer one loads: did a moving frame show no
    world, or a node without data? How often a finer node was still wanted is reported, never judged."""
    bound, frames, dark, holes, waiting = _finite(limit, "limit"), 0, 0, 0, 0
    for _, rec in _coverage(ctx):
        frames += _int(rec.get("moving_frames"), "moving_frames")
        dark += _int(rec.get("frames_without_world"), "frames_without_world")
        holes += _int(_get(rec, "drawn_without_data.frames_gt0"), "drawn_without_data")
        waiting += _int(_get(rec, "waiting_for_detail.frames_gt0"), "waiting_for_detail")
    if frames <= 0:
        raise Missing("no moving frame")
    observed = {"moving_frames": frames, "without_world_pct": round(100.0 * dark / frames, 3),
                "drawn_without_data_pct": round(100.0 * holes / frames, 3),
                "waiting_for_detail_pct": round(100.0 * waiting / frames, 3)}
    detail = (f"{dark} of {frames} moving frames without the world, {holes} with a drawn node without data; "
              f"{waiting} ({observed['waiting_for_detail_pct']:.1f} %) still waited for a finer node (reported only)")
    if not (_compare(entry["op"], 100.0 * dark / frames, bound) and _compare(entry["op"], 100.0 * holes / frames, bound)):
        return FAIL, observed, f"{INCOMPLETE_VIEW}: {detail}"
    return PASS, observed, detail


def hlod_first_visible(entry: dict, limit: Any, ctx: Ctx) -> Result:
    value = _metric(_get(ctx.world(), "flythrough.first_visible_ms"), "first_visible_ms")
    status = PASS if _compare(entry["op"], value, _finite(limit, "limit")) else FAIL
    return status, value, f"the first frame with the world came after {value:.0f} ms"


def hlod_no_progress(entry: dict, limit: Any, ctx: Ctx) -> Result:
    value, index = max((_metric(p.get("no_progress_frames"), "no_progress_frames"), p.get("pass_index")) for p in ctx.passes())
    status = PASS if _compare(entry["op"], value, _finite(limit, "limit")) else FAIL
    return status, value, f"{value:.0f} frames waited without progress, at worst in repetition {index}"


#: Compared and reported, never counted in a verdict: the frame time, with the corridor lane's budgets.
HLOD_REPORTED = (
    ("frame_p95_ms", 95.0),
    ("frame_p95_to_avg_ratio", 2.25),
)


def hlod_reported(ctx: Ctx) -> List[dict]:
    """One row per value: OK, EXCEEDED or MISSING. The worst repetition counts; one without its value is MISSING."""
    def wall(key: str) -> List[float]:
        return [_metric(_get(p, f"moving_frame_breakdown.wall_frame.{key}"), key) for p in ctx.passes()]

    read: Dict[str, Callable[[], float]] = {
        "frame_p95_ms": lambda: max(wall("p95_frames")),
        "frame_p95_to_avg_ratio": lambda: max(p95 / avg for p95, avg in zip(wall("p95_frames"), wall("mean"))),
    }
    rows = []
    for name, limit in HLOD_REPORTED:
        try:
            value = read[name]()
            rows.append({"id": name, "observed": value, "limit": limit, "status": OK if value <= limit else "EXCEEDED"})
        except (Missing, ZeroDivisionError) as exc:
            rows.append({"id": name, "observed": None, "limit": limit, "status": "MISSING", "reason": str(exc)})
    return rows


#: Entry -> evaluator on the HLOD arm. Entries of arm `both` read the counterpart signal at the same value.
HLOD_EVALUATORS: Dict[str, Evaluator] = {
    "V1": v1_contention, "V2": hlod_v2_digests, "V3": hlod_v3_vram_ratio, "V5": v5_path_coverage, "V8": v8_binary,
    "V9-peak-resident": hlod_peak_resident, "G1": g1_exit, "G2a": hlod_g2a_budget, "G4": g4_rss,
    "G6": g6_settle, "G6t": g6_settle, "G10": hlod_g10_overflow,
    "V0h-route": hlod_route, "V7h-settings": hlod_settings, "V9h-evictions": hlod_evictions,
    "M1h-settle": hlod_settle, "V10h-cold": hlod_cold, "G16h-view": hlod_view,
    "G17h-first-visible": hlod_first_visible, "G18h-no-progress": hlod_no_progress,
}


EVALUATORS: Dict[str, Evaluator] = {
    "V1": v1_contention,
    "V2": v2_committed_digests,
    "V3": v3_vram_ratio,
    "V5": v5_path_coverage,
    "V7": v7_settings,
    "V8": v8_binary,
    "V9-evictions": v9_evictions,
    "V9-peak-resident": v9_peak_resident,
    "M1-settle": m1_settle,
    "V10": v10_cold_cache,
    "G1": g1_exit,
    "G2a": g2a_budget,
    "G4": g4_rss,
    "G6": g6_settle,
    "G6t": g6_settle,
    "G10": g10_overflow,
    "G16": g16_view_coverage,
}


# --------------------------------------------------------------------------
# verdict
# --------------------------------------------------------------------------


def _limit(entry: dict, tier: str, glob: dict) -> Any:
    tiers = entry.get("tiers")
    if not isinstance(tiers, dict) or tier not in tiers:
        raise Missing(f"no value for tier {tier}")
    value = tiers[tier]
    if isinstance(value, str) and value.startswith("globals."):
        return _get(glob, value[len("globals."):])
    return value


#: `row["evidence"]` (#1390): whether the entry's signals were present. "missing" for every
#: row the module could not judge (absent or unreadable signal, no evaluator, no value for
#: the tier, unknown arm or status); "present" when an evaluator judged present signals,
#: whatever the status; "not_applicable" for an entry of another arm. Consumers (the
#: BV-13a controls) read this field, never the wording of `reason`.
EVIDENCE_PRESENT, EVIDENCE_MISSING, EVIDENCE_NOT_APPLICABLE = "present", "missing", "not_applicable"


def _evaluate_entry(section: str, gid: str, entry: Any, ctx: Ctx) -> dict:
    row: Dict[str, Any] = {"id": gid, "section": section, "evidence": EVIDENCE_MISSING}
    if not isinstance(entry, dict):
        row.update(status=INVALID, reason="entry is not an object")
        return row
    row.update({k: entry.get(k) for k in ("class", "mode", "op", "arm", "unit")})
    arm = entry.get("arm")
    if arm not in ARMS:
        row.update(status=INVALID, reason=f"unknown arm {arm!r}")
        return row
    if arm not in ("both", ctx.arm):
        row.update(status=NOT_APPLICABLE, reason=f"arm {arm}, run arm {ctx.arm}", evidence=EVIDENCE_NOT_APPLICABLE)
        return row
    if ctx.arm == "hlod":
        for record in ctx.th.get("retired_entries") or []:
            if isinstance(record, dict) and record.get("entry") == gid and record.get("arm") == "hlod":
                row.update(status=NOT_APPLICABLE, evidence=EVIDENCE_NOT_APPLICABLE,
                           reason=f"retired on the HLOD arm ({record.get('decision')}, {record.get('date')}), replaced by "
                                  f"{record.get('replaced_by') or 'nothing'}: {record.get('reason')}")
                return row
    evaluator = (HLOD_EVALUATORS if ctx.arm == "hlod" else EVALUATORS).get(gid)
    if evaluator is None:
        row.update(status=INVALID, reason=f"no evaluator for {gid}: an entry the module cannot judge never passes")
        return row
    evidence = EVIDENCE_MISSING
    try:
        limit = _limit(entry, ctx.tier, ctx.glob)
        row["limit"] = limit if not isinstance(limit, (dict, list)) else entry["tiers"][ctx.tier]
        status, observed, reason = evaluator(entry, limit, ctx)
        evidence = EVIDENCE_PRESENT
    except Missing as exc:
        status, observed, reason = INVALID, None, f"MISSING: {exc}"
    except (TypeError, ValueError, KeyError, AttributeError) as exc:
        status, observed, reason = INVALID, None, f"unreadable signal: {type(exc).__name__}: {exc}"
    if status not in (PASS, FAIL, INVALID, VOID):
        reason = f"unknown status {status!r}: {reason}"
        status, evidence = INVALID, EVIDENCE_MISSING
    if section == "validity" and status == FAIL:
        status = INVALID  # ADR 8.2: a validity failure is INVALID, never FAIL
    row.update(status=status, observed=observed, reason=reason, evidence=evidence)
    return row


def combine(rows: Sequence[dict]) -> Tuple[str, str]:
    """VOID > INVALID (validity) > FAIL (gates) > INVALID (gates) > PASS. Nothing counted: NOT_RUN."""
    counted = [r for r in rows if r.get("status") != NOT_APPLICABLE]
    if not counted:
        return NOT_RUN, "no entry applies"
    validity = [r for r in counted if r["section"] == "validity"]
    gates = [r for r in counted if r["section"] != "validity"]
    for r in counted:
        if r["status"] == VOID:
            return VOID, f"{r['id']}: {r.get('reason', '')}"
    bad = [r for r in validity if r["status"] != PASS]
    if bad:
        return INVALID, "; ".join(f"{r['id']} {r['status']}" for r in bad)
    failed = [r for r in gates if r["status"] == FAIL]
    if failed:
        return FAIL, "; ".join(f"{r['id']} FAIL" for r in failed)
    bad = [r for r in gates if r["status"] != PASS]
    if bad:
        return INVALID, "; ".join(f"{r['id']} {r['status']}" for r in bad)
    return PASS, f"{len(counted)} entries PASS"


def evaluate(thresholds: Any, tier: str, arm: str, inputs: dict) -> dict:
    """The gate verdict of one run. Pure."""
    out: Dict[str, Any] = {"schema": SCHEMA, "tier": tier, "arm": arm, "report_only": True, "entries": []}
    if not isinstance(thresholds, dict) or thresholds.get("schema") != THRESHOLDS_SCHEMA:
        out.update(verdict=INVALID, reason="thresholds unreadable or of an unknown schema",
                   enforced_verdict=INVALID, enforced_reason="thresholds unreadable")
        return out
    out["thresholds_source_run"] = (thresholds.get("provenance") or {}).get("source_run", {}).get("run_id")
    if inputs.get("summary") is None:
        reason = inputs.get("summary_error") or "the probe wrote no summary"
        out.update(verdict=NOT_RUN, reason=f"nothing to judge: {reason}",
                   enforced_verdict=NOT_RUN, enforced_reason="nothing to judge")
        return out
    ctx = Ctx(thresholds, tier, arm, inputs)
    if ctx.tier_cfg is None:
        out.update(verdict=NOT_RUN, reason=f"tier {tier} has no thresholds (ADR 8.3 gates tier A and AB)",
                   enforced_verdict=NOT_RUN, enforced_reason="no thresholds for this tier")
        return out
    rows = []
    for section in SECTIONS:
        entries = thresholds.get(section)
        if not isinstance(entries, dict):
            rows.append({"id": section, "section": section, "status": INVALID, "reason": f"{section} absent"})
            continue
        for gid, entry in entries.items():
            rows.append(_evaluate_entry(section, gid, entry, ctx))
    out["entries"] = rows
    out["verdict"], out["reason"] = combine(rows)
    hard = [r for r in rows if r.get("mode") == "hard"]
    if hard:
        out["enforced_verdict"], out["enforced_reason"] = combine(hard)
    else:
        out["enforced_verdict"] = NOT_RUN
        out["enforced_reason"] = "no entry is hard yet (BV-14 makes the correctness gates hard); report-only"
    out["report_only"] = not hard
    if arm == "hlod":
        try:
            hlod = ctx.world().get("hlod") or {}
        except Missing:
            hlod = {}
        by_id = {r["id"]: r["status"] for r in rows}
        controls = ctx.step_status("controls") or NOT_RUN
        out.update(render_status=inputs["summary"].get("status", NOT_RUN), diagnostics=hlod.get("diagnostics", {}),
                   checkpoint_draws=hlod.get("checkpoints", []), reported=hlod_reported(ctx),
                   availability={"route_proof": by_id.get("V0h-route", NOT_RUN), "checkpoint_settle": by_id.get("M1h-settle", NOT_RUN),
                                 "controls": PASS if controls == OK else controls})
    return out


# --------------------------------------------------------------------------
# I/O
# --------------------------------------------------------------------------


def _read_json(path: Path) -> Tuple[Optional[Any], Optional[str]]:
    try:
        return json.loads(path.read_text(encoding="utf-8")), None
    except FileNotFoundError:
        return None, f"{path.name} absent"
    except (OSError, ValueError) as exc:
        return None, f"{path.name} unreadable: {exc}"


def load_thresholds(path: Path = THRESHOLDS_FILE) -> Any:
    data, _ = _read_json(path)
    return data


def load_inputs(out: Path, sha: Optional[str] = None) -> dict:
    summary, summary_error = _read_json(out / SUMMARY_PATH)
    build_info, _ = _read_json(out / BUILD_INFO_FILE)
    steps: Dict[str, Any] = {}
    steps_dir = out / "steps"
    if steps_dir.is_dir():
        for path in sorted(steps_dir.glob("*.json")):
            record, _ = _read_json(path)
            steps[path.stem] = record
    return {"summary": summary, "summary_error": summary_error, "build_info": build_info, "steps": steps, "sha": sha}


def evaluate_out_dir(out: Path, tier: str, arm: str = "flat", sha: Optional[str] = None,
                     thresholds_path: Path = THRESHOLDS_FILE) -> dict:
    result = evaluate(load_thresholds(thresholds_path), tier, arm, load_inputs(out, sha))
    (out / GATE_VERDICT_FILE).write_text(json.dumps(result, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return result


def markdown(result: dict) -> str:
    lines = [
        "## Beyond-VRAM gate verdict (BV-09, report-only until BV-14)",
        "",
        f"Gate verdict: **{result.get('verdict')}** ({result.get('reason', '')}); "
        f"enforced: **{result.get('enforced_verdict')}** ({result.get('enforced_reason', '')})",
        "",
        "| Entry | Class | Mode | Status | Observed | Limit | Detail |",
        "| --- | --- | --- | --- | --- | --- | --- |",
    ]
    for r in result.get("entries", []):
        observed = r.get("observed")
        if isinstance(observed, (dict, list)):
            observed = json.dumps(observed, sort_keys=True)[:80]
        lines.append(
            f"| `{r.get('id')}` | {r.get('class', '')} | {r.get('mode', '')} | {r.get('status')} | "
            f"{observed} | {r.get('op', '')} {r.get('limit', '')} | {str(r.get('reason', '')).replace('|', '/')} |"
        )
    if result.get("arm") == "hlod":
        lines += ["", "Reported only, never part of the verdict:", "", "| Value | Observed | Limit | Status |", "| --- | --- | --- | --- |"]
        lines += [f"| `{r['id']}` | {r['observed']} | <= {r['limit']} | {r['status']} |" for r in result.get("reported", [])]
        lines += ["", "Diagnostics:", "", json.dumps(result.get("diagnostics", {}), sort_keys=True),
                  "", "Checkpoint drawn splats/nodes (offline comparison):", "",
                  json.dumps(result.get("checkpoint_draws", []), sort_keys=True)]
    return "\n".join(lines) + "\n"


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("--out", type=Path, required=True, help="the lane's output directory")
    parser.add_argument("--tier", required=True)
    parser.add_argument("--arm", default="flat", choices=("flat", "hlod"))
    parser.add_argument("--sha", default=None, help="the commit the run built (GITHUB_SHA)")
    parser.add_argument("--thresholds", type=Path, default=THRESHOLDS_FILE)
    args = parser.parse_args(argv)
    result = evaluate_out_dir(args.out, args.tier, args.arm, args.sha, args.thresholds)
    print(markdown(result))
    return VERDICT_EXIT[result["enforced_verdict"]]


if __name__ == "__main__":
    sys.exit(main())
