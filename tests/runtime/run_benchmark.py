#!/usr/bin/env python3
"""
Run the GodotGS benchmark lane suite with profile-aware durations and aggregation.

This runner executes benchmark scenes one-by-one, collects each lane JSON report,
and writes a suite-level report + markdown summary.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import random
import re
import struct
import subprocess
import sys
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

from fixture_provenance import (
    VARIANT_CPP_RICH,
    VARIANT_PYTHON_FALLBACK,
    recorded_variant as recorded_fixture_variant,
)
from benchmark_asset_manifest import (
    BenchmarkAssetManifest,
    resolve_benchmark_asset_manifest_path,
    resolve_lane_asset_policy,
    load_benchmark_asset_manifest,
    validate_manifest_lane_policies,
)


@dataclass(frozen=True)
class LaneDefinition:
    lane_id: str
    scene: str
    description: str
    durations: dict[str, float]
    weights: dict[str, float]


LANES: list[LaneDefinition] = [
    LaneDefinition(
        lane_id="static_baseline",
        scene="res://scenes/benchmark_suite/lane_static_baseline.tscn",
        description="Low-noise raster baseline",
        durations={"quick": 10.0, "performance": 20.0, "showcase": 25.0},
        weights={"quick": 12.0, "performance": 10.0, "showcase": 8.0},
    ),
    LaneDefinition(
        lane_id="streaming_corridor",
        scene="res://scenes/benchmark_suite/lane_streaming_corridor.tscn",
        description="Corridor churn smoke support",
        durations={"quick": 12.0, "performance": 40.0, "showcase": 50.0},
        weights={"quick": 12.0, "performance": 12.0, "showcase": 12.0},
    ),
    LaneDefinition(
        lane_id="open_world_corridor_proof",
        scene="res://scenes/benchmark_suite/lane_open_world_corridor_proof.tscn",
        description="Dedicated world-consuming 20M corridor proof surface",
        durations={"performance": 40.0},
        weights={"performance": 0.0},
    ),
    LaneDefinition(
        lane_id="city_flyover",
        scene="res://scenes/benchmark_suite/lane_city_flyover.tscn",
        description="Boundary-crossing smoke support",
        durations={"quick": 12.0, "performance": 35.0, "showcase": 50.0},
        weights={"quick": 10.0, "performance": 10.0, "showcase": 12.0},
    ),
    LaneDefinition(
        lane_id="instance_storm",
        scene="res://scenes/benchmark_suite/lane_instance_storm.tscn",
        description="Many-instance submission pressure",
        durations={"quick": 12.0, "performance": 35.0, "showcase": 45.0},
        weights={"quick": 10.0, "performance": 10.0, "showcase": 10.0},
    ),
    LaneDefinition(
        lane_id="dense_resident_2m",
        scene="res://scenes/benchmark_suite/lane_dense_resident_2m.tscn",
        description="Published baseline: dense resident path (~4.9M visible splats) for sort/raster timing",
        durations={"performance": 25.0, "everything": 25.0},
        # #790: this lane carries evidence_role=published_baseline in the asset
        # manifest, so a zero weight would let the published headline be decided
        # by lanes nobody ships. Weighted at parity with the other performance
        # lanes; the aggregate drops because the workload is real, not because
        # the weighting was tuned.
        weights={"performance": 10.0, "everything": 10.0},
    ),
    LaneDefinition(
        lane_id="sort32_coplanar_alpha",
        scene="res://scenes/benchmark_suite/lane_sort32_coplanar_alpha.tscn",
        description="32-bit key coplanar/high-overlap alpha ordering stress",
        durations={"sort32": 10.0},
        weights={"sort32": 1.0, "quick": 0.0, "performance": 0.0, "everything": 0.0},
    ),
    LaneDefinition(
        lane_id="sort32_near_camera_large",
        scene="res://scenes/benchmark_suite/lane_sort32_near_camera_large.tscn",
        description="32-bit key near-camera large-splat overlap stress",
        durations={"sort32": 10.0},
        weights={"sort32": 1.0, "quick": 0.0, "performance": 0.0, "everything": 0.0},
    ),
    LaneDefinition(
        lane_id="sort32_depth_range",
        scene="res://scenes/benchmark_suite/lane_sort32_depth_range.tscn",
        description="32-bit key large depth-range quantization stress",
        durations={"sort32": 10.0},
        weights={"sort32": 1.0, "quick": 0.0, "performance": 0.0, "everything": 0.0},
    ),
    LaneDefinition(
        lane_id="sort32_tile_bit_pressure",
        scene="res://scenes/benchmark_suite/lane_sort32_tile_bit_pressure.tscn",
        description="32-bit key lane with deliberately tight tile-bit budget",
        durations={"sort32": 10.0},
        weights={"sort32": 1.0, "quick": 0.0, "performance": 0.0, "everything": 0.0},
    ),
    LaneDefinition(
        lane_id="lighting_stress",
        scene="res://scenes/benchmark_suite/lane_lighting_stress.tscn",
        description="Animated light and shading stress",
        durations={"quick": 12.0, "performance": 35.0, "showcase": 50.0},
        weights={"quick": 10.0, "performance": 10.0, "showcase": 12.0},
    ),
    LaneDefinition(
        lane_id="animation_arena",
        scene="res://scenes/benchmark_suite/lane_animation_arena.tscn",
        description="Wind + effectors + transform updates",
        durations={"quick": 12.0, "performance": 35.0, "showcase": 45.0},
        weights={"quick": 10.0, "performance": 10.0, "showcase": 10.0},
    ),
    LaneDefinition(
        lane_id="lod_torture",
        scene="res://scenes/benchmark_suite/lane_lod_torture.tscn",
        description="Near/far pulsing LOD churn",
        durations={"quick": 12.0, "performance": 35.0, "showcase": 40.0},
        weights={"quick": 10.0, "performance": 12.0, "showcase": 10.0},
    ),
    LaneDefinition(
        lane_id="integrity_sentinel",
        scene="res://scenes/benchmark_suite/lane_integrity_sentinel.tscn",
        description="Deterministic view sweeps for artifact detection",
        durations={"quick": 10.0, "performance": 25.0, "showcase": 35.0},
        weights={"quick": 8.0, "performance": 8.0, "showcase": 8.0},
    ),
    LaneDefinition(
        lane_id="long_soak",
        scene="res://scenes/benchmark_suite/lane_long_soak.tscn",
        description="City-roam soak smoke support",
        durations={"quick": 20.0, "performance": 120.0, "showcase": 150.0},
        weights={"quick": 3.0, "performance": 8.0, "showcase": 8.0},
    ),
    LaneDefinition(
        lane_id="unified_composite",
        scene="res://scenes/benchmark_unified.tscn",
        description="Integrated composite smoke support",
        durations={"quick": 45.0, "performance": 180.0, "showcase": 240.0},
        weights={"quick": 15.0, "performance": 20.0, "showcase": 10.0},
    ),
    LaneDefinition(
        lane_id="parity_fidelity",
        scene="res://scenes/benchmark_suite/lane_parity_fidelity.tscn",
        description="Parity-fidelity locked lane (minimal quality throttling)",
        durations={"quick": 12.0, "performance": 35.0, "showcase": 45.0, "parity": 35.0},
        weights={"quick": 8.0, "performance": 12.0, "showcase": 12.0, "parity": 20.0},
    ),
    LaneDefinition(
        lane_id="small_baseline",
        scene="res://scenes/benchmark_small_baseline.tscn",
        description="Small baseline benchmark lane",
        durations={"quick": 12.0, "performance": 20.0, "everything": 20.0},
        weights={"quick": 5.0, "performance": 5.0, "everything": 5.0},
    ),
    LaneDefinition(
        lane_id="synthetic_sphere",
        scene="res://scenes/synthetic_sphere.tscn",
        description="Synthetic sphere lane",
        durations={"quick": 12.0, "performance": 20.0, "everything": 18.0, "synthetic-only": 15.0},
        weights={"quick": 2.0, "performance": 2.0, "everything": 2.0, "synthetic-only": 8.0},
    ),
    LaneDefinition(
        lane_id="synthetic_cube",
        scene="res://scenes/synthetic_cube.tscn",
        description="Synthetic cube lane",
        durations={"quick": 12.0, "performance": 20.0, "everything": 18.0, "synthetic-only": 15.0},
        weights={"quick": 2.0, "performance": 2.0, "everything": 2.0, "synthetic-only": 8.0},
    ),
    LaneDefinition(
        lane_id="synthetic_plane",
        scene="res://scenes/synthetic_plane.tscn",
        description="Synthetic plane lane",
        durations={"quick": 12.0, "performance": 20.0, "everything": 18.0, "synthetic-only": 15.0},
        weights={"quick": 2.0, "performance": 2.0, "everything": 2.0, "synthetic-only": 8.0},
    ),
    LaneDefinition(
        lane_id="synthetic_torus",
        scene="res://scenes/synthetic_torus.tscn",
        description="Synthetic torus lane",
        durations={"quick": 12.0, "performance": 20.0, "everything": 18.0, "synthetic-only": 15.0},
        weights={"quick": 2.0, "performance": 2.0, "everything": 2.0, "synthetic-only": 8.0},
    ),
    LaneDefinition(
        lane_id="synthetic_spiral",
        scene="res://scenes/synthetic_spiral.tscn",
        description="Synthetic spiral lane",
        durations={"quick": 12.0, "performance": 20.0, "everything": 18.0, "synthetic-only": 15.0},
        weights={"quick": 2.0, "performance": 2.0, "everything": 2.0, "synthetic-only": 8.0},
    ),
    LaneDefinition(
        lane_id="synthetic_mandelbulb",
        scene="res://scenes/synthetic_mandelbulb.tscn",
        description="Synthetic mandelbulb lane",
        durations={"quick": 15.0, "performance": 30.0, "everything": 25.0, "synthetic-only": 25.0},
        weights={"quick": 2.0, "performance": 2.0, "everything": 2.0, "synthetic-only": 10.0},
    ),
    LaneDefinition(
        lane_id="synthetic_cloud",
        scene="res://scenes/synthetic_cloud.tscn",
        description="Synthetic cloud lane",
        durations={"quick": 15.0, "performance": 30.0, "everything": 25.0, "synthetic-only": 25.0},
        weights={"quick": 2.0, "performance": 2.0, "everything": 2.0, "synthetic-only": 10.0},
    ),
    LaneDefinition(
        lane_id="synthetic_flower_field",
        scene="res://scenes/synthetic_flower_field.tscn",
        description="Synthetic flower-field lane",
        durations={"quick": 15.0, "performance": 30.0, "everything": 25.0, "synthetic-only": 25.0},
        weights={"quick": 2.0, "performance": 2.0, "everything": 2.0, "synthetic-only": 10.0},
    ),
    LaneDefinition(
        lane_id="instance_pipeline_ab_serial",
        scene="res://scenes/benchmark_suite/lane_instance_pipeline_ab.tscn",
        description="A/B serial lane",
        durations={"quick": 20.0, "performance": 35.0, "everything": 35.0, "ab-only": 35.0},
        weights={"quick": 4.0, "performance": 6.0, "everything": 6.0, "ab-only": 10.0},
    ),
    LaneDefinition(
        lane_id="instance_pipeline_ab_single_pass",
        scene="res://scenes/benchmark_suite/lane_instance_pipeline_ab.tscn",
        description="A/B single-pass lane",
        durations={"quick": 20.0, "performance": 35.0, "everything": 35.0, "ab-only": 35.0},
        weights={"quick": 4.0, "performance": 6.0, "everything": 6.0, "ab-only": 10.0},
    ),
    # ── Steam Deck / handheld lanes ───────────────────────────────────────
    # These run against the test_project_deck project (800p, steam_deck tier,
    # resident route policy).  Use --project-path to point at the Deck project.
    LaneDefinition(
        lane_id="deck_static_baseline",
        scene="res://scenes/deck_static_baseline.tscn",
        description="Deck 800p resident-path baseline",
        durations={"steam-deck": 15.0},
        weights={"steam-deck": 15.0},
    ),
]

LANE_INDEX_BY_ID = {lane.lane_id: idx for idx, lane in enumerate(LANES)}
PROFILE_DEFAULT_LANE_IDS: dict[str, tuple[str, ...]] = {
    "everything": tuple(
        lane_id
        for lane_id in (
            "static_baseline",
            "dense_resident_2m",
            "streaming_corridor",
            "city_flyover",
            "instance_storm",
            "lighting_stress",
            "animation_arena",
            "lod_torture",
            "integrity_sentinel",
            "long_soak",
            "parity_fidelity",
            "unified_composite",
            "small_baseline",
            "synthetic_sphere",
            "synthetic_cube",
            "synthetic_plane",
            "synthetic_torus",
            "synthetic_spiral",
            "synthetic_mandelbulb",
            "synthetic_cloud",
            "synthetic_flower_field",
        )
    ),
    "quick": (
        "static_baseline",
        "streaming_corridor",
        "integrity_sentinel",
        "unified_composite",
        "small_baseline",
        "synthetic_sphere",
    ),
    "performance": (
        # dense_resident_2m is the published baseline (#790). It must be a
        # member of the profile that produces the published numbers, or the
        # headline is decided by whatever lanes happen to be enrolled.
        "static_baseline",
        "dense_resident_2m",
        "streaming_corridor",
        "city_flyover",
        "instance_storm",
        "lighting_stress",
        "animation_arena",
        "lod_torture",
        "integrity_sentinel",
        "long_soak",
        "parity_fidelity",
        "unified_composite",
        "small_baseline",
    ),
    "synthetic-only": (
        "synthetic_sphere",
        "synthetic_cube",
        "synthetic_plane",
        "synthetic_torus",
        "synthetic_spiral",
        "synthetic_mandelbulb",
        "synthetic_cloud",
        "synthetic_flower_field",
    ),
    "ab-only": (
        "instance_pipeline_ab_serial",
        "instance_pipeline_ab_single_pass",
    ),
    "sort32": (
        "sort32_coplanar_alpha",
        "sort32_near_camera_large",
        "sort32_depth_range",
        "sort32_tile_bit_pressure",
    ),
    "steam-deck": (
        "deck_static_baseline",
    ),
}
LANE_TIMEOUT_MIN_SECONDS = 90
LANE_TIMEOUT_GRACE_SECONDS = 45
LANE_TIMEOUT_SCALE = 3.0
PERF_FORBIDDEN_SORT_ROUTE_TOKENS: tuple[str, ...] = ("CPU_FALLBACK",)
PROFILE_WARMUP_SECONDS: dict[str, float] = {
    "quick": 2.0,
    "performance": 5.0,
    "everything": 5.0,
    "synthetic-only": 2.0,
    "ab-only": 5.0,
    "sort32": 2.0,
    "showcase": 8.0,
    "parity": 5.0,
    "steam-deck": 3.0,
}
DEFAULT_CAPTURE_LANES: tuple[str, ...] = ("integrity_sentinel", "parity_fidelity")
TEXT_DEPENDENCY_SUFFIXES: tuple[str, ...] = (".tscn", ".gd", ".tres", ".tscn")
RES_PATH_PATTERN = re.compile(r"res://[^\s\"'\]\)]+")
ORCHESTRATOR_SCENE = "res://scenes/benchmark_orchestrator.tscn"
LARGE_WORLD_PROOF_CONTRACT_VERSION = "phase4c1_large_world_v1"
LARGE_WORLD_PROOF_METRIC_LABELS: dict[str, str] = {
    "first_visible_ms": "first_visible_ms",
    "residency_ratio": "residency_ratio",
    "frame_p95_ms": "frame_p95_ms",
    "frame_p95_to_avg_ratio": "frame_p95_to_avg_ratio",
    "queue_pressure_frames": "queue_pressure_frames",
    "no_progress_frames": "no_progress_frames",
    "scan_starved_frames": "scan_starved_frames",
    "vram_cap_hit_frames": "vram_cap_hit_frames",
    "chunk_loads_per_frame_p95": "chunk_loads_per_frame.p95",
    "chunk_evictions_per_frame_p95": "chunk_evictions_per_frame.p95",
    "loaded_chunks": "loaded_chunks",
    "atlas_published_chunks": "atlas_published_chunks",
}
LARGE_WORLD_PROOF_CONTRACTS: dict[str, dict[str, Any]] = {
    "open_world_corridor_proof": {
        "proof_role": "corridor_return",
        "proof_name": "Corridor return",
        "failure_intent": (
            "Fail when the dedicated large-world corridor lane never re-establishes visible streamed output "
            "with stable residency and forward progress."
        ),
        "correctness_thresholds": [
            {"metric": "first_visible_ms", "op": "<=", "value": 3500.0},
            {"metric": "residency_ratio", "op": ">=", "value": 0.70},
            {"metric": "queue_pressure_frames", "op": "<=", "value": 32},
            {"metric": "no_progress_frames", "op": "<=", "value": 6},
            {"metric": "scan_starved_frames", "op": "<=", "value": 6},
            {"metric": "vram_cap_hit_frames", "op": "<=", "value": 0},
        ],
        "soft_budget_thresholds": [
            {"metric": "frame_p95_ms", "op": "<=", "value": 95.0},
            {"metric": "frame_p95_to_avg_ratio", "op": "<=", "value": 2.25},
            {"metric": "chunk_loads_per_frame_p95", "op": "<=", "value": 10.0},
            {"metric": "chunk_evictions_per_frame_p95", "op": "<=", "value": 4.0},
        ],
    },
    # city_flyover and long_soak are smoke-support lanes that do not use chunked
    # world contracts yet.  Their proof contracts will be added once the lanes
    # are promoted to real chunked evidence surfaces (see benchmark-suite.md).
}



def _validate_large_world_proof_contract_definitions() -> None:
    known_lanes = {lane.lane_id for lane in LANES}
    known_metrics = set(LARGE_WORLD_PROOF_METRIC_LABELS)
    allowed_ops = {"<=", ">="}
    errors: list[str] = []
    for lane_id, contract in LARGE_WORLD_PROOF_CONTRACTS.items():
        if lane_id not in known_lanes:
            errors.append(f"{lane_id}: lane is not defined in LANES")
        seen_metrics: set[str] = set()
        for rule_group in ("correctness_thresholds", "soft_budget_thresholds"):
            rules = contract.get(rule_group)
            if not isinstance(rules, list) or not rules:
                errors.append(f"{lane_id}: {rule_group} must be a non-empty list")
                continue
            for idx, rule in enumerate(rules):
                if not isinstance(rule, dict):
                    errors.append(f"{lane_id}: {rule_group}[{idx}] must be an object")
                    continue
                metric = str(rule.get("metric", "")).strip()
                op = str(rule.get("op", "")).strip()
                value = rule.get("value")
                if metric not in known_metrics:
                    errors.append(f"{lane_id}: {rule_group}[{idx}] uses unknown metric '{metric}'")
                if op not in allowed_ops:
                    errors.append(f"{lane_id}: {rule_group}[{idx}] uses unsupported operator '{op}'")
                if not isinstance(value, (int, float)) or not math.isfinite(float(value)):
                    errors.append(f"{lane_id}: {rule_group}[{idx}] has non-finite threshold {value!r}")
                if metric in seen_metrics:
                    errors.append(f"{lane_id}: metric '{metric}' is defined more than once")
                seen_metrics.add(metric)
    if errors:
        raise ValueError("invalid large-world proof contract:\n- " + "\n- ".join(errors))


def _extract_large_world_proof_metrics(report: dict[str, Any]) -> dict[str, Any]:
    proof_metrics = report.get("proof_metrics")
    metrics: dict[str, Any] = dict(proof_metrics) if isinstance(proof_metrics, dict) else {}
    proof_window = metrics.get("proof_window")
    proof_summary: dict[str, Any] | None = None
    if proof_window == "steady_overall":
        steady = report.get("steady_overall")
        if isinstance(steady, dict) and int(steady.get("sample_count", 0)) > 0:
            proof_summary = steady
    if proof_summary is None:
        overall = report.get("overall")
        if isinstance(overall, dict):
            proof_summary = overall
            if not proof_window:
                metrics["proof_window"] = "overall"
    # An empty summary is not a measurement: BenchmarkMetricsUtil.summarize_samples
    # (benchmark_metrics.gd) writes p95/avg 0.0 when there are no samples, and a 0.0
    # p95 would satisfy every `<=` frame-time budget for a run that timed nothing.
    if isinstance(proof_summary, dict) and int(_metric_as_float(proof_summary.get("sample_count")) or 0) > 0:
        avg_frame_ms = _metric_as_float(proof_summary.get("avg_frame_ms"))
        p95_frame_ms = _metric_as_float(proof_summary.get("p95_frame_ms"))
        if _metric_as_float(metrics.get("frame_p95_ms")) is None:
            metrics["frame_p95_ms"] = p95_frame_ms
        if _metric_as_float(metrics.get("frame_p95_to_avg_ratio")) is None and avg_frame_ms is not None and p95_frame_ms is not None:
            metrics["frame_p95_to_avg_ratio"] = p95_frame_ms / max(0.001, avg_frame_ms)
    # queue_pressure_frames and vram_cap_hit_frames are NOT back-filled from the
    # renderer's streaming_queue_pressure_frames / streaming_vram_cap_hit_frames any
    # more. The producer emits null for them exactly when it could not measure them,
    # and the renderer writes a hard-coded 0 for both when there is no streaming state
    # (render_diagnostics_orchestrator.cpp, the no-streaming branch) -- a structural
    # zero that satisfied `queue_pressure_frames <= 32` and `vram_cap_hit_frames <= 0`
    # for a run that streamed nothing (Codex review on #1046). Null stays missing.
    return metrics


def _proof_metric_observed_value(metric_name: str, metrics: dict[str, Any]) -> float | None:
    """The metric as a finite NON-NEGATIVE number, else None (missing telemetry).

    Every metric in LARGE_WORLD_PROOF_METRIC_LABELS is a time, ratio or count, so a
    negative value cannot be a measurement; it is a producer sentinel. The one that
    shipped: benchmark_suite_lane.gd initialises first_visible_ms to -1.0 and emits it
    unchanged when nothing ever became visible, and -1.0 <= 3500 passed the corridor
    contract for a run that rendered nothing (Codex review on #1046).
    """
    observed = _metric_as_float(metrics.get(metric_name))
    if observed is None or observed < 0.0:
        return None
    return observed


def _proof_metric_passes(observed: float, op: str, threshold: float) -> bool:
    if op == "<=":
        return observed <= threshold
    if op == ">=":
        return observed >= threshold
    raise ValueError(f"Unsupported proof operator: {op}")


def _format_proof_issue(rule: dict[str, Any], observed: float) -> str:
    metric_name = LARGE_WORLD_PROOF_METRIC_LABELS.get(str(rule["metric"]), str(rule["metric"]))
    threshold = float(rule["value"])
    op = str(rule["op"])
    if metric_name.endswith("_ratio"):
        return f"{metric_name}={observed:.3f} {op} {threshold:.3f}"
    if metric_name.endswith("_ms"):
        return f"{metric_name}={observed:.1f} {op} {threshold:.1f}"
    if observed.is_integer() and float(threshold).is_integer():
        return f"{metric_name}={int(observed)} {op} {int(threshold)}"
    return f"{metric_name}={observed:.2f} {op} {threshold:.2f}"


def _lane_declares_proof_evidence(evidence_role: Any) -> bool:
    """Does this lane's manifest evidence_role claim to be streaming proof evidence?

    Derived from the role string rather than a hand-kept lane list, so a new
    ``proof_*`` lane is covered the day it is added (evidence-integrity practice 5:
    derive coverage, enumerate only policy).

    Against ``tests/fixtures/benchmark_asset_manifest.json`` today this selects three roles:

    * ``proof_corridor_return_bootstrap`` (``open_world_corridor_proof``)
    * ``proof_support_city_roam_soak_smoke`` (``long_soak``)
    * ``proof_support_integrated_composite_smoke`` (``unified_composite``)

    None of them is in ``candidate_required_lanes``, so the candidate gate never
    reads their ``proof_status``; they are selected anyway because the claim they make
    about themselves is the same one, and a role that says "proof" should not be able to
    also say "not applicable" just because no gate is currently looking.
    ``streaming_corridor`` and ``city_flyover`` are candidate-required and stream nothing.
    They gave up their proof role with decision N12: the Tier A fly-through proves streaming.

    It deliberately does not select ``low_noise_smoke_reference`` or
    ``published_baseline`` -- those lanes make no streaming claim, so "not applicable" is
    the truth for them.
    """
    return str(evidence_role or "").startswith("proof")


def _streaming_evidence_fail_closed(result: dict[str, Any], evidence_role: Any) -> None:
    """Stop a lane that streamed nothing from reporting passing streaming evidence.

    Two fields the candidate gate requires non-null are, on a lane that streams nothing,
    non-null *structural constants* rather than measurements:

    * ``queue_pressure`` -- ``render_diagnostics_orchestrator.cpp:615-625`` writes
      ``streaming_queue_pressure_frames = 0`` in the branch taken when there is no
      streaming state at all. A resident-only lane's zero is indistinguishable from a
      streaming run that had no pressure.
    * ``proof_status`` -- ``_evaluate_large_world_proof_contract`` returns
      ``"not_applicable"`` for any lane with no contract, and only
      ``open_world_corridor_proof`` has one. A lane whose manifest ``evidence_role``
      claims it is proof evidence must not also claim the question does not apply to it.

    Both are resolved against the availability flag the *producer* already computes --
    ``proof_metrics.streaming_state_telemetry_available``, set by
    ``benchmark_suite_lane.gd`` from whether a streaming state dictionary was present --
    rather than by guessing at the reader whether a zero is real. Unmeasured means
    ``None``, which the gate's ``required_fields_non_null`` check then rejects, exactly
    as it already does for ``route_uid`` and ``stage_statuses`` (#351 E3).

    Note this also introduces ``queue_pressure`` as an emitted key. The manifest has
    always required it; the harness only ever emitted ``streaming_queue_pressure_frames``,
    so no real benchmark row has ever carried the field the gate asks for.
    """
    report = result.get("report")
    proof_metrics = report.get("proof_metrics") if isinstance(report, dict) else None
    if not isinstance(proof_metrics, dict):
        proof_metrics = {}

    measured = proof_metrics.get("streaming_state_telemetry_available") is True
    result["streaming_telemetry_measured"] = measured
    declares_proof = _lane_declares_proof_evidence(evidence_role)
    frames = proof_metrics.get("queue_pressure_frames")

    if not declares_proof:
        # Every candidate-required lane is of this kind: they are lanes that make no streaming claim and never will. The
        # manifest requires queue_pressure non-null on EVERY required lane, so nulling it
        # here would make the gate permanently unsatisfiable rather than strict. They get
        # an explicit, honest, non-null record instead -- the same treatment proof_status
        # already gives them.
        result["queue_pressure"] = {
            "frames": None,
            "candidate_frames": None,
            "active": None,
            "source": "not_applicable",
        }
        result["queue_pressure_reason"] = (
            f"lane declares evidence_role={evidence_role!r}, which makes no streaming "
            "claim, so queue pressure is not applicable rather than unmeasured"
        )
    elif measured and frames is not None:
        result["queue_pressure"] = {
            "frames": frames,
            "candidate_frames": proof_metrics.get("queue_pressure_candidate_frames"),
            "active": result.get("streaming_queue_pressure_active"),
            "source": "streaming_state",
        }
        result["queue_pressure_reason"] = None
    elif measured:
        # The availability flag alone is not the measurement. A lane can report streaming
        # state and still carry no pressure figure, and an object with a null `frames`
        # would satisfy the gate's non-null check on the OUTER field while containing
        # nothing.
        result["queue_pressure"] = None
        result["queue_pressure_reason"] = (
            "streaming state was present but no queue_pressure_frames value was "
            "captured, so there is no pressure measurement to report"
        )
    else:
        # NOT "0". A lane with no streaming system has not measured zero pressure --
        # it has measured nothing, and the gate must be able to tell the difference.
        result["queue_pressure"] = None
        result["queue_pressure_reason"] = (
            "no streaming state was present in this lane's renderer telemetry, so "
            "queue pressure was never measured; the 0 reported by "
            "streaming_queue_pressure_frames is the no-streaming default, not a measurement"
        )

    if declares_proof and result.get("proof_status") == "not_applicable":
        result["proof_status"] = None
        # Deliberately NOT proof_valid = False. proof_valid feeds lane_valid (:2547) and
        # therefore run_benchmark's exit code, so failing it here would turn every
        # scheduled and quick-profile run red for streaming_corridor, city_flyover,
        # long_soak and unified_composite -- lanes that ran perfectly well and simply
        # have no proof contract. The thing that must fail is the CANDIDATE GATE's
        # required_fields_non_null check, and a null proof_status already does that.
        # Failing the benchmark harness instead would be a different, wrong lever.
        result["proof_status_reason"] = (
            f"lane declares evidence_role={evidence_role!r}, which claims streaming proof "
            "evidence, but no large-world proof contract evaluates it; 'not_applicable' "
            "would let a lane that proves nothing satisfy the candidate gate's "
            "proof_status requirement"
        )
    else:
        result.setdefault("proof_status_reason", None)


def _evaluate_large_world_proof_contract(lane_id: str, report: dict[str, Any] | None) -> dict[str, Any]:
    contract = LARGE_WORLD_PROOF_CONTRACTS.get(lane_id)
    if contract is None:
        return {
            "proof_required": False,
            "proof_contract_version": LARGE_WORLD_PROOF_CONTRACT_VERSION,
            "proof_contract": None,
            "proof_metrics": None,
            "proof_status": "not_applicable",
            "proof_valid": True,
            "proof_failures": [],
            "proof_warnings": [],
            "proof_missing_telemetry": [],
        }
    proof_contract = {
        "version": LARGE_WORLD_PROOF_CONTRACT_VERSION,
        "proof_role": contract["proof_role"],
        "proof_name": contract["proof_name"],
        "failure_intent": contract["failure_intent"],
        "correctness_thresholds": contract["correctness_thresholds"],
        "soft_budget_thresholds": contract["soft_budget_thresholds"],
    }
    if not isinstance(report, dict):
        return {
            "proof_required": True,
            "proof_contract_version": LARGE_WORLD_PROOF_CONTRACT_VERSION,
            "proof_contract": proof_contract,
            "proof_metrics": None,
            "proof_status": "report_unavailable",
            "proof_valid": False,
            "proof_failures": [],
            "proof_warnings": [],
            "proof_missing_telemetry": [
                {"metric": "report", "message": "lane JSON report unavailable; proof contract could not be audited"}
            ],
        }

    metrics = _extract_large_world_proof_metrics(report)
    proof_failures: list[dict[str, Any]] = []
    proof_warnings: list[dict[str, Any]] = []
    proof_missing_telemetry: list[dict[str, Any]] = []
    for severity, rule_group, sink in (
        ("correctness", "correctness_thresholds", proof_failures),
        ("soft_budget", "soft_budget_thresholds", proof_warnings),
    ):
        for rule in contract[rule_group]:
            observed = _proof_metric_observed_value(str(rule["metric"]), metrics)
            if observed is None:
                proof_missing_telemetry.append(
                    {
                        "metric": rule["metric"],
                        "severity": severity,
                        "message": f"missing telemetry for {LARGE_WORLD_PROOF_METRIC_LABELS[rule['metric']]}",
                    }
                )
                continue
            if _proof_metric_passes(observed, str(rule["op"]), float(rule["value"])):
                continue
            sink.append(
                {
                    "metric": rule["metric"],
                    "severity": severity,
                    "operator": rule["op"],
                    "threshold": float(rule["value"]),
                    "observed": observed,
                    "message": _format_proof_issue(rule, observed),
                }
            )

    proof_status = "pass"
    if proof_failures:
        proof_status = "fail"
    elif proof_missing_telemetry:
        proof_status = "missing_telemetry"
    elif proof_warnings:
        proof_status = "warn"
    return {
        "proof_required": True,
        "proof_contract_version": LARGE_WORLD_PROOF_CONTRACT_VERSION,
        "proof_contract": proof_contract,
        "proof_metrics": metrics,
        "proof_status": proof_status,
        "proof_valid": proof_status not in {"fail", "missing_telemetry", "report_unavailable"},
        "proof_failures": proof_failures,
        "proof_warnings": proof_warnings,
        "proof_missing_telemetry": proof_missing_telemetry,
    }


def _proof_issue_summary(issues: list[dict[str, Any]]) -> str:
    if not issues:
        return "none"
    return "; ".join(str(issue.get("message", "")) for issue in issues)


def _repo_root() -> Path:
    return Path(__file__).resolve().parents[2]


def _default_godot_binary(repo_root: Path) -> Path:
    legacy_path = repo_root / "bin" / "godot.linuxbsd.editor.dev.x86_64"
    split_path = repo_root / "godot-source" / "bin" / "godot.linuxbsd.editor.dev.x86_64"
    if legacy_path.exists():
        return legacy_path
    return split_path


def _default_project_path(repo_root: Path) -> Path:
    return repo_root / "tests" / "examples" / "godot" / "test_project"


def _now_stamp() -> str:
    return datetime.now().strftime("%Y%m%d_%H%M%S")


def _lane_timeout_seconds(
    lane_duration: float,
    *,
    timeout_scale: float | None = None,
    timeout_grace: int | None = None,
) -> int:
    scale = timeout_scale if timeout_scale is not None else LANE_TIMEOUT_SCALE
    grace = timeout_grace if timeout_grace is not None else LANE_TIMEOUT_GRACE_SECONDS
    scaled = int(math.ceil(lane_duration * scale))
    return max(LANE_TIMEOUT_MIN_SECONDS, scaled + grace)


def _lane_warmup_seconds(profile: str, lane_duration: float) -> float:
    baseline = float(PROFILE_WARMUP_SECONDS.get(profile, 3.0))
    return max(0.0, min(baseline, max(0.0, lane_duration - 1.0)))


def _coerce_subprocess_text(value: Any) -> str:
    if value is None:
        return ""
    if isinstance(value, bytes):
        return value.decode("utf-8", errors="replace")
    return str(value)


def _report_renderer_metric(report: dict[str, Any], key: str, default: Any = None) -> Any:
    telemetry = report.get("renderer_telemetry")
    if isinstance(telemetry, dict) and key in telemetry:
        return telemetry.get(key, default)
    overall = report.get("overall")
    if isinstance(overall, dict):
        return overall.get(key, default)
    return default


def _telemetry_value_present(value: Any) -> bool:
    """A captured telemetry field counts as present only when it is non-null and not an
    empty/whitespace string. Producers default a missing renderer field to "" (e.g.
    benchmark_suite_lane.gd's overall block writes "" for an absent route_uid or stage
    status), which is not None and would otherwise satisfy the fail-closed roll-up's null
    check and mask absent telemetry. A real frame publishes a concrete token (a route UID,
    or a "success"/"skipped"/"failed"/"unknown" stage status)."""
    if value is None:
        return False
    if isinstance(value, str) and value.strip() == "":
        return False
    return True


def _normalize_execution_mode_token(value: Any) -> str:
    raw = str(value or "").strip().lower()
    if raw.startswith("single_pass"):
        return "single_pass"
    if raw.startswith("serial"):
        return "serial"
    if raw == "auto":
        return "auto"
    return ""


def _lane_requires_gpu_timestamps(args: argparse.Namespace, lane_id: str) -> bool:
    if bool(args.require_gpu_timestamps):
        return True
    if args.profile == "parity":
        return True
    return lane_id == "parity_fidelity"


def _parse_args() -> argparse.Namespace:
    repo_root = _repo_root()
    parser = argparse.ArgumentParser(description="Run GodotGS benchmark lane suite.")
    parser.add_argument(
        "--godot-binary",
        default=os.environ.get("GODOT_BINARY", str(_default_godot_binary(repo_root))),
        help="Path to Godot executable.",
    )
    parser.add_argument(
        "--project-path",
        default=str(_default_project_path(repo_root)),
        help="Godot test project path.",
    )
    parser.add_argument(
        "--profile",
        choices=["everything", "quick", "performance", "synthetic-only", "ab-only", "sort32", "steam-deck"],
        default="everything",
        help="Suite profile controls lane durations and aggregate weights.",
    )
    parser.add_argument(
        "--output-dir",
        default=str(repo_root / "tests" / "output" / "benchmark_suite" / _now_stamp()),
        help="Directory for lane JSON/log outputs and suite report.",
    )
    parser.add_argument(
        "--lane",
        action="append",
        default=[],
        help="Run only selected lane IDs. Can be repeated.",
    )
    parser.add_argument(
        "--fail-fast",
        action="store_true",
        help="Stop after first lane failure.",
    )
    parser.add_argument("--capture", action="store_true", help="Enable capture output.")
    parser.add_argument(
        "--capture-dir",
        default="",
        help="Optional directory for benchmark screenshot captures. Defaults to <output-dir>/captures when captures are enabled.",
    )
    parser.add_argument(
        "--reference-dir",
        default="",
        help="Optional directory containing reference PNGs for SSIM/PSNR comparisons.",
    )
    parser.add_argument(
        "--capture-lane",
        action="append",
        default=[],
        help="Lane ID to capture screenshots for. Can be repeated. Defaults to deterministic lanes when captures are enabled.",
    )
    parser.add_argument(
        "--no-captures",
        action="store_true",
        help="Disable screenshot capture and visual comparisons.",
    )
    parser.add_argument(
        "--no-dashboard",
        action="store_true",
        help="Disable benchmark dashboard/chart generation.",
    )
    parser.add_argument(
        "--duration-scale",
        type=float,
        default=1.0,
        help="Multiplier for lane durations (e.g., 0.3 for quick runs).",
    )
    parser.add_argument(
        "--asset-manifest",
        default="",
        help="Path to benchmark asset manifest JSON. Defaults to the project-local canonical manifest.",
    )
    parser.add_argument(
        "--require-asset-variant",
        default="",
        choices=["", VARIANT_PYTHON_FALLBACK, VARIANT_CPP_RICH],
        help="Refuse to benchmark unless every lane's fixture was written by this "
             "producer (see asset_expected_splat_counts in the asset manifest). "
             "Lanes whose asset has no such producer declared are exempt -- "
             "synthetic_spiral and synthetic_flower_field have no C++ generator. "
             "Default: report the producer, do not enforce it.",
    )
    parser.add_argument(
        "--generate-dummy-assets",
        action="store_true",
        help="Generate placeholder PLY assets for lanes that need them.",
    )
    parser.add_argument(
        "--dummy-asset-dir",
        default="benchmark_assets_generated",
        help="Subdirectory name for generated dummy assets within the project.",
    )
    parser.add_argument(
        "--benchmark-instancing-mode",
        default="auto",
        choices=["auto", "serial", "single_pass"],
        help="Instancing execution mode for benchmark lanes.",
    )
    parser.add_argument(
        "--require-gpu-timestamps",
        action="store_true",
        help="Require GPU timestamp availability for all lanes.",
    )
    parser.add_argument(
        "--perf-capture",
        action="store_true",
        help="Include per-frame render-path perf rows in lane reports.",
    )
    parser.add_argument(
        "--perf-capture-interval",
        type=int,
        default=1,
        help="Frame interval for --perf-capture rows.",
    )
    parser.add_argument(
        "--perf-capture-max-rows",
        type=int,
        default=600,
        help="Maximum render-path perf rows kept per lane when --perf-capture is enabled.",
    )
    parser.add_argument(
        "--perf-capture-trace-dump",
        action="store_true",
        help="Embed full pipeline trace JSON in each perf-capture row.",
    )
    parser.add_argument(
        "--no-headless-summary",
        action="store_true",
        help="Disable headless summary pass to Godot.",
    )
    parser.add_argument(
        "--timeout-scale",
        type=float,
        default=None,
        help="Multiplier for lane timeout values.",
    )
    parser.add_argument(
        "--timeout-grace",
        type=int,
        default=None,
        help="Additional grace seconds added to lane timeouts.",
    )
    return parser.parse_args()


def _ensure_duration_scale(value: float) -> float:
    if value <= 0.0:
        raise ValueError("--duration-scale must be > 0")
    return value


def _select_lanes(requested: list[str], profile: str) -> list[LaneDefinition]:
    if not requested:
        default_lane_ids = PROFILE_DEFAULT_LANE_IDS.get(profile)
        if default_lane_ids is None:
            return [lane for lane in LANES if profile in lane.durations]
        requested = list(default_lane_ids)
    index = {lane.lane_id: lane for lane in LANES}
    selected: list[LaneDefinition] = []
    missing: list[str] = []
    duplicates: list[str] = []
    seen: set[str] = set()
    for lane_id in requested:
        if lane_id in seen:
            duplicates.append(lane_id)
            continue
        seen.add(lane_id)
        lane = index.get(lane_id)
        if lane is None:
            missing.append(lane_id)
            continue
        selected.append(lane)
    if duplicates:
        raise ValueError(f"Duplicate lane ids: {', '.join(duplicates)}")
    if missing:
        raise ValueError(f"Unknown lane ids: {', '.join(missing)}")
    return selected


def _select_capture_lanes(
    selected_lanes: list[LaneDefinition],
    requested: list[str],
    *,
    captures_disabled: bool,
    references_requested: bool,
) -> set[str]:
    if captures_disabled:
        return set()
    valid_lane_ids = {lane.lane_id for lane in selected_lanes}
    if requested:
        requested_set = set(requested)
        missing = sorted(requested_set - valid_lane_ids)
        if missing:
            raise ValueError(f"Unknown capture lane ids: {', '.join(missing)}")
        return requested_set
    # Default to deterministic capture lanes whenever captures are enabled,
    # regardless of whether --reference-dir was supplied.
    return {lane_id for lane_id in DEFAULT_CAPTURE_LANES if lane_id in valid_lane_ids}


def _resolve_res_path(project_path: Path, resource_path: str) -> Path:
    return project_path / resource_path[len("res://") :]


def _extract_res_dependencies(text: str) -> set[str]:
    return set(match.group(0) for match in RES_PATH_PATTERN.finditer(text))


def _collect_missing_res_dependencies(
    project_path: Path,
    root_resource: str,
    *,
    source_label: str,
) -> list[str]:
    to_visit: list[tuple[str, str]] = [(root_resource, source_label)]
    visited: set[str] = set()
    missing: list[str] = []

    while to_visit:
        resource_path, owner = to_visit.pop()
        if resource_path in visited:
            continue
        visited.add(resource_path)

        if not resource_path.startswith("res://"):
            continue

        resource_file = _resolve_res_path(project_path, resource_path)
        if not resource_file.exists():
            missing.append(f"{resource_path} (referenced from {owner})")
            continue

        if resource_file.suffix not in TEXT_DEPENDENCY_SUFFIXES:
            continue

        try:
            text = resource_file.read_text(encoding="utf-8")
        except OSError as exc:
            missing.append(f"{resource_path} (could not read: {exc})")
            continue

        for child in sorted(_extract_res_dependencies(text)):
            to_visit.append((child, resource_path))

    return missing


PLY_PREP_COMMAND = (
    "python tests/runtime/prepare_synthetic_assets.py "
    "--godot-binary ./bin/<your-godot-binary>"
)


def read_ply_vertex_count(path: Path) -> int | None:
    """Return the vertex count declared in a PLY header, or None if unreadable.

    Issue #669: benchmark fixtures are gitignored and generated, and the Python
    fallback generators write a 10x-smaller `test_splats.ply` than the canonical
    C++ generators. Reading the declared count lets the suite refuse to benchmark
    a fixture that does not match what the lane needs, instead of publishing a
    number produced by an unrelated (or empty) workload.
    """
    try:
        with path.open("rb") as fh:
            if fh.readline().strip() != b"ply":
                return None
            for _ in range(64):
                line = fh.readline()
                if not line:
                    return None
                stripped = line.strip()
                if stripped == b"end_header":
                    return None
                parts = stripped.split()
                if len(parts) == 3 and parts[0] == b"element" and parts[1] == b"vertex":
                    try:
                        count = int(parts[2])
                    except ValueError:
                        return None
                    # Keep reading: the count alone does not establish that this
                    # is even a Gaussian cloud. See _ply_has_gaussian_properties.
                    if not _ply_header_declares_gaussian_properties(fh):
                        return None
                    return count
    except OSError:
        return None
    return None


#: Properties every Gaussian PLY this suite consumes must declare. Deliberately a
#: SUBSET -- SH degree varies by asset, so `f_rest_*` is not required.
_REQUIRED_PLY_PROPERTIES = frozenset(
    {b"x", b"y", b"z", b"opacity", b"scale_0", b"scale_1", b"scale_2",
     b"rot_0", b"rot_1", b"rot_2", b"rot_3", b"f_dc_0", b"f_dc_1", b"f_dc_2"}
)


#: The `format` line the C++ writer emits, DERIVED from the writer rather than
#: transcribed here. `synthetic_ply_writer.cpp:29` appends the format line to the
#: header, and this regex reads that literal back out.
#:
#: Why the encoding is provenance and not cosmetics: ply_header_declares_rich_sh()
#: used to inspect only the property block, so a `format ascii 1.0` PLY carrying
#: the generic Gaussian fields and `f_rest_0..44` satisfied `cpp_rich` -- while
#: the C++ writer never emits ascii at all. An unrelated standard 3DGS asset of
#: that shape could therefore be published under the wrong producer, which is
#: exactly what `--require-asset-variant cpp_rich` exists to prevent. Deriving the
#: expected value rather than hard-coding it keeps the check correct if the writer
#: ever changes encoding.
_PLY_WRITER_FORMAT_RE = re.compile(rb'header \+= "format ([^"\\]+)')


def cpp_writer_ply_format() -> "bytes | None":
    """The producer's declared `format` value, read from the writer source.

    None when the source cannot be read, in which case the format check is
    skipped rather than failing every fixture -- the property-block evidence
    still applies, so this degrades to the previous behaviour instead of
    inventing a verdict from a missing file.
    """
    writer = _repo_root() / "modules" / "gaussian_splatting" / "tests" / "synthetic_ply_writer.cpp"
    try:
        match = _PLY_WRITER_FORMAT_RE.search(writer.read_bytes())
    except OSError:
        return None
    return match.group(1).strip() if match else None


def ply_header_declares_rich_sh(path: Path) -> bool:
    """Whether a PLY header carries the `f_rest_*` block only the C++ generator writes.

    This is what makes the variant label mean the PRODUCER rather than the size.
    `synthetic_ply_writer.cpp:48` emits `f_rest_0..44` whenever `p_write_sh1` is
    set, and every generator call site sets it; the Python fallback emits none.
    So a fixture claiming `cpp_rich` while lacking `f_rest_*` is a
    fallback-shaped file wearing a rich vertex count -- which the count check
    alone, and the generic Gaussian-property check alone, both accepted.
    """
    seen: set[bytes] = set()
    try:
        with path.open("rb") as fh:
            if fh.readline().strip() != b"ply":
                return False
            expected_format = cpp_writer_ply_format()
            format_line = fh.readline().strip()
            if expected_format is not None:
                if not format_line.startswith(b"format "):
                    return False
                if format_line[len(b"format "):].strip() != expected_format:
                    # Right properties, wrong encoding: not this producer's output.
                    return False
            for _ in range(256):
                line = fh.readline()
                if not line:
                    return False
                stripped = line.strip()
                if stripped == b"end_header":
                    break
                parts = stripped.split()
                if len(parts) >= 3 and parts[0] == b"property" and parts[-1].startswith(b"f_rest_"):
                    seen.add(parts[-1])
    except OSError:
        return False
    return _RICH_SH_PROPERTIES.issubset(seen)


def _fixtures_dir() -> Path:
    """Where a generation run leaves its provenance record: beside the primary corpus."""
    return _repo_root() / "tests" / "fixtures"


def recorded_fixture_producer(asset_file: Path) -> "str | None":
    """Which producer recorded writing THESE bytes under THIS name, or None.

    `ply_header_declares_rich_sh()` above authenticates a file SHAPE: the
    producer's encoding and its property block. A `binary_little_endian` PLY
    assembled outside the generator with a declared producer count and the full
    `f_rest_0..44` block satisfies all of it, so shape alone let a file the C++
    producer never wrote satisfy `--require-asset-variant cpp_rich` and publish
    numbers under that producer. The fallback side had no shape check at all: its
    label rested on the vertex count alone, so the 2,048-splat fallback cube
    placed at the sphere path passed as the sphere producer's output.

    `prepare_synthetic_assets.py` therefore records what it wrote -- both
    producers -- beside the primary corpus in `tests/fixtures/`. Entries are keyed
    by digest and bound to the filename the producer wrote, so the consumer
    project's byte-identical copy authenticates from the same entry while one
    fixture's bytes cannot stand in for another's name.

    None for an absent record, an unreadable file, a digest not listed, or a
    digest listed under a different name: every one of those loses the label
    rather than keeping it.
    """
    return recorded_fixture_variant(_fixtures_dir(), asset_file)


def _ply_header_declares_gaussian_properties(fh) -> bool:
    """Whether the remaining header declares the Gaussian property set.

    Provenance was being inferred from vertex count ALONE, so any PLY whose
    header happened to carry a declared producer's count was labelled as that
    producer -- and `--require-asset-variant` then treated the label as fidelity
    evidence. Swapping in an unrelated point cloud of the right size satisfied it.

    Checking the property set does not make the label tamper-proof: a genuine
    Gaussian fixture thinned to a colliding count still passes, and only a
    producer marker written at generation time would close that. It does rule
    out the case the review named -- an unrelated cloud standing in for a
    fixture -- at the cost of a few more header lines.
    """
    seen: set[bytes] = set()
    for _ in range(256):
        line = fh.readline()
        if not line:
            return False
        stripped = line.strip()
        if stripped == b"end_header":
            break
        parts = stripped.split()
        if len(parts) >= 3 and parts[0] == b"property":
            seen.add(parts[-1])
    return _REQUIRED_PLY_PROPERTIES.issubset(seen)


# Issue #790: a lane's fixture is classified by which producer wrote it, not only
# by whether it clears a floor. The floors were deliberately set equal to the
# committed Python-fallback sizes so a clean checkout passes, which means a 2048
# sphere and a 50000 sphere both satisfy `synthetic_sphere.ply` -- a 24x workload
# difference with no signal. `asset_expected_splat_counts` in the manifest carries
# the EXACT count each producer writes, both numbers derived from their producers.
VARIANT_UNDECLARED = "undeclared"

#: `asset_source` for a lane resolving to a chunked-world stage manifest rather
#: than a PLY fixture. Such a lane has no producer counts and never can.
CHUNKED_WORLD_CONTRACT_SOURCE = "chunked_world_contract"
VARIANT_UNRECOGNIZED = "unrecognized"

#: `VARIANT_CPP_RICH` is imported from `fixture_provenance` at the top of this
#: file rather than spelled again here: the producer writes that label into its
#: record and this module reads it back, so one definition serves both sides.


#: The COMPLETE rich SH block. `synthetic_ply_writer.cpp:46-48` declares all 45
#: slots unconditionally ("declare all 45 slots so the loader finds G/B at the
#: right indices"), so a partial set is not something the producer can emit.
#: Accepting any single `f_rest_*` let a header carrying only `f_rest_44` claim
#: to be rich.
_RICH_SH_PROPERTIES = frozenset(b"f_rest_%d" % i for i in range(45))

#: Variants whose producer writes the full `f_rest_*` SH block. A fixture may only
#: be labelled one of these if its header actually carries that block.
RICH_SH_VARIANTS = frozenset({VARIANT_CPP_RICH})


def classify_fixture_variant(
    actual_splats: int,
    expected_variants: dict[str, int],
    has_rich_sh: bool | None = None,
    *,
    recorded_variant: "str | None",
) -> str:
    """Return which declared producer wrote a fixture of this exact size.

    `undeclared` when the asset declares no producer counts (a
    `--generate-dummy-assets` placeholder, a chunked-ladder asset, any fixture the
    manifest does not list), `unrecognized` when the count matches no declared
    producer -- a thinned, truncated or hand-edited fixture.
    """
    if not expected_variants:
        return VARIANT_UNDECLARED
    matches = sorted(
        variant for variant, count in expected_variants.items() if count == actual_splats
    )
    if not matches:
        return VARIANT_UNRECOGNIZED
    # A count match is not producer evidence on its own. When the header was
    # inspected, a rich label additionally requires the rich SH block; without it
    # the file is fallback-shaped wearing a rich count, which is `unrecognized`.
    if has_rich_sh is False:
        matches = [m for m in matches if m not in RICH_SH_VARIANTS]
        if not matches:
            return VARIANT_UNRECOGNIZED
    # And the label itself comes from the RECORD, not from the count.
    #
    # Count, encoding and property block all describe a file SHAPE, and a shape
    # can be assembled or borrowed: a binary_little_endian PLY built outside the
    # generator with a declared producer count and the full f_rest_* block
    # satisfies every check above, and on the fallback side the count was the
    # only check there was. So the producer's own record of what it wrote decides
    # which producer wrote this -- `recorded_variant` is required rather than
    # defaulted, because a call site that forgot it would silently restore
    # exactly that hole -- and the count still has to agree with the record, so a
    # thinned copy of a recorded fixture is unrecognized rather than authentic.
    if recorded_variant is None or recorded_variant not in matches:
        return VARIANT_UNRECOGNIZED
    return recorded_variant


def describe_fixture_variants(expected_variants: dict[str, int]) -> str:
    return ", ".join(
        f"{variant}={count}" for variant, count in sorted(expected_variants.items())
    )


def evaluate_fixture_contract(
    *,
    lane_id: str,
    asset_path: str,
    asset_file: Path,
    required_splats: int,
    asset_source: str = "",
    expected_variants: dict[str, int] | None = None,
) -> str:
    """Return a failure string when a lane's fixture is absent, undersized or unrecognized.

    Returns an empty string when the fixture satisfies the lane's declared need.
    Fails CLOSED: a fixture whose splat count cannot be determined is rejected
    rather than assumed adequate.
    """
    source_suffix = f" (source={asset_source})" if asset_source else ""
    if not asset_file.exists():
        return (
            f"lane={lane_id}: required benchmark fixture is MISSING: {asset_path}{source_suffix}\n"
            f"      expected on disk at: {asset_file}\n"
            f"      generate it with: {PLY_PREP_COMMAND}"
        )
    variants = dict(expected_variants or {})
    if required_splats <= 0 and not variants:
        return ""
    if asset_file.suffix.lower() != ".ply":
        return ""
    actual = read_ply_vertex_count(asset_file)
    if actual is None:
        need = (
            f"the lane needs >= {required_splats} splats"
            if required_splats > 0
            else f"the fixture must be one of: {describe_fixture_variants(variants)}"
        )
        return (
            f"lane={lane_id}: UNVERIFIABLE benchmark fixture: {asset_path}{source_suffix}\n"
            f"      file: {asset_file}\n"
            f"      could not read a vertex count from the PLY header; {need}\n"
            f"      regenerate it with: {PLY_PREP_COMMAND}"
        )
    if required_splats > 0 and actual < required_splats:
        return (
            f"lane={lane_id}: UNDERSIZED benchmark fixture: {asset_path}{source_suffix}\n"
            f"      file: {asset_file}\n"
            f"      has {actual} splats but the lane requires >= {required_splats}\n"
            f"      a fixture this size is the lightweight Python-fallback build; it is a "
            f"different workload and will not reproduce published numbers\n"
            f"      regenerate it WITH a binary: {PLY_PREP_COMMAND}"
        )
    if variants:
        has_rich_sh = ply_header_declares_rich_sh(asset_file)
        recorded = recorded_fixture_producer(asset_file)
        if (
            classify_fixture_variant(actual, variants, has_rich_sh, recorded_variant=recorded)
            == VARIANT_UNRECOGNIZED
        ):
            # This is the half a floor can never catch: a fixture the right side
            # of the floor but produced by nothing. Import-time thinning, a
            # truncated write, a hand-edited header and a file assembled to the
            # producer's shape all land here.
            if actual not in variants.values():
                detail = (
                    f"      has {actual} splats, which no declared producer writes "
                    f"({describe_fixture_variants(variants)})\n"
                )
            else:
                # The count is a producer's, so saying "no producer writes this
                # count" would be false. Report which evidence actually failed.
                detail = (
                    f"      has {actual} splats -- a declared producer count "
                    f"({describe_fixture_variants(variants)}) -- but is not that "
                    f"producer's output\n"
                    f"      producer SH block in header: "
                    f"{'yes' if has_rich_sh else 'no'}; a generation run recorded "
                    f"this file as: {recorded or 'nothing'}\n"
                )
            return (
                f"lane={lane_id}: UNRECOGNIZED benchmark fixture: {asset_path}{source_suffix}\n"
                f"      file: {asset_file}\n"
                + detail
                + f"      a fixture no generator produced cannot be attributed to a workload\n"
                f"      regenerate it with: {PLY_PREP_COMMAND}"
            )
    return ""


def _validate_suite_dependencies(
    project_path: Path,
    lanes: list[LaneDefinition],
    asset_manifest: BenchmarkAssetManifest,
    generated_assets: dict[str, str],
) -> list[str]:
    failures: list[str] = []
    for lane in lanes:
        scene_failures = _collect_missing_res_dependencies(
            project_path,
            lane.scene,
            source_label=f"lane:{lane.lane_id}",
        )
        failures.extend(f"lane={lane.lane_id}: {entry}" for entry in scene_failures)

        generated_asset_path = generated_assets.get(lane.lane_id, "")
        asset_policy = resolve_lane_asset_policy(
            asset_manifest,
            lane_id=lane.lane_id,
            scene_path=lane.scene,
            generated_asset_path=generated_asset_path if _lane_supports_asset_override(lane) else "",
        )
        if not asset_policy.asset_path:
            continue
        if asset_policy.asset_path.startswith("res://"):
            asset_path = _resolve_res_path(project_path, asset_policy.asset_path)
        else:
            asset_path = Path(asset_policy.asset_path)
        # Issue #669: fail closed on an absent OR undersized fixture. A generated
        # asset override is a deliberate placeholder, so only the manifest-declared
        # contract is enforced for it.
        required_splats = 0
        expected_variants: dict[str, int] = {}
        if asset_policy.asset_source != "generated_dummy":
            required_splats = asset_manifest.min_splat_count_for(asset_policy.asset_path)
            expected_variants = asset_manifest.expected_splat_counts_for(asset_policy.asset_path)
        contract_failure = evaluate_fixture_contract(
            lane_id=lane.lane_id,
            asset_path=asset_policy.asset_path,
            asset_file=asset_path,
            required_splats=required_splats,
            asset_source=asset_policy.asset_source,
            expected_variants=expected_variants,
        )
        if contract_failure:
            failures.append(contract_failure)
    return failures


def collect_fixture_provenance(
    project_path: Path,
    lanes: list[LaneDefinition],
    asset_manifest: BenchmarkAssetManifest,
    generated_assets: dict[str, str],
) -> list[dict[str, Any]]:
    """Return, per lane, which producer wrote the fixture the lane will measure.

    Reported unconditionally so a published number carries its provenance rather
    than only its value: #790's headline defect is that the fallback and rich
    corpora are indistinguishable once a number exists. Runs after preflight, so
    every fixture named here already satisfied the contract.
    """
    records: list[dict[str, Any]] = []
    for lane in lanes:
        generated_asset_path = generated_assets.get(lane.lane_id, "")
        asset_policy = resolve_lane_asset_policy(
            asset_manifest,
            lane_id=lane.lane_id,
            scene_path=lane.scene,
            generated_asset_path=generated_asset_path if _lane_supports_asset_override(lane) else "",
        )
        expected_variants: dict[str, int] = {}
        if asset_policy.asset_source != "generated_dummy":
            expected_variants = asset_manifest.expected_splat_counts_for(asset_policy.asset_path)

        actual: int | None = None
        if asset_policy.asset_path:
            if asset_policy.asset_path.startswith("res://"):
                asset_file = _resolve_res_path(project_path, asset_policy.asset_path)
            else:
                asset_file = Path(asset_policy.asset_path)
            if asset_file.suffix.lower() == ".ply" and asset_file.exists():
                actual = read_ply_vertex_count(asset_file)

        variant = (
            VARIANT_UNDECLARED
            if actual is None
            else classify_fixture_variant(
                actual,
                expected_variants,
                ply_header_declares_rich_sh(asset_file),
                recorded_variant=recorded_fixture_producer(asset_file),
            )
        )
        records.append(
            {
                "lane_id": lane.lane_id,
                "asset_path": asset_policy.asset_path,
                "asset_source": asset_policy.asset_source,
                "asset_splat_count": actual,
                "asset_variant": variant,
                "asset_expected_splat_counts": dict(expected_variants),
                # A fixture is at maximum available fidelity when no richer
                # producer exists. synthetic_spiral and synthetic_flower_field
                # have no C++ generator at all, so calling their committed size a
                # "fallback" would misreport them as degraded.
                "asset_rich_variant_available": VARIANT_CPP_RICH in expected_variants,
            }
        )
    return records


def evaluate_required_asset_variant(
    records: list[dict[str, Any]],
    required_variant: str,
) -> list[str]:
    """Return failures for lanes whose fixture is not the demanded producer.

    A lane whose asset DECLARES producers, none of which is the required one,
    cannot fail this: demanding a variant nothing can write would be a contract
    no tree satisfies. `synthetic_spiral` and `synthetic_flower_field` have no
    C++ generator at all, so their committed sizes are already maximum fidelity.

    A lane that declares NOTHING is a different case and must NOT be exempt.
    Empty `expected` means the manifest says nothing about the asset -- a
    `--generate-dummy-assets` placeholder, or a custom manifest without
    `asset_expected_splat_counts` -- so its fidelity is UNKNOWN, not known-absent.
    Skipping those silently let `--require-asset-variant` pass over exactly the
    lanes least likely to be running real content, which is the failure mode the
    flag exists to prevent.
    """
    failures: list[str] = []
    for record in records:
        expected = record["asset_expected_splat_counts"]
        # A chunked-world contract lane resolves to a stage manifest, not a PLY,
        # so it has no producer counts and never can. Failing it was a REGRESSION
        # introduced by the fail-closed change below: it broke the
        # `openworld-proof-dev` dispatch before Godot even launched, on a lane
        # whose fixture is not a PLY at all. "Unknown fidelity" and "not a PLY"
        # are different, and only the first should fail.
        if record.get("asset_source") == CHUNKED_WORLD_CONTRACT_SOURCE:
            continue
        if not expected:
            failures.append(
                f"lane={record['lane_id']}: requires asset_variant={required_variant} but "
                f"{record['asset_path']} declares no producer counts at all, so its "
                f"fidelity cannot be established ({record['asset_splat_count']} splats "
                f"on disk). Declare asset_expected_splat_counts for it, or do not pass "
                f"--require-asset-variant for this profile."
            )
            continue
        if required_variant not in expected:
            continue
        if record["asset_variant"] == required_variant:
            continue
        failures.append(
            f"lane={record['lane_id']}: requires asset_variant={required_variant} but "
            f"{record['asset_path']} is {record['asset_variant']} "
            f"({record['asset_splat_count']} splats; declared "
            f"{describe_fixture_variants(expected)})"
        )
    return failures


def _write_dummy_gaussian_ply(path: Path, vertex_count: int, seed: int) -> None:
    rng = random.Random(seed)
    path.parent.mkdir(parents=True, exist_ok=True)
    header = (
        "ply\n"
        "format binary_little_endian 1.0\n"
        f"element vertex {vertex_count}\n"
        "property float x\n"
        "property float y\n"
        "property float z\n"
        "property float f_dc_0\n"
        "property float f_dc_1\n"
        "property float f_dc_2\n"
        "property float opacity\n"
        "property float scale_0\n"
        "property float scale_1\n"
        "property float scale_2\n"
        "property float rot_0\n"
        "property float rot_1\n"
        "property float rot_2\n"
        "property float rot_3\n"
        "end_header\n"
    )
    with path.open("wb") as fh:
        fh.write(header.encode("ascii"))
        for idx in range(vertex_count):
            # Multi-ring, multi-layer structure for complex geometry
            layer = idx % 12
            ring_base = 1.0 + (layer * 0.8)
            ring = ring_base + rng.uniform(-0.3, 0.3)

            # Spiral pattern with noise
            angle = (2.0 * math.pi * float(idx) / max(1.0, float(vertex_count))) * 8.0 + rng.uniform(-0.15, 0.15)
            height = -5.0 + (float(idx) / max(1.0, float(vertex_count))) * 10.0 + rng.uniform(-0.5, 0.5)

            x = math.cos(angle) * ring + rng.uniform(-0.2, 0.2)
            y = height
            z = math.sin(angle) * ring + rng.uniform(-0.2, 0.2)

            # Varied colors based on position
            c0 = 0.3 + 0.5 * math.sin(angle * 0.5 + layer * 0.3)
            c1 = 0.3 + 0.5 * math.cos(angle * 0.7 + layer * 0.2)
            c2 = 0.4 + 0.4 * math.sin(height * 0.2 + 0.7)

            opacity = 0.85 + rng.uniform(-0.1, 0.15)
            # Larger splats for visibility (log scale, so -2.5 is bigger than -3.0)
            scale = -2.2 + rng.uniform(-0.3, 0.3)

            rot_w = 1.0
            rot_x = rng.uniform(-0.1, 0.1)
            rot_y = rng.uniform(-0.1, 0.1)
            rot_z = rng.uniform(-0.1, 0.1)
            packed = struct.pack(
                "<14f",
                float(x),
                float(y),
                float(z),
                float(c0),
                float(c1),
                float(c2),
                float(opacity),
                float(scale),
                float(scale),
                float(scale),
                float(rot_w),
                float(rot_x),
                float(rot_y),
                float(rot_z),
            )
            fh.write(packed)


def _remove_legacy_gsplatworld_cache_artifacts(ply_path: Path) -> None:
    legacy_world = ply_path.with_suffix(".gsplatworld")
    legacy_world_import = Path(str(legacy_world) + ".import")
    for artifact in (legacy_world, legacy_world_import):
        try:
            artifact.unlink()
        except FileNotFoundError:
            pass
        except OSError:
            # Best-effort cleanup only; benchmark generation should still proceed.
            pass


def _generate_dummy_assets(project_path: Path, lanes: list[LaneDefinition], output_dir_name: str) -> dict[str, str]:
    out_dir = project_path / output_dir_name
    out_dir.mkdir(parents=True, exist_ok=True)
    mapping: dict[str, str] = {}

    # Splat counts per lane for meaningful benchmarks
    LANE_SPLAT_COUNTS = {
        "static_baseline": 100_000,
        "streaming_corridor": 250_000,
        "instance_storm": 500_000,
        "lod_torture": 1_000_000,
        "lighting_stress": 150_000,
        "animation_arena": 200_000,
        "city_flyover": 500_000,
        "long_soak": 250_000,
        "integrity_sentinel": 100_000,
        "sort32_coplanar_alpha": 100_000,
        "sort32_near_camera_large": 100_000,
        "sort32_depth_range": 100_000,
        "sort32_tile_bit_pressure": 100_000,
    }
    DEFAULT_SPLAT_COUNT = 100_000
    for lane in lanes:
        lane_index = LANE_INDEX_BY_ID.get(lane.lane_id)
        if lane_index is None:
            lane_index = sum((i + 1) * ord(ch) for i, ch in enumerate(lane.lane_id))
        vertex_count = LANE_SPLAT_COUNTS.get(lane.lane_id, DEFAULT_SPLAT_COUNT)
        out_path = out_dir / f"{lane.lane_id}.ply"
        _remove_legacy_gsplatworld_cache_artifacts(out_path)
        _write_dummy_gaussian_ply(out_path, vertex_count=vertex_count, seed=9100 + lane_index)
        mapping[lane.lane_id] = f"res://{output_dir_name}/{lane.lane_id}.ply"
    return mapping


def _run_lane(
    godot_binary: Path,
    project_path: Path,
    profile: str,
    lane: LaneDefinition,
    duration_scale: float,
    output_dir: Path,
    asset_override: str,
    pass_headless_summary: bool,
    benchmark_instancing_mode: str,
    capture_dir: Path | None,
    reference_dir: Path | None,
    perf_capture: bool = False,
    perf_capture_interval: int = 1,
    perf_capture_max_rows: int = 600,
    perf_capture_trace_dump: bool = False,
    timeout_scale: float | None = None,
    timeout_grace: int | None = None,
) -> dict[str, Any]:
    base_duration = lane.durations.get(profile, lane.durations.get("performance", 20.0))
    lane_duration = max(5.0, base_duration * duration_scale)
    lane_warmup = _lane_warmup_seconds(profile, lane_duration)
    lane_timeout_seconds = _lane_timeout_seconds(
        lane_duration, timeout_scale=timeout_scale, timeout_grace=timeout_grace,
    )
    lane_json = output_dir / f"{lane.lane_id}.json"
    lane_log = output_dir / f"{lane.lane_id}.log"
    if lane_json.exists():
        lane_json.unlink()

    cmd = [
        str(godot_binary),
        "--disable-vsync",
        "--path",
        str(project_path),
        "--scene",
        lane.scene,
        "--benchmark-duration",
        f"{lane_duration:.3f}",
        "--benchmark-warmup",
        f"{lane_warmup:.3f}",
        "--benchmark-output",
        str(lane_json),
        "--benchmark-lane-tag",
        profile,
    ]
    if pass_headless_summary:
        cmd.append("--benchmark-headless-summary")
    if asset_override:
        cmd.append(f"--benchmark-asset={asset_override}")
    if benchmark_instancing_mode != "auto":
        cmd.append(f"--benchmark-instancing-mode={benchmark_instancing_mode}")
    if capture_dir is not None:
        cmd.extend(["--benchmark-capture-dir", str(capture_dir)])
        cmd.extend(["--benchmark-capture-tag", profile])
    if reference_dir is not None:
        cmd.extend(["--benchmark-reference-dir", str(reference_dir)])
    if perf_capture:
        cmd.append("--benchmark-perf-capture")
        cmd.extend(["--benchmark-perf-capture-interval", str(max(1, int(perf_capture_interval)))])
        cmd.extend(["--benchmark-perf-capture-max-rows", str(max(1, int(perf_capture_max_rows)))])
        if perf_capture_trace_dump:
            cmd.append("--benchmark-perf-capture-trace-dump")

    timed_out = False
    timeout_message = ""
    try:
        completed = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            check=False,
            timeout=lane_timeout_seconds,
        )
    except subprocess.TimeoutExpired as exc:
        timed_out = True
        timeout_message = (
            f"Lane timed out after {lane_timeout_seconds}s "
            f"(expected_duration={lane_duration:.1f}s)."
        )
        timeout_stdout = _coerce_subprocess_text(exc.stdout)
        timeout_stderr = _coerce_subprocess_text(exc.stderr)
        if timeout_message:
            timeout_stderr = f"{timeout_stderr}\n{timeout_message}" if timeout_stderr else timeout_message
        completed = subprocess.CompletedProcess(
            args=cmd,
            returncode=124,
            stdout=timeout_stdout,
            stderr=timeout_stderr,
        )

    with lane_log.open("w", encoding="utf-8") as fh:
        fh.write("$ " + " ".join(cmd) + "\n\n")
        fh.write(f"# lane_timeout_seconds={lane_timeout_seconds}\n")
        if timed_out:
            fh.write(f"# TIMEOUT: {timeout_message}\n")
        if completed.stdout:
            fh.write("STDOUT:\n")
            fh.write(completed.stdout)
            if not completed.stdout.endswith("\n"):
                fh.write("\n")
        if completed.stderr:
            fh.write("\nSTDERR:\n")
            fh.write(completed.stderr)
            if not completed.stderr.endswith("\n"):
                fh.write("\n")

    report: dict[str, Any] | None = None
    if lane_json.exists():
        try:
            report = json.loads(lane_json.read_text(encoding="utf-8"), parse_constant=lambda _: None)
        except json.JSONDecodeError:
            report = None

    score = None
    avg_fps = None
    p1_fps = None
    p99_frame_ms = None
    sample_count = None
    summary_source = "overall"
    warmup_p1_fps = None
    steady_p1_fps = None
    warmup_sample_count = None
    steady_sample_count = None
    sort_sync_fallback_count = None
    sort_total_route_fallback_count = None
    sort_cached_fallback_count = None
    sort_identity_fallback_count = None
    sort_cull_order_fallback_count = None
    gpu_timeline_stall_count = None
    gpu_timeline_stall_ms = None
    streaming_queue_pressure_active = None
    streaming_queue_pressure_frames = None
    streaming_vram_cap_hit_frames = None
    sort_active_algorithm = None
    stage_sort_status = None
    stage_sort_reason = None
    route_uid = None
    stage_cull_status = None
    stage_raster_status = None
    stage_composite_status = None
    instancing_execution_mode = None
    instancing_execution_path = None
    instancing_execution_reason = None
    stage_cull_time_ms = None
    stage_sort_time_ms = None
    stage_raster_time_ms = None
    overlap_records = None
    overlap_record_budget = None
    overlap_record_budget_effective = None
    overlap_thinning_keep_ratio = None
    effective_quality_preset = None
    effective_max_splats = None
    effective_lod_enabled = None
    effective_distance_cull_enabled = None
    effective_tiny_splat_screen_radius = None
    gpu_timing_available = None
    gpu_frame_time_source = None
    gpu_frame_estimate_ms = None
    gpu_time_frame_ms = None
    node_visible_splats_max = None
    node_total_visible_splats_max = None
    node_primary_visible_splats_max = None
    primary_node_quality = None
    capture_count = None
    capture_saved_count = None
    capture_reference_match_count = None
    capture_threshold_pass_count = None
    capture_ssim_min = None
    capture_ssim_avg = None
    capture_psnr_min = None
    capture_psnr_avg = None
    if isinstance(report, dict):
        score = report.get("score")
        summary = report.get("overall", {})
        steady = report.get("steady_overall", {})
        warmup = report.get("warmup_overall", {})
        if isinstance(steady, dict) and int(steady.get("sample_count", 0)) > 0:
            summary = steady
            summary_source = "steady_overall"
            steady_score = report.get("steady_score")
            if isinstance(steady_score, (int, float)):
                score = steady_score
        if isinstance(summary, dict):
            avg_fps = summary.get("avg_fps")
            p1_fps = summary.get("p1_fps")
            p99_frame_ms = summary.get("p99_frame_ms")
            sample_count = summary.get("sample_count")
        if isinstance(warmup, dict):
            warmup_p1_fps = warmup.get("p1_fps")
            warmup_sample_count = warmup.get("sample_count")
        if isinstance(steady, dict):
            steady_p1_fps = steady.get("p1_fps")
            steady_sample_count = steady.get("sample_count")
        sort_sync_fallback_count = _report_renderer_metric(report, "sort_sync_fallback_count")
        sort_total_route_fallback_count = _report_renderer_metric(report, "sort_total_route_fallback_count")
        sort_cached_fallback_count = _report_renderer_metric(report, "sort_cached_fallback_count")
        sort_identity_fallback_count = _report_renderer_metric(report, "sort_identity_fallback_count")
        sort_cull_order_fallback_count = _report_renderer_metric(report, "sort_cull_order_fallback_count")
        gpu_timeline_stall_count = _report_renderer_metric(report, "gpu_timeline_stall_count")
        gpu_timeline_stall_ms = _report_renderer_metric(report, "gpu_timeline_stall_ms")
        streaming_queue_pressure_active = _report_renderer_metric(report, "streaming_queue_pressure_active")
        streaming_queue_pressure_frames = _report_renderer_metric(report, "streaming_queue_pressure_frames")
        streaming_vram_cap_hit_frames = _report_renderer_metric(report, "streaming_vram_cap_hit_frames")
        sort_active_algorithm = _report_renderer_metric(report, "sort_active_algorithm")
        stage_sort_status = _report_renderer_metric(report, "stage_sort_status")
        stage_sort_reason = _report_renderer_metric(report, "stage_sort_reason")
        # #351 E3: source the route uid and the per-stage statuses the SAME way
        # as every other lane field (renderer_telemetry, then overall block). Do NOT
        # substitute sort_route_uid for a missing selected-route UID: that reports the
        # sort sub-route as the render route and would let E3 pass without the selected
        # render route captured. Missing/empty -> None so the candidate gate fails closed.
        route_uid = _report_renderer_metric(report, "route_uid")
        if not _telemetry_value_present(route_uid):
            route_uid = None
        stage_cull_status = _report_renderer_metric(report, "stage_cull_status")
        stage_raster_status = _report_renderer_metric(report, "stage_raster_status")
        stage_composite_status = _report_renderer_metric(report, "stage_composite_status")
        instancing_execution_mode = _report_renderer_metric(report, "instance_pipeline_execution_mode")
        instancing_execution_path = _report_renderer_metric(report, "instance_pipeline_execution_path")
        instancing_execution_reason = _report_renderer_metric(report, "instance_pipeline_execution_reason")
        stage_cull_time_ms = _report_renderer_metric(report, "stage_cull_time_ms")
        stage_sort_time_ms = _report_renderer_metric(report, "stage_sort_time_ms")
        stage_raster_time_ms = _report_renderer_metric(report, "stage_raster_time_ms")
        overlap_records = _report_renderer_metric(report, "overlap_records")
        overlap_record_budget = _report_renderer_metric(report, "overlap_record_budget")
        overlap_record_budget_effective = _report_renderer_metric(report, "overlap_record_budget_effective")
        overlap_thinning_keep_ratio = _report_renderer_metric(report, "overlap_thinning_keep_ratio")
        effective_quality_preset = _report_renderer_metric(report, "effective_quality_preset")
        effective_max_splats = _report_renderer_metric(report, "effective_max_splats")
        effective_lod_enabled = _report_renderer_metric(report, "effective_lod_enabled")
        effective_distance_cull_enabled = _report_renderer_metric(report, "effective_distance_cull_enabled")
        effective_tiny_splat_screen_radius = _report_renderer_metric(report, "effective_tiny_splat_screen_radius")
        gpu_timing_available = _report_renderer_metric(report, "gpu_timing_available")
        gpu_frame_time_source = _report_renderer_metric(report, "gpu_frame_time_source")
        if not _telemetry_value_present(gpu_frame_time_source):
            # The in-engine suite's overall block records the same timing source under the
            # overall-schema name "gpu_time_frame_source"; fall back to it so produced reports
            # carry the explicit "unavailable" marker instead of a null source.
            gpu_frame_time_source = _report_renderer_metric(report, "gpu_time_frame_source")
        gpu_frame_estimate_ms = _metric_as_float(_report_renderer_metric(report, "gpu_frame_estimate_ms"))
        overall = report.get("overall")
        if isinstance(overall, dict) and "gpu_time_frame_ms" in overall:
            gpu_time_frame_ms = _metric_as_float(overall["gpu_time_frame_ms"])
        elif _report_renderer_metric(report, "gpu_frame_time_valid") is True:
            gpu_time_frame_ms = _metric_as_float(_report_renderer_metric(report, "gpu_frame_time_ms"))
        node_visible_splats_max = report.get("node_visible_splats_max")
        node_total_visible_splats_max = report.get("node_total_visible_splats_max")
        node_primary_visible_splats_max = report.get("node_primary_visible_splats_max")
        primary_node_quality = report.get("primary_node_quality")
        visual_summary = report.get("visual_summary")
        if isinstance(visual_summary, dict):
            capture_count = visual_summary.get("capture_count")
            capture_saved_count = visual_summary.get("saved_capture_count")
            capture_reference_match_count = visual_summary.get("reference_match_count")
            capture_threshold_pass_count = visual_summary.get("threshold_pass_count")
            capture_ssim_min = visual_summary.get("ssim_min")
            capture_ssim_avg = visual_summary.get("ssim_avg")
            capture_psnr_min = visual_summary.get("psnr_min")
            capture_psnr_avg = visual_summary.get("psnr_avg")
    proof_eval = _evaluate_large_world_proof_contract(lane.lane_id, report)

    # #351 E3 evidence roll-ups — FAIL CLOSED. When the renderer telemetry block is absent
    # (e.g. a regressed scene or diagnostics path that captured no route/stage/fallback
    # data), leave the field null so the candidate gate's required_fields_non_null check
    # fails, instead of fabricating "unknown"/0 placeholders that would let the public-alpha
    # #351 evidence pass with no data actually captured (Codex #418). A real frame — healthy
    # or degraded — publishes concrete status strings ("success"/"skipped"/"failed"/"unknown")
    # and numeric counters; a missing telemetry block (None) or an empty-string status
    # placeholder is treated as absent via _telemetry_value_present and fails the roll-up.
    _stage_status_values = [stage_cull_status, stage_sort_status, stage_raster_status, stage_composite_status]
    stage_statuses_field = None
    if all(_telemetry_value_present(value) for value in _stage_status_values):
        stage_statuses_field = {
            "cull": stage_cull_status,
            "sort": stage_sort_status,
            "raster": stage_raster_status,
            "composite": stage_composite_status,
        }
    _fallback_counter_values = [
        sort_sync_fallback_count,
        sort_total_route_fallback_count,
        sort_cached_fallback_count,
        sort_identity_fallback_count,
        sort_cull_order_fallback_count,
    ]
    fallback_counters_field = None
    if all(value is not None for value in _fallback_counter_values):
        fallback_counters_field = {
            "sort_sync": sort_sync_fallback_count,
            "sort_total_route": sort_total_route_fallback_count,
            "sort_cached": sort_cached_fallback_count,
            "sort_identity": sort_identity_fallback_count,
            "sort_cull_order": sort_cull_order_fallback_count,
        }

    return {
        "lane_id": lane.lane_id,
        "lane_name": lane.description,
        "scene": lane.scene,
        "profile_duration_s": base_duration,
        "applied_duration_s": lane_duration,
        "warmup_duration_s": lane_warmup,
        "weight": lane.weights.get(profile, lane.weights.get("performance", 10.0)),
        "asset_override": asset_override,
        "instancing_mode": benchmark_instancing_mode,
        "exit_code": completed.returncode,
        "timed_out": timed_out,
        "lane_timeout_seconds": lane_timeout_seconds,
        "json_path": str(lane_json),
        "log_path": str(lane_log),
        "score": score,
        "avg_fps": avg_fps,
        "p1_fps": p1_fps,
        "p99_frame_ms": p99_frame_ms,
        "sample_count": sample_count,
        "warmup_p1_fps": warmup_p1_fps,
        "steady_p1_fps": steady_p1_fps,
        "warmup_sample_count": warmup_sample_count,
        "steady_sample_count": steady_sample_count,
        "sort_sync_fallback_count": sort_sync_fallback_count,
        "sort_total_route_fallback_count": sort_total_route_fallback_count,
        "sort_cached_fallback_count": sort_cached_fallback_count,
        "sort_identity_fallback_count": sort_identity_fallback_count,
        "sort_cull_order_fallback_count": sort_cull_order_fallback_count,
        "gpu_timeline_stall_count": gpu_timeline_stall_count,
        "gpu_timeline_stall_ms": gpu_timeline_stall_ms,
        "streaming_queue_pressure_active": streaming_queue_pressure_active,
        "streaming_queue_pressure_frames": streaming_queue_pressure_frames,
        "streaming_vram_cap_hit_frames": streaming_vram_cap_hit_frames,
        "sort_active_algorithm": sort_active_algorithm,
        "stage_sort_status": stage_sort_status,
        "stage_sort_reason": stage_sort_reason,
        # #351 E3 evidence (see the fail-closed roll-ups above): the real route uid /
        # per-stage statuses / fallback counters when the telemetry was captured, else null
        # so the candidate gate fails closed rather than passing on fabricated placeholders.
        "route_uid": route_uid,
        "stage_statuses": stage_statuses_field,
        "fallback_counters": fallback_counters_field,
        "instancing_execution_mode": instancing_execution_mode,
        "instancing_execution_path": instancing_execution_path,
        "instancing_execution_reason": instancing_execution_reason,
        "stage_cull_time_ms": stage_cull_time_ms,
        "stage_sort_time_ms": stage_sort_time_ms,
        "stage_raster_time_ms": stage_raster_time_ms,
        "overlap_records": overlap_records,
        "overlap_record_budget": overlap_record_budget,
        "overlap_record_budget_effective": overlap_record_budget_effective,
        "overlap_thinning_keep_ratio": overlap_thinning_keep_ratio,
        "instancing_execution_mode_normalized": _normalize_execution_mode_token(instancing_execution_mode),
        "effective_quality_preset": effective_quality_preset,
        "effective_max_splats": effective_max_splats,
        "effective_lod_enabled": effective_lod_enabled,
        "effective_distance_cull_enabled": effective_distance_cull_enabled,
        "effective_tiny_splat_screen_radius": effective_tiny_splat_screen_radius,
        "gpu_timing_available": gpu_timing_available,
        "gpu_frame_time_source": gpu_frame_time_source,
        "gpu_frame_estimate_ms": gpu_frame_estimate_ms,
        "gpu_time_frame_ms": gpu_time_frame_ms,
        "node_visible_splats_max": node_visible_splats_max,
        "node_total_visible_splats_max": node_total_visible_splats_max,
        "node_primary_visible_splats_max": node_primary_visible_splats_max,
        "primary_node_quality": primary_node_quality,
        "capture_count": capture_count,
        "capture_saved_count": capture_saved_count,
        "capture_reference_match_count": capture_reference_match_count,
        "capture_threshold_pass_count": capture_threshold_pass_count,
        "capture_ssim_min": capture_ssim_min,
        "capture_ssim_avg": capture_ssim_avg,
        "capture_psnr_min": capture_psnr_min,
        "capture_psnr_avg": capture_psnr_avg,
        "capture_dir": str(capture_dir) if capture_dir is not None else "",
        "reference_dir": str(reference_dir) if reference_dir is not None else "",
        "summary_source": summary_source,
        "report": report,
        **proof_eval,
    }


def _metric_as_float(value: Any) -> float | None:
    if isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        metric = float(value)
        if not math.isfinite(metric):
            return None
        return metric
    return None


def _lane_has_visible_output(report: dict[str, Any]) -> tuple[bool, str]:
    metric_samples: list[tuple[str, float, int]] = []

    node_visible = _metric_as_float(report.get("node_visible_splats_max"))
    if node_visible is not None:
        metric_samples.append(("node_visible_splats_max", node_visible, 0))
    node_total_visible = _metric_as_float(report.get("node_total_visible_splats_max"))
    if node_total_visible is not None:
        metric_samples.append(("node_total_visible_splats_max", node_total_visible, 0))

    monitor_max = report.get("monitor_max")
    if isinstance(monitor_max, dict):
        monitor_visible = _metric_as_float(monitor_max.get("visible_splats"))
        if monitor_visible is not None:
            metric_samples.append(("monitor_max.visible_splats", monitor_visible, 1))

    if not metric_samples:
        return False, "missing visibility metrics"
    for _, value, _ in metric_samples:
        if value > 0.0:
            return True, ""

    detail_parts: list[str] = []
    for metric_name, value, decimals in metric_samples:
        detail_parts.append(f"{metric_name}={value:.{decimals}f}")
    return False, ", ".join(detail_parts)


def _lane_uses_forbidden_cpu_sort_route(report: dict[str, Any]) -> tuple[bool, str]:
    overall = report.get("overall")
    if not isinstance(overall, dict):
        return False, ""
    sort_route_uid = overall.get("sort_route_uid")
    if not isinstance(sort_route_uid, str):
        return False, ""
    normalized = sort_route_uid.strip().upper()
    if not normalized:
        return False, ""
    for token in PERF_FORBIDDEN_SORT_ROUTE_TOKENS:
        if token in normalized:
            return True, sort_route_uid
    return False, ""


def _lane_supports_asset_override(lane: LaneDefinition) -> bool:
    return lane.lane_id != "unified_composite"


def _compute_aggregate(profile: str, lane_results: list[dict[str, Any]]) -> float:
    weighted_sum = 0.0
    weight_sum = 0.0
    for result in lane_results:
        if not bool(result.get("lane_valid", True)):
            continue
        score = result.get("score")
        weight = float(result.get("weight", 0.0))
        if isinstance(score, (int, float)):
            weighted_sum += float(score) * weight
            weight_sum += weight
    if weight_sum <= 0.0:
        return 0.0
    return weighted_sum / weight_sum


def _write_suite_summary_markdown(
    report_path: Path,
    profile: str,
    aggregate_score: float,
    lane_results: list[dict[str, Any]],
) -> None:
    lines = [
        "# Benchmark Suite Summary",
        "",
        f"- Profile: `{profile}`",
        f"- Aggregate score: `{aggregate_score:.2f}`",
        "",
        "| Lane | Asset Class | Evidence | Asset Src | Source | Score | Avg FPS | P1 FPS | Steady P1 | Warmup P1 | Sync FB | Route FB | Sort ms | Raster ms | Visible | GPU ms | GPU Src | Eff Preset | Eff Max | DistCull | Stall Cnt | Q Pressure | Exec Mode | Mode OK | Proof | P99 ms | Samples | Captures | SSIM min | PSNR min | Exit |",
        "| --- | --- | --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- | ---: | --- | ---: | ---: | --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for lane in lane_results:
        def _fmt(v: Any, decimals: int = 2) -> str:
            if isinstance(v, (int, float)):
                return f"{float(v):.{decimals}f}"
            return "n/a"

        lines.append(
            "| "
            f"`{lane['lane_id']}` | "
            f"`{lane.get('asset_classification', 'n/a')}` | "
            f"`{lane.get('evidence_role', 'n/a')}` | "
            f"`{lane.get('asset_resolution_source', 'n/a')}` | "
            f"`{lane.get('summary_source', 'overall')}` | "
            f"{_fmt(lane.get('score'))} | "
            f"{_fmt(lane.get('avg_fps'))} | "
            f"{_fmt(lane.get('p1_fps'))} | "
            f"{_fmt(lane.get('steady_p1_fps'))} | "
            f"{_fmt(lane.get('warmup_p1_fps'))} | "
            f"{_fmt(lane.get('sort_sync_fallback_count'), 0)} | "
            f"{_fmt(lane.get('sort_total_route_fallback_count'), 0)} | "
            f"{_fmt(lane.get('stage_sort_time_ms'))} | "
            f"{_fmt(lane.get('stage_raster_time_ms'))} | "
            f"{_fmt(lane.get('node_total_visible_splats_max') if lane.get('node_total_visible_splats_max') is not None else lane.get('node_visible_splats_max'), 0)} | "
            f"{_fmt(lane.get('gpu_time_frame_ms'))} | "
            f"{lane.get('gpu_frame_time_source', 'n/a')} | "
            f"{lane.get('effective_quality_preset', 'n/a')} | "
            f"{_fmt(lane.get('effective_max_splats'), 0)} | "
            f"{lane.get('effective_distance_cull_enabled', 'n/a')} | "
            f"{_fmt(lane.get('gpu_timeline_stall_count'), 0)} | "
            f"{_fmt(lane.get('streaming_queue_pressure_frames'), 0)} | "
            f"{lane.get('instancing_execution_mode', 'n/a')} | "
            f"{'yes' if lane.get('instancing_mode_match', True) else 'no'} | "
            f"{lane.get('proof_status', 'not_applicable')} | "
            f"{_fmt(lane.get('p99_frame_ms'))} | "
            f"{lane.get('sample_count', 'n/a')} | "
            f"{_fmt(lane.get('capture_count'), 0)} | "
            f"{_fmt(lane.get('capture_ssim_min'), 3)} | "
            f"{_fmt(lane.get('capture_psnr_min'))} | "
            f"{lane.get('exit_code', 'n/a')} |"
        )
    # Issue #790: the numbers above are only interpretable next to the fixture
    # that produced them. Rendered as its own section rather than more columns on
    # an already 31-column table -- a provenance nobody can find is the same as
    # none. Emitted unconditionally: a run with no declared fixtures must say so
    # rather than omit the section and read as "nothing to report".
    lines.extend(
        [
            "",
            "## Fixture Provenance",
            "",
            "Which producer wrote the fixture each lane measured. `python_fallback` is the",
            "lightweight generator built into `prepare_synthetic_assets.py`; `cpp_rich` is the",
            "C++ `[GeneratePLY]` case, reached only via `--godot-binary`. A lane running",
            "`python_fallback` where `cpp_rich` exists measured a workload up to 24x smaller",
            "than the one its asset names (#790).",
            "",
            "| Lane | Asset | Splats | Variant | Declared Producers | Richer Producer Available |",
            "| --- | --- | ---: | --- | --- | --- |",
        ]
    )
    for lane in lane_results:
        expected = lane.get("asset_expected_splat_counts") or {}
        rich_available = bool(lane.get("asset_rich_variant_available"))
        splats = lane.get("asset_splat_count")
        variant = lane.get("asset_variant", "undeclared")
        if not rich_available:
            richer = "no (maximum available fidelity)" if expected else "n/a"
        else:
            richer = "no" if variant == VARIANT_CPP_RICH else "**yes -- this lane ran the small fixture**"
        lines.append(
            "| "
            f"`{lane['lane_id']}` | "
            f"`{lane.get('resolved_asset_path', 'n/a')}` | "
            f"{splats if splats is not None else 'n/a'} | "
            f"`{variant}` | "
            f"{describe_fixture_variants(expected) if expected else 'n/a'} | "
            f"{richer} |"
        )

    proof_lanes = [lane for lane in lane_results if bool(lane.get("proof_required"))]
    if proof_lanes:
        lines.extend(
            [
                "",
                "## Large-World Proof Contract",
                "",
                f"- Contract version: `{LARGE_WORLD_PROOF_CONTRACT_VERSION}`",
                "- `proof_failures`: correctness or streaming-behavior contract breaks.",
                "- `proof_warnings`: perf-noise or soft-budget overruns that do not fail the lane on their own.",
                "- `proof_missing_telemetry`: required proof telemetry missing from the lane report.",
                "",
                "| Lane | Role | Status | Correctness / Streaming Failures | Soft Budget Warnings | Missing Telemetry |",
                "| --- | --- | --- | --- | --- | --- |",
            ]
        )
        for lane in proof_lanes:
            contract = lane.get("proof_contract") or {}
            lines.append(
                "| "
                f"`{lane['lane_id']}` | "
                f"`{contract.get('proof_name', 'n/a')}` | "
                f"`{lane.get('proof_status', 'not_applicable')}` | "
                f"{_proof_issue_summary(lane.get('proof_failures', []))} | "
                f"{_proof_issue_summary(lane.get('proof_warnings', []))} | "
                f"{_proof_issue_summary(lane.get('proof_missing_telemetry', []))} |"
            )
    report_path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def _generate_dashboard(suite_report_path: Path, output_dir: Path) -> list[str]:
    dashboard_script = _repo_root() / "scripts" / "generate_benchmark_suite_dashboard.py"
    if not dashboard_script.exists():
        print(f"[suite] dashboard script missing: {dashboard_script}", file=sys.stderr)
        return []
    completed = subprocess.run(
        [sys.executable, str(dashboard_script), "--suite-report", str(suite_report_path), "--output-dir", str(output_dir)],
        capture_output=True,
        text=True,
        check=False,
    )
    if completed.stdout:
        print(completed.stdout, end="" if completed.stdout.endswith("\n") else "\n")
    if completed.returncode != 0:
        if completed.stderr:
            print(completed.stderr, file=sys.stderr, end="" if completed.stderr.endswith("\n") else "\n")
        print(f"[suite] dashboard generation failed with exit={completed.returncode}", file=sys.stderr)
        return []
    paths: list[str] = []
    for line in completed.stdout.splitlines():
        if line.startswith("[dashboard] wrote "):
            paths.append(line.replace("[dashboard] wrote ", "", 1).strip())
    return paths


def main() -> int:
    args = _parse_args()
    try:
        duration_scale = _ensure_duration_scale(args.duration_scale)
        _validate_large_world_proof_contract_definitions()
    except ValueError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2

    godot_binary = Path(args.godot_binary).resolve()
    project_path = Path(args.project_path).resolve()
    output_dir = Path(args.output_dir).resolve()
    output_dir.mkdir(parents=True, exist_ok=True)

    if not godot_binary.exists():
        print(f"ERROR: Godot binary not found: {godot_binary}", file=sys.stderr)
        return 2
    if not project_path.exists():
        print(f"ERROR: Project path not found: {project_path}", file=sys.stderr)
        return 2

    try:
        selected_lanes = _select_lanes(args.lane, args.profile)
    except ValueError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2

    # When no explicit --lane is given, restrict to lanes that have a duration
    # entry for the active profile.  This prevents preflight from validating
    # scenes that don't exist in the current project (e.g. non-Deck lanes when
    # running --profile steam-deck against the Deck project).
    if not args.lane:
        selected_lanes = [
            lane for lane in selected_lanes if args.profile in lane.durations
        ]
        if not selected_lanes:
            print(f"ERROR: no lanes defined for profile '{args.profile}'", file=sys.stderr)
            return 2

    try:
        capture_lane_ids = _select_capture_lanes(
            selected_lanes,
            args.capture_lane,
            captures_disabled=bool(args.no_captures),
            references_requested=bool(args.reference_dir),
        )
    except ValueError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2

    manifest_path = resolve_benchmark_asset_manifest_path(
        args.asset_manifest,
        repo_root=_repo_root(),
        project_path=project_path,
    )
    project_manifest_path = (project_path / "tests" / "fixtures" / "benchmark_asset_manifest.json").resolve()
    if any(not _lane_supports_asset_override(lane) for lane in selected_lanes):
        if not project_manifest_path.exists():
            print(
                "ERROR: benchmark lanes that ignore --benchmark-asset require the project-local "
                f"manifest at {project_manifest_path}. Run tests/runtime/prepare_synthetic_assets.py --quiet first.",
                file=sys.stderr,
            )
            return 2
        if args.asset_manifest and manifest_path != project_manifest_path:
            print(
                "ERROR: lanes that ignore --benchmark-asset require --asset-manifest to match the "
                f"project-local manifest: {project_manifest_path}",
                file=sys.stderr,
            )
            return 2
    try:
        asset_manifest = load_benchmark_asset_manifest(manifest_path)
    except ValueError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2

    generated_assets: dict[str, str] = {}
    if args.generate_dummy_assets:
        generated_assets = _generate_dummy_assets(project_path, selected_lanes, args.dummy_asset_dir)

    manifest_policy_failures = validate_manifest_lane_policies(
        asset_manifest,
        ((lane.lane_id, lane.scene) for lane in selected_lanes),
    )
    if manifest_policy_failures:
        print("ERROR: benchmark asset manifest policy is incomplete or misleading:", file=sys.stderr)
        for failure in manifest_policy_failures:
            print(f"  - {failure}", file=sys.stderr)
        return 2

    preflight_failures = _validate_suite_dependencies(
        project_path=project_path,
        lanes=selected_lanes,
        asset_manifest=asset_manifest,
        generated_assets=generated_assets,
    )
    if preflight_failures:
        # Issue #669: covers missing res:// dependencies AND fixtures that are present
        # but do not satisfy the splat-count contract the lane declares.
        print(
            "ERROR: benchmark-suite preflight failed; refusing to produce benchmark numbers:",
            file=sys.stderr,
        )
        for failure in preflight_failures:
            print(f"  - {failure}", file=sys.stderr)
        return 2

    # Issue #790: state which producer wrote each fixture BEFORE any number is
    # measured. Preflight proves the fixture is adequate; this says what it is.
    provenance_records = collect_fixture_provenance(
        project_path=project_path,
        lanes=selected_lanes,
        asset_manifest=asset_manifest,
        generated_assets=generated_assets,
    )
    provenance_by_lane = {record["lane_id"]: record for record in provenance_records}
    for record in provenance_records:
        fidelity = ""
        if record["asset_rich_variant_available"] and record["asset_variant"] != VARIANT_CPP_RICH:
            fidelity = " -- NOT the rich C++ fixture this asset can be built at"
        elif record["asset_expected_splat_counts"] and not record["asset_rich_variant_available"]:
            fidelity = " -- maximum available fidelity (no C++ generator exists for it)"
        print(
            f"[suite] fixture lane={record['lane_id']} asset={record['asset_path'] or 'n/a'} "
            f"splats={record['asset_splat_count'] if record['asset_splat_count'] is not None else 'n/a'} "
            f"variant={record['asset_variant']}{fidelity}"
        )

    if args.require_asset_variant:
        variant_failures = evaluate_required_asset_variant(
            provenance_records, args.require_asset_variant
        )
        if variant_failures:
            print(
                f"ERROR: --require-asset-variant={args.require_asset_variant} is not satisfied; "
                "refusing to produce benchmark numbers:",
                file=sys.stderr,
            )
            for failure in variant_failures:
                print(f"  - {failure}", file=sys.stderr)
            print(f"  regenerate the fixtures with: {PLY_PREP_COMMAND}", file=sys.stderr)
            return 2

    lane_results: list[dict[str, Any]] = []
    failed = False
    capture_dir = None if not capture_lane_ids else Path(args.capture_dir).resolve() if args.capture_dir else (output_dir / "captures")
    if capture_dir is not None:
        capture_dir.mkdir(parents=True, exist_ok=True)
    reference_dir = None
    if args.reference_dir and capture_lane_ids:
        reference_dir = Path(args.reference_dir).resolve()
        if not reference_dir.exists():
            print(f"ERROR: reference directory not found: {reference_dir}", file=sys.stderr)
            return 2
    if args.reference_dir and not capture_lane_ids:
        print(
            "ERROR: --reference-dir was provided but no capture lanes are active. "
            "Specify --capture-lane or remove --reference-dir.",
            file=sys.stderr,
        )
        return 2
    for lane in selected_lanes:
        generated_asset_path = generated_assets.get(lane.lane_id, "")
        asset_policy = resolve_lane_asset_policy(
            asset_manifest,
            lane_id=lane.lane_id,
            scene_path=lane.scene,
            generated_asset_path=generated_asset_path if _lane_supports_asset_override(lane) else "",
        )
        asset_override = asset_policy.asset_path
        lane_base_duration = lane.durations.get(args.profile, lane.durations.get("performance", 20.0))
        lane_duration = max(5.0, lane_base_duration * duration_scale)
        if asset_override and not _lane_supports_asset_override(lane):
            print(
                f"[suite] lane={lane.lane_id} ignores --benchmark-asset; skipping asset override."
            )
            asset_override = ""
        print(
            f"[suite] running lane={lane.lane_id} scene={lane.scene} duration={lane_duration:.1f}s "
            f"asset_class={asset_policy.asset_classification} evidence={asset_policy.evidence_role} "
            f"asset_source={asset_policy.asset_source} resource_kind={asset_policy.resource_kind}"
        )
        result = _run_lane(
            godot_binary=godot_binary,
            project_path=project_path,
            profile=args.profile,
            lane=lane,
            duration_scale=duration_scale,
            output_dir=output_dir,
            asset_override=asset_override,
            pass_headless_summary=not args.no_headless_summary,
            benchmark_instancing_mode=args.benchmark_instancing_mode,
            capture_dir=capture_dir if lane.lane_id in capture_lane_ids else None,
            reference_dir=reference_dir if lane.lane_id in capture_lane_ids else None,
            perf_capture=args.perf_capture,
            perf_capture_interval=args.perf_capture_interval,
            perf_capture_max_rows=args.perf_capture_max_rows,
            perf_capture_trace_dump=args.perf_capture_trace_dump,
            timeout_scale=args.timeout_scale,
            timeout_grace=args.timeout_grace,
        )
        result["resolved_asset_path"] = asset_policy.asset_path
        result["asset_resolution_source"] = asset_policy.asset_source
        result["asset_resource_kind"] = asset_policy.resource_kind
        result["asset_classification"] = asset_policy.asset_classification
        result["evidence_role"] = asset_policy.evidence_role
        # Must run after evidence_role is attached: whether "not applicable" is an honest
        # proof_status depends on whether this lane's manifest role claims to be proof.
        _streaming_evidence_fail_closed(result, asset_policy.evidence_role)
        result["asset_policy_notes"] = asset_policy.notes
        # #790: carry the fixture's producer into the lane record, so a stored
        # number can still be attributed to a workload months later.
        lane_provenance = provenance_by_lane.get(lane.lane_id, {})
        result["asset_variant"] = lane_provenance.get("asset_variant", VARIANT_UNDECLARED)
        result["asset_splat_count"] = lane_provenance.get("asset_splat_count")
        result["asset_expected_splat_counts"] = lane_provenance.get(
            "asset_expected_splat_counts", {}
        )
        result["asset_rich_variant_available"] = bool(
            lane_provenance.get("asset_rich_variant_available", False)
        )
        lane_results.append(result)
        score = result.get("score")
        avg_fps = result.get("avg_fps")
        print(
            f"[suite] lane={lane.lane_id} exit={result['exit_code']} "
            f"score={score if score is not None else 'n/a'} avg_fps={avg_fps if avg_fps is not None else 'n/a'} "
            f"source={result.get('summary_source', 'overall')} sync_fb={result.get('sort_sync_fallback_count', 'n/a')} "
            f"route_fb={result.get('sort_total_route_fallback_count', 'n/a')} "
            f"sort_ms={result.get('stage_sort_time_ms', 'n/a')} raster_ms={result.get('stage_raster_time_ms', 'n/a')} "
            f"visible={result.get('node_total_visible_splats_max', result.get('node_visible_splats_max', 'n/a'))} "
            f"gpu_ms={result['gpu_time_frame_ms'] if result.get('gpu_time_frame_ms') is not None else 'n/a'} "
            f"gpu_src={result.get('gpu_frame_time_source', 'n/a')} "
            f"effective_preset={result.get('effective_quality_preset', 'n/a')} "
            f"effective_max_splats={result.get('effective_max_splats', 'n/a')} "
            f"distance_cull={result.get('effective_distance_cull_enabled', 'n/a')} "
            f"stall={result.get('gpu_timeline_stall_count', 'n/a')} "
            f"q_pressure={result.get('streaming_queue_pressure_frames', 'n/a')} "
            f"exec_mode={result.get('instancing_execution_mode', 'n/a')} "
            f"exec_path={result.get('instancing_execution_path', 'n/a')} "
            f"exec_reason={result.get('instancing_execution_reason', 'n/a')}"
        )
        if bool(result.get("proof_required")):
            print(
                f"[suite] lane={lane.lane_id} proof={result.get('proof_status', 'not_applicable')} "
                f"correctness={len(result.get('proof_failures', []))} "
                f"warnings={len(result.get('proof_warnings', []))} "
                f"missing={len(result.get('proof_missing_telemetry', []))}"
            )
        report_valid = isinstance(result.get("report"), dict)
        visible_output_valid = False
        visibility_failure_detail = ""
        cpu_sort_route_detected = False
        cpu_sort_route_uid = ""
        instancing_mode_enforced = args.benchmark_instancing_mode in {"serial", "single_pass"}
        instancing_mode_match = True
        require_gpu_timestamps = _lane_requires_gpu_timestamps(args, lane.lane_id)
        gpu_timing_match = True
        visual_reference_enforced = bool(result.get("reference_dir")) and int(result.get("capture_count") or 0) > 0
        visual_reference_match = True
        proof_valid = bool(result.get("proof_valid", True))
        enforce_no_cpu_sort_route = args.profile == "performance"
        if report_valid:
            visible_output_valid, visibility_failure_detail = _lane_has_visible_output(result["report"])
            if enforce_no_cpu_sort_route:
                cpu_sort_route_detected, cpu_sort_route_uid = _lane_uses_forbidden_cpu_sort_route(result["report"])
            if instancing_mode_enforced:
                instance_count = int(result["report"].get("instance_count", 0))
                if instance_count > 1:
                    actual_mode = _normalize_execution_mode_token(result.get("instancing_execution_mode", ""))
                    instancing_mode_match = actual_mode == args.benchmark_instancing_mode
            if require_gpu_timestamps:
                gpu_time_ms = result.get("gpu_time_frame_ms")
                gpu_timing_match = result.get("gpu_timing_available") is True and gpu_time_ms is not None and gpu_time_ms > 0.0
            if visual_reference_enforced:
                capture_count_for_reference = int(result.get("capture_count") or 0)
                matched = int(result.get("capture_reference_match_count") or 0)
                passed = int(result.get("capture_threshold_pass_count") or 0)
                visual_reference_match = (
                    capture_count_for_reference > 0
                    and matched == capture_count_for_reference
                    and passed == capture_count_for_reference
                )
        lane_valid = (
            int(result["exit_code"]) == 0
            and report_valid
            and visible_output_valid
            and not cpu_sort_route_detected
            and instancing_mode_match
            and gpu_timing_match
            and visual_reference_match
            and proof_valid
        )
        result["report_valid"] = report_valid
        result["visible_output_valid"] = visible_output_valid
        result["cpu_sort_route_enforced"] = enforce_no_cpu_sort_route
        result["cpu_sort_route_detected"] = cpu_sort_route_detected
        result["cpu_sort_route_uid"] = cpu_sort_route_uid
        result["instancing_mode_enforced"] = instancing_mode_enforced
        result["instancing_mode_match"] = instancing_mode_match
        result["gpu_timing_required"] = require_gpu_timestamps
        result["gpu_timing_match"] = gpu_timing_match
        result["visual_reference_enforced"] = visual_reference_enforced
        result["visual_reference_match"] = visual_reference_match
        result["proof_valid"] = proof_valid
        result["lane_valid"] = lane_valid
        lane_failed = not lane_valid
        if lane_failed:
            if bool(result.get("timed_out")):
                print(
                    f"[suite] lane={lane.lane_id} timed out after {result.get('lane_timeout_seconds')}s",
                    file=sys.stderr,
                )
            elif not report_valid:
                print(
                    f"[suite] lane={lane.lane_id} missing/invalid JSON report: {result['json_path']}",
                    file=sys.stderr,
                )
            elif int(result["exit_code"]) == 0 and not visible_output_valid:
                print(
                    f"[suite] lane={lane.lane_id} invalid report: expected visible splats > 0 ({visibility_failure_detail})",
                    file=sys.stderr,
                )
            elif cpu_sort_route_detected:
                print(
                    f"[suite] lane={lane.lane_id} invalid report: CPU sort route detected during performance profile ({cpu_sort_route_uid})",
                    file=sys.stderr,
                )
            elif not instancing_mode_match:
                print(
                    f"[suite] lane={lane.lane_id} invalid report: requested instancing mode "
                    f"{args.benchmark_instancing_mode} but executed {result.get('instancing_execution_mode', 'unknown')}",
                    file=sys.stderr,
                )
            elif not gpu_timing_match:
                print(
                    f"[suite] lane={lane.lane_id} invalid report: GPU timestamps unavailable "
                    f"(source={result.get('gpu_frame_time_source', 'unknown')})",
                    file=sys.stderr,
                )
            elif not visual_reference_match:
                print(
                    f"[suite] lane={lane.lane_id} invalid report: visual references missing or below threshold "
                    f"(matched={result.get('capture_reference_match_count', 0)} passed={result.get('capture_threshold_pass_count', 0)})",
                    file=sys.stderr,
                )
            elif not proof_valid:
                if result.get("proof_status") == "missing_telemetry":
                    print(
                        f"[suite] lane={lane.lane_id} proof telemetry missing: "
                        f"{_proof_issue_summary(result.get('proof_missing_telemetry', []))}",
                        file=sys.stderr,
                    )
                elif result.get("proof_status") == "report_unavailable":
                    print(
                        f"[suite] lane={lane.lane_id} proof contract unavailable: "
                        f"{_proof_issue_summary(result.get('proof_missing_telemetry', []))}",
                        file=sys.stderr,
                    )
                elif result.get("proof_status") is None:
                    # A null proof_status is the fail-closed marker set by
                    # _streaming_evidence_fail_closed, not a contract evaluation, so
                    # proof_failures is empty and the generic branch below would print
                    # "proof correctness failed: none" while the real explanation sat
                    # unread in proof_status_reason.
                    print(
                        f"[suite] lane={lane.lane_id} has no usable proof status: "
                        f"{result.get('proof_status_reason') or 'no reason recorded'}",
                        file=sys.stderr,
                    )
                else:
                    print(
                        f"[suite] lane={lane.lane_id} proof correctness failed: "
                        f"{_proof_issue_summary(result.get('proof_failures', []))}",
                        file=sys.stderr,
                    )
                    if result.get("proof_warnings"):
                        print(
                            f"[suite] lane={lane.lane_id} proof soft warnings: "
                            f"{_proof_issue_summary(result.get('proof_warnings', []))}",
                            file=sys.stderr,
                        )
            elif int(result["exit_code"]) != 0:
                print(
                    f"[suite] lane={lane.lane_id} exited with code {result['exit_code']}: {result['log_path']}",
                    file=sys.stderr,
                )
            failed = True
            if args.fail_fast:
                break
        elif result.get("proof_warnings"):
            print(
                f"[suite] lane={lane.lane_id} proof soft warnings: "
                f"{_proof_issue_summary(result.get('proof_warnings', []))}"
            )

    aggregate_score = _compute_aggregate(args.profile, lane_results)
    require_gpu_timestamps_global = bool(
        args.require_gpu_timestamps
        or args.profile == "parity"
        or any(bool(lane_result.get("gpu_timing_required")) for lane_result in lane_results)
    )

    suite_report = {
        "name": "GodotGS Benchmark Suite",
        "timestamp_utc": datetime.now(timezone.utc).isoformat(timespec="seconds").replace("+00:00", "Z"),
        "profile": args.profile,
        "duration_scale": duration_scale,
        "godot_binary": str(godot_binary),
        "project_path": str(project_path),
        "output_dir": str(output_dir),
        "generate_dummy_assets": bool(args.generate_dummy_assets),
        "dummy_asset_dir": args.dummy_asset_dir,
        "asset_manifest_path": str(manifest_path),
        "asset_manifest_version": asset_manifest.version,
        "proof_contract_version": LARGE_WORLD_PROOF_CONTRACT_VERSION,
        "benchmark_instancing_mode": args.benchmark_instancing_mode,
        "capture_lane_ids": sorted(capture_lane_ids),
        "capture_dir": str(capture_dir) if capture_dir is not None else "",
        "reference_dir": str(reference_dir) if reference_dir is not None else "",
        "require_gpu_timestamps": require_gpu_timestamps_global,
        "require_gpu_timestamps_lanes": [
            lane_result.get("lane_id")
            for lane_result in lane_results
            if bool(lane_result.get("gpu_timing_required"))
        ],
        "aggregate_score": aggregate_score,
        "lane_results": lane_results,
    }

    suite_report_path = output_dir / "benchmark_suite_report.json"
    suite_report_path.write_text(json.dumps(suite_report, indent=2), encoding="utf-8")

    summary_md_path = output_dir / "benchmark_suite_summary.md"
    _write_suite_summary_markdown(summary_md_path, args.profile, aggregate_score, lane_results)

    dashboard_paths: list[str] = []
    if not args.no_dashboard:
        dashboard_paths = _generate_dashboard(suite_report_path, output_dir)
        if dashboard_paths:
            suite_report["dashboard_artifacts"] = dashboard_paths
            suite_report_path.write_text(json.dumps(suite_report, indent=2), encoding="utf-8")

    print(f"[suite] aggregate_score={aggregate_score:.2f}")
    print(f"[suite] report={suite_report_path}")
    print(f"[suite] summary={summary_md_path}")

    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
