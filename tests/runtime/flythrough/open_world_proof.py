#!/usr/bin/env python3
"""The release gate's open-world proof from one HLOD fly-through (decision N12).

`dispatch_lane.py summarize --mode hlod` writes it after `verdict.json`. It holds measured values and
flags: `tests/ci/check_renderer_release_gates.py` compares the values with the limits in
`docs/reference/renderer_release_gate_manifest.json`. A value the run did not measure is null, which
the gate refuses. Two flags carry the lane's own judgement, because the values alone do not say
whether the run was the right one (world, camera path, card) or whether its controls fired.
"""

from __future__ import annotations

import json
import re
from pathlib import Path
from typing import Any, Callable, Dict, Optional

import flythrough_controls as fc
import flythrough_verdict as fv

OPEN_WORLD_PROOF_FILE = "open_world_proof.json"
SCHEMA = "godotgs-open-world-proof-hlod/2"
DROP_WINDOWS = (
    ("overlap_drops_moving", "while_moving", "Moving"),
    ("overlap_drops_checkpoints", "at_checkpoints", "Checkpoints"),
)
DROP_METRICS = (
    ("readback_samples", "minimum_readback_samples", min),
    ("drop_events", "overlap_drops", sum),
    ("raster_tile_cap_drop_events", "raster_tile_cap_drop_events", sum),
    ("sampled_dropped_records", "sampled_dropped_records", sum),
)


def _load(path: Path) -> dict:
    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    return document if isinstance(document, dict) else {}


def _value(read: Callable[[], Any]) -> Any:
    try:
        return read()
    except (KeyError, IndexError, TypeError, ValueError, ZeroDivisionError, fv.Missing):
        return None


def _metric(record: dict) -> Any:
    return record["value"] if record["status"] == "OK" else None


def _ok(record: dict) -> dict:
    if record["status"] != "OK":
        raise KeyError("status")
    return record


def _count(record: dict, key: str) -> int:
    value = record[key]
    if type(value) is not int or value < 0:
        raise ValueError(key)
    return value


def _drops(record: dict, key: str) -> int:
    """Every repetition needs an actual readback in the window being scored."""
    if _count(_ok(record), "readback_samples") == 0:
        raise ValueError("readback_samples")
    return _count(record, key)


def _screenshots(record: Optional[dict], directory: Optional[Path]) -> dict:
    """Count only named, present PNGs at proof time. This does not inspect their content."""
    files = record.get("files") if isinstance(record, dict) else None
    if not isinstance(files, list) or directory is None or not directory.is_dir():
        return {"status": "UNAVAILABLE", "moving": None, "checkpoints": None}
    moving = checkpoints = 0
    for name in set(f for f in files if isinstance(f, str)):
        if not re.fullmatch(r"p[0-9]+_(C[0-9]+|s[0-9]+_row[0-9]+)\.png", name):
            continue
        try:
            with (directory / name).open("rb") as stream:
                if stream.read(8) != b"\x89PNG\r\n\x1a\n":
                    continue
        except OSError:
            continue
        if "_row" in name:
            moving += 1
        else:
            checkpoints += 1
    complete = files and moving + checkpoints == len(files) and record.get("status") == "OK"
    return {"status": "PRESENT" if complete else "INCOMPLETE", "moving": moving,
            "checkpoints": checkpoints, "moving_every_n": record.get("moving_every_n")}


def _controls_fired(controls: dict) -> bool:
    """Every control of the arm ran, was really forced and ended with its expected tuple."""
    records = controls.get("controls")
    return (controls.get("schema") == fc.SCHEMA and controls.get("verdict") == "PASS" and isinstance(records, list)
            and sorted(str(r.get("control")) for r in records) == sorted(fc.HLOD_CONTROLS)
            and all(r.get("status") == "PASS" and r.get("forced") is True for r in records))


def _world_verified(world: dict, cache_check: dict) -> bool:
    """The flown file is the tree that this attempt's cache check verified, built from the plain world it verified."""
    data = cache_check["data"]
    tree = data["tree_verification"]
    return (cache_check["status"] == "OK" and tree["ok"] is True and world["source_identity"]["verified"] is True
            and world["tree_sha"] == tree["tree_sha"] and world["world_file_sha256"] == tree["output_file_sha256"]
            and world["source_identity"]["file_sha256"] == data["input_file_sha256"])


