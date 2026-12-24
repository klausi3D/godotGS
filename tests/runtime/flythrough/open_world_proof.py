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
from pathlib import Path
from typing import Any, Callable, Dict, Optional

import flythrough_controls as fc
import flythrough_verdict as fv

OPEN_WORLD_PROOF_FILE = "open_world_proof.json"
SCHEMA = "godotgs-open-world-proof-hlod/1"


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


def _drops(record: dict) -> int:
    """Dropped-record intervals at the checkpoints; a window without a readback is not a zero."""
    if record["status"] != "OK" or record["readback_samples"] <= 0:
        raise KeyError("overlap_drops_checkpoints")
    return record["drop_events"]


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
          meta: Optional[Dict[str, str]] = None) -> dict:
    world = _value(lambda: summary["worlds"][tier]) or {}
    passes = _value(lambda: world["flythrough"]["passes"]) or []
    checkpoints = [c for p in passes for c in p.get("checkpoints") or []]
    diagnostics = _value(lambda: world["hlod"]["diagnostics"]) or {}

    def per_pass(read: Callable[[dict], Any], combine: Callable[[list], Any]) -> Any:
        return _value(lambda: combine([read(p) for p in passes])) if passes else None

    def over_checkpoints(count: Callable[[dict], bool]) -> Any:
        return _value(lambda: sum(1 for c in checkpoints if count(c))) if checkpoints else None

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
            "overlap_drops_at_checkpoints": per_pass(lambda p: _drops(p["overlap_drops_checkpoints"]), sum),
            "vram_share_of_limit": owned,
            "exit_code": _value(lambda: world["process"]["exit_code"]),
        },
        "reported_only": {
            "moving_frames_waiting_for_detail": per_pass(
                lambda p: _ok(p["hlod_coverage"])["waiting_for_detail"]["frames_gt0"], sum),
        },
    }


def write(out: Path, tier: str, meta: Optional[Dict[str, str]] = None) -> Path:
    steps = {name: _load(out / "steps" / f"{name}.json") for name in ("cache_check", "contention")}
    proof = build(_load(out / "probe" / "summary.json"), _load(out / "build_info.json"), steps, tier,
                  _load(out / "verdict.json"), _load(out / "controls" / fc.CONTROLS_FILE), meta)
    path = out / OPEN_WORLD_PROOF_FILE
    path.write_text(json.dumps(proof, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return path
