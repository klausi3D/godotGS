#!/usr/bin/env python3
"""The release gate's open-world proof from one HLOD fly-through (decision N12).

`dispatch_lane.py summarize --mode hlod` writes it beside `verdict.json`. It holds measured values
only and no verdict of its own: `tests/ci/check_renderer_release_gates.py` compares them with the
limits in `docs/reference/renderer_release_gate_manifest.json`. A value the run did not measure is
null, which the gate refuses.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any, Callable, Dict, Optional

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
    except (KeyError, IndexError, TypeError, ValueError, ZeroDivisionError):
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


def build(summary: dict, build_info: dict, steps: Dict[str, dict], tier: str, meta: Optional[Dict[str, str]] = None) -> dict:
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
            "world_verified": _value(lambda: world["source_identity"]["verified"]) is True
                              and _value(lambda: steps["cache_check"]["status"]) == "OK",
            "run_complete": summary.get("status") == "OK" and _value(lambda: world["process"]["timed_out"]) is False,
            "no_foreign_gpu_load": _value(lambda: steps["contention"]["status"]) == "OK",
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
                lambda c: not (c["evidence_verdict"] == "VALID" and c["settled"] is True and c["hlod_desired_nodes"] == 0
                               and c["hlod_cut_residency_missed"] == [])),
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
    proof = build(_load(out / "probe" / "summary.json"), _load(out / "build_info.json"), steps, tier, meta)
    path = out / OPEN_WORLD_PROOF_FILE
    path.write_text(json.dumps(proof, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return path