def build(summary: dict, build_info: dict, steps: Dict[str, dict], tier: str, lane: dict, controls: dict,
          meta: Optional[Dict[str, str]] = None, *, screenshot_dir: Optional[Path] = None) -> dict:
    world = _value(lambda: summary["worlds"][tier]) or {}
    passes = _value(lambda: world["flythrough"]["passes"]) or []
    checkpoints = [c for p in passes for c in p.get("checkpoints") or []]
    diagnostics = _value(lambda: world["hlod"]["diagnostics"]) or {}

    def per_pass(read: Callable[[dict], Any], combine: Callable[[list], Any]) -> Any:
        return _value(lambda: combine([read(p) for p in passes])) if passes else None

    def over_checkpoints(count: Callable[[dict], bool]) -> Any:
        return _value(lambda: sum(1 for c in checkpoints if count(c))) if checkpoints else None

    drop_metrics = {}
    for window, suffix, _ in DROP_WINDOWS:
        for field, name, combine in DROP_METRICS:
            drop_metrics[f"{name}_{suffix}"] = per_pass(lambda p: _drops(p[window], field), combine)

    def detail_wait(key: str, combine: Callable[[list], int]) -> Optional[int]:
        return per_pass(lambda p: _count(_ok(p["hlod_coverage"])["waiting_for_detail"], key), combine)

    owned = _value(lambda: _metric(diagnostics["hlod_route_owned_bytes"]) / _metric(diagnostics["hlod_ledger_limit_bytes"]))
    return {
        "schema": SCHEMA,
        "binary_commit": _value(lambda: build_info["provenance"]["commit"]),
        "binary_sha256": build_info.get("sha256"),
        "adapter": _value(lambda: world["driver"]["adapter"]),
        "tier": tier,
        "tree_sha": world.get("tree_sha"),
        "source_sha256": _value(lambda: world["source_identity"]["file_sha256"]),
        **{k: v for k, v in (meta or {}).items() if k in ("run_id", "run_attempt", "sha")},
        "proven": {
            "hlod_route": _value(lambda: world["hlod"]["route_evidence"]["status"]) == "OK",
            "world_verified": _value(lambda: _world_verified(world, steps["cache_check"])) is True,
            "run_complete": summary.get("status") == "OK" and _value(lambda: world["process"]["timed_out"]) is False,
            "no_foreign_gpu_load": _value(lambda: steps["contention"]["status"]) == "OK",
            "lane_verdict_pass": lane.get("verdict") == "PASS" and lane.get("job_verdict") == "PASS",
            "controls_fired": _value(lambda: _controls_fired(controls)) is True,
        },
        "measured": {
            "total_splats": _value(lambda: world["source_identity"]["leaf_splat_count"]),
            "repetitions": len(passes),
            "nodes_loaded": per_pass(lambda p: _ok(p["hlod_turnover"])["nodes_loaded"], min),
            "nodes_evicted": per_pass(lambda p: _ok(p["hlod_turnover"])["nodes_evicted"], min),
            "moving_frames": per_pass(lambda p: _ok(p["hlod_coverage"])["moving_frames"], sum),
            "moving_frames_without_world": per_pass(lambda p: _ok(p["hlod_coverage"])["frames_without_world"], sum),
            "moving_frames_drawing_unloaded_nodes": per_pass(
                lambda p: _ok(p["hlod_coverage"])["drawn_without_data"]["frames_gt0"], sum),
            "checkpoints": len(checkpoints),
            "checkpoints_not_complete": over_checkpoints(
                lambda c: c["evidence_verdict"] != "VALID" or c["settled"] is not True or fv.hlod_stop_gap(c) is not None),
            "cold_start_s": _value(lambda: _metric(passes[0]["checkpoints"][0]["settle_s"])),
            **drop_metrics,
            "vram_share_of_limit": owned,
            "exit_code": _value(lambda: world["process"]["exit_code"]),
        },
        "reported_only": {
            "moving_frames_waiting_for_detail": detail_wait("frames_gt0", sum),
            "waiting_for_detail_total_usec": detail_wait("total_usec", sum),
            "waiting_for_detail_longest_run_usec": detail_wait("longest_run_usec", max),
            "screenshots": _screenshots(_value(lambda: world["flythrough"]["screenshots"]), screenshot_dir),
        },
    }


def markdown(proof: dict) -> str:
    """Surface observations even when the report-only lane itself is green."""
    lines = ["### Open-world proof", "",
             "Readbacks are attributed when observed. Sampled record losses are lower bounds.", "",
             "| Window | Observation | Min samples per pass | Drop intervals | Raster cap intervals | Sampled records lost |",
             "| --- | --- | --- | --- | --- | --- |"]
    for _, suffix, label in DROP_WINDOWS:
        values = [proof["measured"][f"{name}_{suffix}"] for _, name, _ in DROP_METRICS]
        state = "DROPS OBSERVED" if any(values[1:]) else "UNMEASURED" if None in values else "NO DROPS OBSERVED"
        lines.append(f"| {label} | {state} | " + " | ".join("—" if v is None else str(v) for v in values) + " |")
    reported = proof["reported_only"]
    shots = reported["screenshots"]

    def show(value: Any) -> str:
        return "unmeasured" if value is None else str(value)

    lines += ["", "Reported only",
              f"- Moving frames waiting for detail: {show(reported['moving_frames_waiting_for_detail'])}. "
              f"Total time (µs): {show(reported['waiting_for_detail_total_usec'])}. "
              f"Longest run (µs): {show(reported['waiting_for_detail_longest_run_usec'])}.",
              f"- Screenshot files ({shots['status']}): moving {show(shots['moving'])}, "
              f"checkpoints {show(shots['checkpoints'])}. Image content was not evaluated."]
    return "\n".join(lines)


def write(out: Path, tier: str, meta: Optional[Dict[str, str]] = None) -> Path:
    steps = {name: _load(out / "steps" / f"{name}.json") for name in ("cache_check", "contention")}
    proof = build(_load(out / "probe" / "summary.json"), _load(out / "build_info.json"), steps, tier,
                  _load(out / "verdict.json"), _load(out / "controls" / fc.CONTROLS_FILE), meta,
                  screenshot_dir=out / "probe" / tier / "screenshots")
    path = out / OPEN_WORLD_PROOF_FILE
    path.write_text(json.dumps(proof, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return path
