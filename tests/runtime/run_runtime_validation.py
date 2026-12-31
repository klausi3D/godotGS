#!/usr/bin/env python3
"""Unified runtime validation runner.

Builds and executes lightweight C++ harnesses alongside GDScript runtime checks.

Examples:
  - Default release-ready profile run:
      python3 tests/runtime/run_runtime_validation.py
  - Blocking streaming GPU gate:
      python3 tests/runtime/run_runtime_validation.py --profile streaming-gpu-ci
  - Profile-based stress lane:
      python3 tests/runtime/run_runtime_validation.py --profile stress-only

Completion-marker contract (T3 / #891, ADR adr-phase1-guard-hardening.md section 4)
-----------------------------------------------------------------------------------

`passed` is NOT the fall-through. A scenario is classified `passed` only when its
output carries a positive completion marker:

    [RUNTIME_PASS] {"scenario": "<registry name>", "assertions": <int>}

emitted by the scenario itself (the harness never synthesises the marker it
checks; GDScript scenarios emit it through tests/runtime/gs_runtime_report.gd).
Classification order is: nonzero exit > [RUNTIME_FAIL] > [RUNTIME_SKIP] >
completion evaluation. Within completion evaluation:

  - A present marker with a malformed payload (not one JSON object per line,
    missing/mistyped fields) is a FAILURE, not a missing-optional.
  - The payload's `scenario` field must equal the registry name of the scenario
    being classified; a mismatch is a FAILURE. This makes the marker
    non-transferable: a copy-pasted emitter cannot vouch for another scenario.
  - More than one [RUNTIME_PASS] line is a FAILURE (duplicate/ambiguous claim).
  - `assertions == 0` is a FAILURE unless the payload also carries a
    `no_assertions_reason` string AND the scenario has an unexpired entry in the
    `zero_assertion_allowlist` of runtime_scenarios.json (quarantine-manifest
    shape: scenario, reason, issue_url, owner, expires_utc). The allowlist
    fails in both directions: an entry whose scenario reports `assertions > 0`
    fails as STALE and must be removed in the same change that made the
    scenario assert again; an EXPIRED entry fails config validation at load on
    every run (not only runs that select the exempted scenario) and no longer
    exempts. Unknown scenario names in the allowlist fail config validation
    (membership is pinned).
  - A missing [RUNTIME_PASS] marker fails C++ and GDScript runs by default.
    An explicitly advisory profile (fail_on_skip=false, no required renderer
    proof) retains the counted `no_completion_marker` status unless invoked
    with --fail-on-skip. Allowing explicit skips cannot waive completion.

Before rollout the ADR section 4.6 evidence below is still required. Strict
enforcement covers headless-ci, streaming-gpu-ci and release-ci, so each
would leave the advisory phase. A missing report contributes no evidence.
Check each report's test list and total against the selection at its commit.

Soak criterion for the fail-closed flip (ADR section 4.6, settled Q4) -- measured
over the per-profile report artifacts preserved by CI (distinct --report-path
per invocation in baseline_qa.yml; release_ci_runtime.yml already
uploads its own):

  1. Per-profile completeness: 5 consecutive runs of each CI-invoked profile
     (headless-ci, streaming-gpu-ci, release-ci) whose preserved report shows
     `summary["no_completion_marker"] == 0` and a completion marker recorded
     for every scenario that profile selected.
  2. Union coverage: the soaked profiles and gs-combined-1 (which alone
     selects its two variants) must between them select all GDS_TESTS
     scenarios. _validate_every_scenario_has_a_ci_profile() checks this at
     config load and names any orphaned scenario.

The two C++ scenarios run in no CI lane (--skip-cpp is universal); their arming
evidence is a recorded run without --skip-cpp produced by the flip PR itself
(ADR section 4.6.2), never the soak.

Assertion minimums (#891, #914 amendment A1): `minimum_assertions` of
runtime_scenarios.json holds a coarse minimum per scenario, about half of the
lowest count of recent clean CI runs, because exact counts vary between clean
runs. A scenario that passes with fewer assertions fails. A new scenario needs an
entry. The contract test compares the list with the immutable review base: a
lower minimum needs a new record in `minimum_assertions_lowered`.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import shlex
import stat
import subprocess
import struct
import sys
import time
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, Iterable, List, Optional

ROOT = Path(__file__).resolve().parents[2]
RUNTIME_DIR = ROOT / "tests" / "runtime"
BUILD_DIR = RUNTIME_DIR / "build"
SYNTHETIC_ASSET_PREP_SCRIPT = RUNTIME_DIR / "prepare_synthetic_assets.py"

if str(RUNTIME_DIR) not in sys.path:
    sys.path.insert(0, str(RUNTIME_DIR))

from prepare_synthetic_assets import (
    ASSET_MIN_SPLAT_COUNTS,
    FIXTURE_REFERENCE_RE,
    fixture_references_in,
)

# One shared matcher (prepare_synthetic_assets.FIXTURE_REFERENCE_RE): the guard
# that reads these references and the floors they are checked against have to
# agree on what a reference looks like.
RUNTIME_FIXTURE_REFERENCE_RE = FIXTURE_REFERENCE_RE

SKIP_MARKER = "[RUNTIME_SKIP]"
FAIL_MARKER = "[RUNTIME_FAIL]"
METRICS_MARKER = "[RUNTIME_METRICS]"
# T3 (#891): the positive completion marker. See the module docstring for the
# full contract; emitted by scenarios via tests/runtime/gs_runtime_report.gd.
PASS_MARKER = "[RUNTIME_PASS]"
# Retained only for advisory runs. Required runs count a missing marker once, as failed.
NO_COMPLETION_MARKER_STATUS = "no_completion_marker"
# Names the report shape for the release candidate gate (check_renderer_release_gates.py).
REPORT_SCHEMA = "godotgs-runtime-validation/1"
DEFAULT_SCENARIO_CONFIG = RUNTIME_DIR / "runtime_scenarios.json"

# #787: how many trailing output lines a non-passing scenario contributes to the summary.
# Fatal engine traps print their diagnostic last, so the tail is the load-bearing part.
OUTPUT_TAIL_LINES = 40
# What the engine prints when GPU memory is given back on the wrong thread, or never (#1858). The report counts these lines in
# the whole output of a scene, whatever its status; the nightly step for the separate render thread fails for them.
GPU_RELEASE_ERRORS = re.compile(r"can only be called from the render thread|\bRIDs? of type .* (?:was|were) leaked")

# #787: exit codes the harness synthesizes itself when the child never reported one -- a
# timeout (124) or a failure to launch (127). Those results legitimately carry a reason with
# no captured output, so the "a failed scenario must retain its tail" rule must not apply to
# them or every silent timeout would be reported as a schema violation.
HARNESS_SYNTHESIZED_EXIT_CODES = frozenset({124, 127})


@dataclass
class TestResult:
    name: str
    command: List[str]
    duration: float
    exit_code: int
    stdout: str
    stderr: str
    status: str = "failed"
    reasons: List[str] = field(default_factory=list)
    metrics: Dict[str, object] = field(default_factory=dict)
    # T3 (#891): what the completion evaluation observed. Always serialised so
    # the soak can read marker presence and assertion counts out of the report.
    completion: Dict[str, object] = field(default_factory=dict)

    @property
    def success(self) -> bool:
        return self.status == "passed"

    def gpu_release_errors(self) -> List[str]:
        return [line.strip() for line in f"{self.stdout}\n{self.stderr}".splitlines()
                if GPU_RELEASE_ERRORS.search(line)]

    def output_tail(self, max_lines: int = OUTPUT_TAIL_LINES) -> List[str]:
        """Last lines of the scenario's combined output, for non-passing runs.

        #787: a scenario that dies on a fatal engine trap prints the diagnostic that names
        the defect (e.g. `FATAL: Index i = N is out of bounds (size = M)`) immediately before
        aborting -- but the summary only ever serialised `reasons`, and on a crash `reasons`
        falls back to the FIRST non-empty stderr line, which is a benign startup warning.
        The nightly GPU streaming crash therefore reported "Can't create an accessibility
        driver" for a fatal out-of-bounds write, and the message identifying the real fault
        was captured and then thrown away. Keep the TAIL, where fatal errors actually land.
        """
        if self.success:
            return []
        combined = f"{self.stdout}\n{self.stderr}"
        lines = [line.rstrip() for line in combined.splitlines() if line.strip()]
        return lines[-max_lines:]


@dataclass(frozen=True)
class GodotRunConfig:
    binary: str
    mode: str
    timeout: int
    extra_args: tuple[str, ...]
    fail_on_skip: bool
    allow_skip_tests: tuple[str, ...]
    project_path: Optional[Path]
    require_completion: bool = False


@dataclass(frozen=True)
class CppBuildConfig:
    link_mode: str
    include_dirs: tuple[Path, ...] = ()
    compile_flags: tuple[str, ...] = ()
    link_flags: tuple[str, ...] = ()


@dataclass(frozen=True)
class ScenarioFixtureContract:
    source: Path
    fixtures: tuple[str, ...]


CPP_TESTS: Dict[str, Path] = {
    "Runtime Modifications": RUNTIME_DIR / "test_runtime_modifications.cpp",
    "Animation Persistence": RUNTIME_DIR / "test_animation_persistence.cpp",
}

GDS_TESTS: Dict[str, Path] = {
    "Interactive State": RUNTIME_DIR / "test_interactive_state.gd",
    "HLOD Streaming Stress": RUNTIME_DIR / "test_hlod_streaming_stress.gd",
    "Engine Capability Sanity": RUNTIME_DIR / "test_engine_capabilities.gd",
    "Scene Effector Runtime Controls": RUNTIME_DIR / "test_scene_effector_runtime_controls.gd",
    "Steady Effector Push On Splats": RUNTIME_DIR / "test_splat_effector_push.gd",
    "World Streaming Gate": RUNTIME_DIR / "test_world_streaming_gate.gd",
    "Streaming GPU Tier Budget Contract": RUNTIME_DIR / "test_streaming_gpu_tier_budget_contract.gd",
    "Canonical Node Asset Render": RUNTIME_DIR / "test_canonical_node_asset_render.gd",
    "Data Flow Recent Window": RUNTIME_DIR / "test_data_flow_recent_window.gd",
    "Pipeline Trace Freshness": RUNTIME_DIR / "test_pipeline_trace_freshness.gd",
    "Monitor Lifecycle Hardening": RUNTIME_DIR / "test_monitor_lifecycle_hardening.gd",
    "Resident HLOD Main View": RUNTIME_DIR / "test_hlod_resident_main_view.gd",
    "Streamed HLOD Resize Views": RUNTIME_DIR / "test_hlod_streamed_resize_views.gd",
    "Streamed HLOD Live Output": RUNTIME_DIR / "test_hlod_resize_live_output.gd",
    "Streamed HLOD Changing Resolution": RUNTIME_DIR / "test_hlod_changing_resolution.gd",
    "Moving Nodes On HLOD Route": RUNTIME_DIR / "test_hlod_moving_nodes.gd",
    "Animated Splat Regions": RUNTIME_DIR / "test_splat_region_animation.gd",
    "Splat Color Grading": RUNTIME_DIR / "test_splat_color_grading.gd",
    "Splats Follow Physics Interpolation": RUNTIME_DIR / "test_splat_physics_interpolation.gd",
    "Wind Pushes Splats Into View": RUNTIME_DIR / "test_splat_wind_edge.gd",
    "Splat World Change": RUNTIME_DIR / "test_splat_world_change.gd",
    "Splat Worlds And Effectors Follow Physics Interpolation": RUNTIME_DIR / "test_world_effector_physics_interpolation.gd",
    "Splat Objects At Rest": RUNTIME_DIR / "test_splat_rest_cost.gd",
    "Splat Shadows In An Omni Lamp": RUNTIME_DIR / "test_splat_omni_shadow_faces.gd",
    "Splat Shadows Follow Light Energy": RUNTIME_DIR / "test_splat_shadow_light_energy.gd",
    "Splat Normals In Sunlight": RUNTIME_DIR / "test_splat_normals_lighting.gd",
    "Splat Light Matches Meshes": RUNTIME_DIR / "test_splat_light_linear.gd",
    "Flat Splat Projection": RUNTIME_DIR / "test_flat_splat_projection.gd",
    "Transparent Objects And Splats": RUNTIME_DIR / "test_splat_transparent_order.gd",
    "Standalone Object Replacement": RUNTIME_DIR / "test_standalone_object_replacement.gd",
    "Early Standalone Object Replacement": RUNTIME_DIR / "test_standalone_object_replacement_early.gd",
    "Standalone Atlas Replacement": RUNTIME_DIR / "test_standalone_atlas_replacement.gd",
    "Standalone Atlas Regrow": RUNTIME_DIR / "test_standalone_atlas_regrow.gd",
    "Standalone Atlas Same Size": RUNTIME_DIR / "test_standalone_atlas_same_size.gd",
    "Shared Asset Packed Projection": RUNTIME_DIR / "test_shared_asset_packed_projection.gd",
    "Object Screen Coverage Unthinned": RUNTIME_DIR / "test_object_screen_coverage_unthinned.gd",
    "Object Screen Return": RUNTIME_DIR / "test_object_screen_return.gd",
    "GS Combined Occluder Geometry": RUNTIME_DIR / "test_gs_combined_1_occluders.gd",
    "Splat Collision": RUNTIME_DIR / "test_splat_collision.gd",
    "Splat World Collision": RUNTIME_DIR / "test_splat_world_collision.gd",
    "Splat World Collision Jolt": RUNTIME_DIR / "test_splat_world_collision_jolt.gd",
    "Imported Splat Sources Survive Scene Save": RUNTIME_DIR / "test_imported_source_overwrite.gd",
    "Quality Preset Undo": RUNTIME_DIR / "test_quality_preset_undo.gd",
    "World Export Fails Loudly": RUNTIME_DIR / "test_world_export_exit_code.gd",
    "World Import Tries Again After A Full Disk": RUNTIME_DIR / "test_world_import_retry.gd",
    "Old World Imports Survive An Upgrade": RUNTIME_DIR / "test_world_upgrade.gd",
    "GS-COMBINED-1 Variant A": RUNTIME_DIR / "test_gs_combined_1_variant_a.gd",
    "GS-COMBINED-1 Variant B": RUNTIME_DIR / "test_gs_combined_1_variant_b.gd",
}

# COR-S2A-009: migrated positive native main-view acceptance is mandatory in
# these existing GPU lanes. This does not flip the legacy completion ladder.
HLOD_MAIN_VIEW_SCENARIO = "Resident HLOD Main View"
HLOD_RESIZE_VIEWS_SCENARIO = "Streamed HLOD Resize Views"
HLOD_LIVE_OUTPUT_SCENARIO = "Streamed HLOD Live Output"
HLOD_CHANGING_RESOLUTION_SCENARIO = "Streamed HLOD Changing Resolution"
HLOD_MOVING_NODES_SCENARIO = "Moving Nodes On HLOD Route"
ANIMATED_REGIONS_SCENARIO = "Animated Splat Regions"
COLOR_GRADING_SCENARIO = "Splat Color Grading"
PHYSICS_INTERPOLATION_SCENARIO = "Splats Follow Physics Interpolation"
WORLD_CHANGE_SCENARIO = "Splat World Change"
WORLD_EFFECTOR_INTERPOLATION_SCENARIO = "Splat Worlds And Effectors Follow Physics Interpolation"
WIND_EDGE_SCENARIO = "Wind Pushes Splats Into View"
EFFECTOR_PUSH_SCENARIO = "Steady Effector Push On Splats"
REST_COST_SCENARIO = "Splat Objects At Rest"
OMNI_SHADOW_SCENARIO = "Splat Shadows In An Omni Lamp"
SHADOW_ENERGY_SCENARIO = "Splat Shadows Follow Light Energy"
NORMALS_SCENARIO = "Splat Normals In Sunlight"
LIGHT_LINEAR_SCENARIO = "Splat Light Matches Meshes"
FLAT_SPLAT_SCENARIO = "Flat Splat Projection"
TRANSPARENT_ORDER_SCENARIO = "Transparent Objects And Splats"
OBJECT_REPLACEMENT_SCENARIO = "Standalone Object Replacement"
EARLY_OBJECT_REPLACEMENT_SCENARIO = "Early Standalone Object Replacement"
ATLAS_REPLACEMENT_SCENARIO = "Standalone Atlas Replacement"
ATLAS_REGROW_SCENARIO = "Standalone Atlas Regrow"
ATLAS_SAME_SIZE_SCENARIO = "Standalone Atlas Same Size"
PACKED_PROJECTION_SCENARIO = "Shared Asset Packed Projection"
OBJECT_COVERAGE_SCENARIO = "Object Screen Coverage Unthinned"
OBJECT_RETURN_SCENARIO = "Object Screen Return"
WORLD_UPGRADE_SCENARIO = "Old World Imports Survive An Upgrade"
WORLD_STREAMING_GATE_SCENARIO = "World Streaming Gate"
HLOD_STREAMING_STRESS_SCENARIO = "HLOD Streaming Stress"
HLOD_REQUIRED_PROFILES = ("streaming-gpu-ci", "release-ci")
HLOD_MAIN_VIEW_PROJECT = RUNTIME_DIR / "hlod_main_view_project"

# Physics needs a project: without one, "godot --script" runs inside the project manager, which turns physics off. These
# scenarios always use their own, because its settings (the physics engine) are part of what they test.
PHYSICS_SCENARIO_PROJECTS: Dict[str, Path] = {
    "Splat Collision": RUNTIME_DIR / "splat_collision_project",
    "Splat World Collision": RUNTIME_DIR / "splat_collision_project",
    "Splat World Collision Jolt": RUNTIME_DIR / "splat_collision_jolt_project",
}

# GS-COMBINED-1 hard gate (docs/architecture/adr-one-route-many-producers.md section 9).
# The scenario script only captures a record; gs_combined_1_verdict.py decides, and a
# scenario passes only when the gate is met (every assertion live-pass, nothing blocked).
GS_COMBINED_1_SCENARIOS = {"GS-COMBINED-1 Variant A": "A", "GS-COMBINED-1 Variant B": "B"}
# The harness's CPU occlusion test on its own, headless: it judges no image.
GS_COMBINED_1_OCCLUDERS = "GS Combined Occluder Geometry"
GS_COMBINED_1_PROFILE = "gs-combined-1"
# The profiles that CI runs. Together they must select every GDScript scenario.
CI_PROFILES = ("headless-ci", *HLOD_REQUIRED_PROFILES, GS_COMBINED_1_PROFILE)
GS_COMBINED_1_PROJECT = RUNTIME_DIR / "gs_combined_1_project"
GS_COMBINED_1_VERDICT = RUNTIME_DIR / "gs_combined_1_verdict.py"
GS_COMBINED_1_GPU_STATE = RUNTIME_DIR / "gs_combined_1_gpu_state.py"
GS_COMBINED_1_EXPECTATIONS = RUNTIME_DIR / "gs_combined_1_expectations.json"
GS_COMBINED_1_OUTPUT = BUILD_DIR / "gs_combined_1"

# Explicit dependency policy for every registered runtime scenario. Empty tuples
# are deliberate fixture-free declarations, not an inferred absence. A scenario
# that obtains a fixture through a helper or constructs its resource path still
# declares that fixture here. Completeness and direct-reference drift are checked
# by _validate_scenario_fixture_contracts().
SCENARIO_FIXTURE_CONTRACTS: Dict[str, ScenarioFixtureContract] = {
    "C++: Runtime Modifications": ScenarioFixtureContract(
        CPP_TESTS["Runtime Modifications"], ()
    ),
    "C++: Animation Persistence": ScenarioFixtureContract(
        CPP_TESTS["Animation Persistence"], ()
    ),
    "GDScript: Interactive State": ScenarioFixtureContract(
        GDS_TESTS["Interactive State"], ()
    ),
    "GDScript: HLOD Streaming Stress": ScenarioFixtureContract(
        GDS_TESTS["HLOD Streaming Stress"], ()
    ),
    "GDScript: Engine Capability Sanity": ScenarioFixtureContract(
        GDS_TESTS["Engine Capability Sanity"], ()
    ),
    "GDScript: Scene Effector Runtime Controls": ScenarioFixtureContract(
        GDS_TESTS["Scene Effector Runtime Controls"],
        ("res://tests/fixtures/test_splats.ply",),
    ),
    "GDScript: World Streaming Gate": ScenarioFixtureContract(
        GDS_TESTS["World Streaming Gate"],
        ("res://tests/fixtures/test_splats.ply",),
    ),
    "GDScript: Streaming GPU Tier Budget Contract": ScenarioFixtureContract(
        GDS_TESTS["Streaming GPU Tier Budget Contract"], ()
    ),
    "GDScript: Canonical Node Asset Render": ScenarioFixtureContract(
        GDS_TESTS["Canonical Node Asset Render"],
        ("res://tests/fixtures/test_splats.ply",),
    ),
    "GDScript: Data Flow Recent Window": ScenarioFixtureContract(
        GDS_TESTS["Data Flow Recent Window"],
        ("res://tests/fixtures/test_splats.ply",),
    ),
    "GDScript: Pipeline Trace Freshness": ScenarioFixtureContract(
        GDS_TESTS["Pipeline Trace Freshness"],
        ("res://tests/fixtures/test_splats.ply",),
    ),
    "GDScript: Monitor Lifecycle Hardening": ScenarioFixtureContract(
        GDS_TESTS["Monitor Lifecycle Hardening"], ()
    ),
    "GDScript: Resident HLOD Main View": ScenarioFixtureContract(
        GDS_TESTS["Resident HLOD Main View"], ()
    ),
    "GDScript: Streamed HLOD Resize Views": ScenarioFixtureContract(
        GDS_TESTS["Streamed HLOD Resize Views"], ()
    ),
    "GDScript: Streamed HLOD Live Output": ScenarioFixtureContract(
        GDS_TESTS["Streamed HLOD Live Output"], ()
    ),
    "GDScript: Streamed HLOD Changing Resolution": ScenarioFixtureContract(
        GDS_TESTS["Streamed HLOD Changing Resolution"], ()
    ),
    "GDScript: GS Combined Occluder Geometry": ScenarioFixtureContract(
        GDS_TESTS["GS Combined Occluder Geometry"], ()
    ),
    "GDScript: Splat Collision": ScenarioFixtureContract(
        GDS_TESTS["Splat Collision"], ()
    ),
    "GDScript: Splat World Collision": ScenarioFixtureContract(
        GDS_TESTS["Splat World Collision"], ()
    ),
    "GDScript: Splat World Collision Jolt": ScenarioFixtureContract(
        GDS_TESTS["Splat World Collision Jolt"], ()
    ),
    "GDScript: Moving Nodes On HLOD Route": ScenarioFixtureContract(
        GDS_TESTS["Moving Nodes On HLOD Route"], ()
    ),
    "GDScript: Animated Splat Regions": ScenarioFixtureContract(
        GDS_TESTS["Animated Splat Regions"], ()
    ),
    "GDScript: Splat Color Grading": ScenarioFixtureContract(
        GDS_TESTS[COLOR_GRADING_SCENARIO], ()
    ),
    "GDScript: Splats Follow Physics Interpolation": ScenarioFixtureContract(
        GDS_TESTS["Splats Follow Physics Interpolation"], ()
    ),
    "GDScript: Splat World Change": ScenarioFixtureContract(
        GDS_TESTS["Splat World Change"], ()
    ),
    "GDScript: Splat Worlds And Effectors Follow Physics Interpolation": ScenarioFixtureContract(
        GDS_TESTS["Splat Worlds And Effectors Follow Physics Interpolation"], ()
    ),
    "GDScript: Wind Pushes Splats Into View": ScenarioFixtureContract(
        GDS_TESTS["Wind Pushes Splats Into View"], ()
    ),
    "GDScript: Steady Effector Push On Splats": ScenarioFixtureContract(
        GDS_TESTS[EFFECTOR_PUSH_SCENARIO], ()
    ),
    "GDScript: Splat Objects At Rest": ScenarioFixtureContract(
        GDS_TESTS["Splat Objects At Rest"], ()
    ),
    "GDScript: Splat Shadows In An Omni Lamp": ScenarioFixtureContract(
        GDS_TESTS["Splat Shadows In An Omni Lamp"], ()
    ),
    "GDScript: Splat Shadows Follow Light Energy": ScenarioFixtureContract(
        GDS_TESTS["Splat Shadows Follow Light Energy"], ()
    ),
    "GDScript: Splat Normals In Sunlight": ScenarioFixtureContract(
        GDS_TESTS["Splat Normals In Sunlight"], ()
    ),
    "GDScript: Splat Light Matches Meshes": ScenarioFixtureContract(
        GDS_TESTS["Splat Light Matches Meshes"], ()
    ),
    "GDScript: Flat Splat Projection": ScenarioFixtureContract(
        GDS_TESTS["Flat Splat Projection"], ()
    ),
    "GDScript: Transparent Objects And Splats": ScenarioFixtureContract(
        GDS_TESTS["Transparent Objects And Splats"], ()
    ),
    "GDScript: Standalone Object Replacement": ScenarioFixtureContract(
        GDS_TESTS["Standalone Object Replacement"], ()
    ),
    "GDScript: Early Standalone Object Replacement": ScenarioFixtureContract(
        GDS_TESTS["Early Standalone Object Replacement"], ()
    ),
    "GDScript: Standalone Atlas Replacement": ScenarioFixtureContract(
        GDS_TESTS["Standalone Atlas Replacement"], ()
    ),
    "GDScript: Standalone Atlas Regrow": ScenarioFixtureContract(
        GDS_TESTS["Standalone Atlas Regrow"], ()
    ),
    "GDScript: Standalone Atlas Same Size": ScenarioFixtureContract(
        GDS_TESTS["Standalone Atlas Same Size"], ()
    ),
    "GDScript: Shared Asset Packed Projection": ScenarioFixtureContract(
        GDS_TESTS["Shared Asset Packed Projection"], ()
    ),
    "GDScript: Object Screen Coverage Unthinned": ScenarioFixtureContract(
        GDS_TESTS["Object Screen Coverage Unthinned"], ()
    ),
    "GDScript: Object Screen Return": ScenarioFixtureContract(
        GDS_TESTS["Object Screen Return"], ()
    ),
    # Its editor project (imported_source_editor_project/) writes every source file from fixed seeds.
    "GDScript: Imported Splat Sources Survive Scene Save": ScenarioFixtureContract(
        GDS_TESTS["Imported Splat Sources Survive Scene Save"], ()
    ),
    # The editor plugin in a disposable copy of preset_editor_project creates its own nodes.
    "GDScript: Quality Preset Undo": ScenarioFixtureContract(
        GDS_TESTS["Quality Preset Undo"], ()
    ),
    # Writes its worlds itself; its project is world_export_project/.
    "GDScript: World Export Fails Loudly": ScenarioFixtureContract(
        GDS_TESTS["World Export Fails Loudly"], ()
    ),
    # The same: worlds of its own in a copy of world_export_project/.
    "GDScript: World Import Tries Again After A Full Disk": ScenarioFixtureContract(
        GDS_TESTS["World Import Tries Again After A Full Disk"], ()
    ),
    # Writes its worlds itself; its editor project is world_upgrade_editor_project/.
    "GDScript: Old World Imports Survive An Upgrade": ScenarioFixtureContract(
        GDS_TESTS["Old World Imports Survive An Upgrade"], ()
    ),
    # Content is generated in-process from a fixed seed (gs_combined_1_content.gd).
    "GDScript: GS-COMBINED-1 Variant A": ScenarioFixtureContract(
        GDS_TESTS["GS-COMBINED-1 Variant A"], ()
    ),
    "GDScript: GS-COMBINED-1 Variant B": ScenarioFixtureContract(
        GDS_TESTS["GS-COMBINED-1 Variant B"], ()
    ),
}


def ensure_build_dir() -> None:
    BUILD_DIR.mkdir(parents=True, exist_ok=True)


def _asset_consumer_project_roots() -> "tuple[Path, ...]":
    """The project roots the fixture floor check actually validates.

    Read from prepare_synthetic_assets rather than restated here: a second copy
    of that tuple would drift the moment one side gained a root, and a stale
    copy in a guard is worse than no guard. Imported lazily, because this module
    otherwise talks to that script only as a subprocess.
    """
    import importlib.util

    spec = importlib.util.spec_from_file_location(
        "_prepare_synthetic_assets", SYNTHETIC_ASSET_PREP_SCRIPT
    )
    if spec is None or spec.loader is None:
        raise RuntimeError(
            f"cannot read the fixture floor roots from {SYNTHETIC_ASSET_PREP_SCRIPT}"
        )
    module = importlib.util.module_from_spec(spec)
    # Register before exec: the target module defines dataclasses, and
    # @dataclass resolves its own __module__ through sys.modules.
    sys.modules.setdefault(spec.name, module)
    spec.loader.exec_module(module)
    return tuple(module.ASSET_CONSUMER_PROJECT_ROOTS)


def ensure_synthetic_assets(godot_binary: str) -> None:
    if not SYNTHETIC_ASSET_PREP_SCRIPT.is_file():
        raise RuntimeError(
            f"Missing synthetic asset prep script: {SYNTHETIC_ASSET_PREP_SCRIPT.relative_to(ROOT)}"
        )

    command = [
        sys.executable,
        str(SYNTHETIC_ASSET_PREP_SCRIPT),
        "--quiet",
        "--require-asset-floors",
        "--godot-binary",
        godot_binary,
    ]
    print(f"[runtime] Preparing synthetic assets: {_format_command(command)}")
    try:
        completed = subprocess.run(
            command,
            check=False,
            capture_output=True,
            text=True,
            cwd=ROOT,
        )
    except (OSError, PermissionError) as exc:
        raise RuntimeError(f"Synthetic asset prep failed to launch: {type(exc).__name__}: {exc}") from exc

    # Echo prep output on success too: under --quiet the only thing it prints is
    # the low-fidelity warning (#790), and a warning nobody sees is not a warning.
    for line in (completed.stdout or "").splitlines():
        if line.strip():
            print(line)

    if completed.returncode != 0:
        stdout = completed.stdout or ""
        stderr = completed.stderr or ""
        _replay_captured_output("synthetic asset prep", stdout, stderr)
        # The one-line detail that reaches the summary is the LAST stderr line
        # when there is stderr -- an uncaught exception is there, not in the
        # banner -- and otherwise the prep's own first line of complaint. stderr
        # wins because stdout can open with a notice that is not the cause (the
        # prep's low-fidelity warning, #969 review). This runner always passes
        # --godot-binary, so the prep's first stdout line on failure is its cause
        # ("C++ generation exited ...", "runtime fixture floor check failed"),
        # and its last is remediation advice. The replay above carries the rest.
        detail = (
            _last_non_empty_line(stderr)
            or _first_non_empty_line(stdout)
            or f"exit code {completed.returncode}"
        )
        raise RuntimeError(f"Synthetic asset prep failed: {detail}")


def _parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Run Gaussian runtime validation harnesses.")
    parser.add_argument(
        "--godot-binary",
        default=os.environ.get("GODOT_BINARY", "godot"),
        help="Path to Godot binary (default: GODOT_BINARY env or 'godot').",
    )
    parser.add_argument(
        "--gd-mode",
        choices=("headless", "non-headless", "windows-vulkan", "gpu-vulkan"),
        default=None,
        help=(
            "Override the profile-selected Godot runtime mode. "
            "Defaults to the selected profile's gd_mode, otherwise GS_RUNTIME_GD_MODE."
        ),
    )
    parser.add_argument(
        "--project-path",
        default=None,
        help="Optional project path passed as '--path <dir>' for GDScript runs.",
    )
    parser.add_argument(
        "--godot-arg",
        action="append",
        default=[],
        help="Extra Godot argument (repeatable).",
    )
    parser.add_argument(
        "--gd-timeout",
        type=int,
        default=300,
        help="Timeout in seconds for each GDScript runtime test.",
    )
    parser.add_argument(
        "--cpp-timeout",
        type=int,
        default=300,
        help="Timeout in seconds for each compiled C++ harness.",
    )
    parser.add_argument(
        "--cpp-link-mode",
        choices=("standalone", "module-linked"),
        default=os.environ.get("GS_RUNTIME_CPP_LINK_MODE", "standalone"),
        help=(
            "C++ harness link mode. 'standalone' keeps mock-only harness behavior. "
            "'module-linked' requires --cpp-build-manifest."
        ),
    )
    parser.add_argument(
        "--cpp-build-manifest",
        default=None,
        help=(
            "Path to JSON manifest for module-linked C++ harness builds "
            "(include_dirs, compile_flags, link_flags)."
        ),
    )
    parser.add_argument("--skip-cpp", action="store_true", help="Skip C++ harnesses.")
    parser.add_argument("--skip-gd", action="store_true", help="Skip GDScript runtime harnesses.")
    parser.add_argument(
        "--scenario-config",
        default=str(DEFAULT_SCENARIO_CONFIG),
        help=(
            "Path to runtime scenario configuration JSON file "
            f"(default: {DEFAULT_SCENARIO_CONFIG.relative_to(ROOT)})."
        ),
    )
    parser.add_argument(
        "--report-path",
        default=str(RUNTIME_DIR / "runtime_validation_report.json"),
        help="Path to write the JSON validation report (default: tests/runtime/runtime_validation_report.json).",
    )
    parser.add_argument(
        "--profile",
        default=None,
        help="Runtime scenario profile name (from --scenario-config).",
    )
    parser.add_argument(
        "--list-profiles",
        action="store_true",
        help="List available runtime scenario profiles and exit.",
    )
    parser.add_argument(
        "--gd-script",
        action="append",
        default=[],
        help=(
            "Run only the specified GDScript runtime path (relative to repo root). "
            "Repeatable."
        ),
    )
    parser.add_argument(
        "--gd-test",
        action="append",
        default=[],
        help=(
            "Run only named GDScript runtime tests from profile/config (repeatable). "
            "Mutually exclusive with --gd-script."
        ),
    )
    parser.add_argument(
        "--cpp-test",
        action="append",
        default=[],
        help="Run only named C++ runtime harness tests from profile/config (repeatable).",
    )
    parser.add_argument(
        "--fail-on-skip",
        action="store_true",
        help="Treat runtime skip markers and missing completion markers as failures.",
    )
    parser.add_argument(
        "--allow-skips",
        action="store_true",
        help="Allow explicit runtime skips. Required profiles still need completion for other scenarios.",
    )
    parser.add_argument(
        "--allow-skip-test",
        action="append",
        default=[],
        help=(
            "Allow listed runtime tests to skip without failing, even when --fail-on-skip is set. "
            "Repeatable."
        ),
    )
    args = parser.parse_args()
    valid_cpp_link_modes = {"standalone", "module-linked"}
    if args.cpp_link_mode not in valid_cpp_link_modes:
        parser.error(
            "Invalid --cpp-link-mode '{mode}'. Expected one of: {valid}.".format(
                mode=args.cpp_link_mode,
                valid=", ".join(sorted(valid_cpp_link_modes)),
            )
        )
    if args.fail_on_skip and args.allow_skips:
        parser.error("Use only one of --fail-on-skip or --allow-skips.")
    if args.gd_script and args.gd_test:
        parser.error("Use only one of --gd-script or --gd-test.")
    return args


def _extract_marker_reasons(output: str, marker: str) -> List[str]:
    reasons: List[str] = []
    for raw_line in output.splitlines():
        line = raw_line.strip()
        idx = line.find(marker)
        if idx == -1:
            continue
        reason = line[idx + len(marker):].strip(" :-")
        reasons.append(reason if reason else line)
    return reasons


def _coerce_text(value: object) -> str:
    if value is None:
        return ""
    if isinstance(value, bytes):
        return value.decode("utf-8", errors="replace")
    return str(value)


def _first_non_empty_line(text: str) -> Optional[str]:
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if line:
            return line
    return None


def _last_non_empty_line(text: str) -> Optional[str]:
    """The last non-blank line, which is where a Python traceback keeps its point.

    `Traceback (most recent call last):` is the FIRST line of an uncaught
    exception and says nothing; the exception and its message are the last
    (#934 review, #969 review).
    """
    for raw_line in reversed(text.splitlines()):
        line = raw_line.strip()
        if line:
            return line
    return None


def _replay_captured_output(label: str, stdout: str, stderr: str) -> None:
    """Print what a failed child actually said, both streams, bounded.

    A one-line summary is the wrong half of most failures this harness reports:
    the fixture-floor report names the fixture and its actual/required counts on
    the lines AFTER its heading, the prep's other diagnostics put the cause and the
    regeneration command there too, and a traceback puts its banner first. The
    diagnosis is in the body, so the body is replayed.
    """
    for stream_name, stream in (("stdout", stdout), ("stderr", stderr)):
        if not stream.strip():
            continue
        lines = stream.strip().splitlines()
        clipped = lines[-OUTPUT_TAIL_LINES:]
        elided = len(lines) - len(clipped)
        print(f"[runtime] {label} {stream_name}:")
        if elided > 0:
            print(f"    ... {elided} earlier line(s) omitted ...")
        for line in clipped:
            print(f"    {line}")


def _extract_metrics_payload(output: str) -> Dict[str, object]:
    metrics: Dict[str, object] = {}
    for raw_line in output.splitlines():
        marker_index = raw_line.find(METRICS_MARKER)
        if marker_index == -1:
            continue
        payload = raw_line[marker_index + len(METRICS_MARKER):].strip()
        if not payload:
            continue
        try:
            parsed = json.loads(payload)
        except json.JSONDecodeError:
            continue
        if isinstance(parsed, dict):
            metrics = parsed
    return metrics


def _extract_completion_payloads(output: str) -> List[str]:
    """Raw payload text of every line that BEGINS with [RUNTIME_PASS].

    Codex review (PR #915 round 1): unlike the FAIL/SKIP extractors, which only
    make a run stricter when they over-match, this extractor mints a positive
    completion proof -- accepting the token anywhere in a line (find()) would
    let an incidental echo (an engine log line quoting the marker, a scenario
    printing its own documentation) classify a scenario as passed. Both real
    emitters (gs_runtime_report.gd print(); the C++ harnesses' std::cout) write
    the marker at column 0 -- verified against captured producer output, not
    assumed -- so only leading whitespace is tolerated.
    """
    payloads: List[str] = []
    for raw_line in output.splitlines():
        line = raw_line.lstrip()
        if not line.startswith(PASS_MARKER):
            continue
        payloads.append(line[len(PASS_MARKER):].strip())
    return payloads


def _parse_allowlist_expiry(expires_utc: str) -> Optional[datetime]:
    """Parse a zero_assertion_allowlist expires_utc value; None when invalid."""
    text = expires_utc.strip()
    if text.endswith("Z"):
        text = text[:-1] + "+00:00"
    try:
        parsed = datetime.fromisoformat(text)
    except ValueError:
        return None
    if parsed.tzinfo is None:
        parsed = parsed.replace(tzinfo=timezone.utc)
    return parsed.astimezone(timezone.utc)


def _evaluate_completion(
        result: TestResult,
        combined_output: str,
        zero_assertion_allowlist: Dict[str, Dict[str, object]],
        *,
        required: bool,
) -> TestResult:
    """Apply the completion-marker contract (module docstring) to a clean run.

    Reached only for exit 0 with no failure and no skip markers. `passed` is
    reachable exclusively from here; the pre-#891 fall-through is deleted.
    """
    payloads = _extract_completion_payloads(combined_output)
    result.completion = {"marker_present": bool(payloads), "assertions": None}

    def _fail(reason: str) -> TestResult:
        result.status = "failed"
        result.reasons = [reason]
        return result

    if not payloads:
        result.status = "failed" if required else NO_COMPLETION_MARKER_STATUS
        result.completion["silent"] = not combined_output.strip()
        result.reasons = ["No [RUNTIME_PASS] completion marker was emitted."]
        return result

    if len(payloads) > 1:
        return _fail(
            f"Expected exactly one [RUNTIME_PASS] completion marker, found {len(payloads)}; "
            "an ambiguous completion claim is a failure."
        )

    payload_text = payloads[0]
    if not payload_text:
        return _fail("[RUNTIME_PASS] marker carried no payload; expected one JSON object on the marker line.")
    try:
        payload = json.loads(payload_text)
    except json.JSONDecodeError as exc:
        return _fail(f"[RUNTIME_PASS] payload is not valid JSON ({exc}); a malformed payload is a failure.")
    if not isinstance(payload, dict):
        return _fail("[RUNTIME_PASS] payload must be a JSON object.")

    scenario = payload.get("scenario")
    if not isinstance(scenario, str) or not scenario.strip():
        return _fail("[RUNTIME_PASS] payload field 'scenario' must be a non-empty string.")
    if scenario != result.name:
        return _fail(
            f"[RUNTIME_PASS] scenario mismatch: marker names '{scenario}' but the scenario "
            f"under classification is '{result.name}'. A completion marker is non-transferable."
        )

    assertions = payload.get("assertions")
    if not isinstance(assertions, int) or isinstance(assertions, bool) or assertions < 0:
        return _fail("[RUNTIME_PASS] payload field 'assertions' must be a non-negative integer.")
    result.completion["assertions"] = assertions

    allow_entry = zero_assertion_allowlist.get(result.name)

    if assertions == 0:
        no_assertions_reason = payload.get("no_assertions_reason")
        if not isinstance(no_assertions_reason, str) or not no_assertions_reason.strip():
            return _fail(
                "Scenario reported assertions=0 without a 'no_assertions_reason' string in the "
                "[RUNTIME_PASS] payload; a scenario that asserts nothing must say why."
            )
        if allow_entry is None:
            return _fail(
                "Scenario reported assertions=0 but has no zero_assertion_allowlist entry in "
                "runtime_scenarios.json; an untracked exemption is not available."
            )
        expiry = _parse_allowlist_expiry(str(allow_entry.get("expires_utc", "")))
        if expiry is None:
            return _fail(
                f"zero_assertion_allowlist entry for '{result.name}' has an unparseable "
                "expires_utc; failing closed."
            )
        if datetime.now(timezone.utc) >= expiry:
            return _fail(
                f"zero_assertion_allowlist entry for '{result.name}' expired at "
                f"{allow_entry.get('expires_utc')}; renew deliberately or make the scenario assert."
            )
        result.status = "passed"
        result.completion["allowlisted_zero_assertions"] = True
        result.reasons = []
        return result

    if allow_entry is not None:
        # Both-directions staleness (ADR section 4.3): an exemption whose
        # scenario has resumed asserting is a licence sitting unused. The diff
        # that makes the scenario assert again must remove the entry.
        return _fail(
            f"Stale zero_assertion_allowlist entry: '{result.name}' reported "
            f"assertions={assertions} (> 0). Remove the allowlist entry."
        )

    result.status = "passed"
    result.reasons = []
    return result


def _classify_base_result(
        result: TestResult,
        *,
        fail_on_skip: bool,
        allow_skip_tests: set[str],
        zero_assertion_allowlist: Optional[Dict[str, Dict[str, object]]] = None,
        require_completion: bool = False,
) -> TestResult:
    combined_output = f"{result.stdout}\n{result.stderr}"
    result.metrics = _extract_metrics_payload(combined_output)
    explicit_failures = _extract_marker_reasons(combined_output, FAIL_MARKER)
    skip_reasons = _extract_marker_reasons(combined_output, SKIP_MARKER)

    if result.exit_code != 0:
        result.status = "failed"
        if explicit_failures:
            result.reasons = explicit_failures
            return result
        if result.reasons:
            return result
        fallback = (
            _first_non_empty_line(result.stderr)
            or _first_non_empty_line(result.stdout)
            or f"Exited with code {result.exit_code}"
        )
        result.reasons = [fallback]
        return result

    if explicit_failures:
        result.status = "failed"
        result.reasons = explicit_failures
        return result

    if skip_reasons:
        if result.name in allow_skip_tests:
            result.status = "skipped"
            result.reasons = [f"Allowed runtime skip: {reason}" for reason in skip_reasons]
            return result
        if fail_on_skip:
            result.status = "failed"
            result.reasons = [f"Unexpected runtime skip: {reason}" for reason in skip_reasons]
        else:
            result.status = "skipped"
            result.reasons = skip_reasons
        return result

    # T3 (#891): `passed` is no longer the fall-through. A clean exit must
    # positively prove completion; see _evaluate_completion.
    return _evaluate_completion(
        result,
        combined_output,
        zero_assertion_allowlist if zero_assertion_allowlist is not None else {},
        required=fail_on_skip or require_completion,
    )


def _hlod_orthographic_proof_failures(samples: object, last_positive: object) -> List[str]:
    """Require a later orthographic view on the relative HLOD path (one-route PR-9) without replacing the perspective proof."""
    if not isinstance(samples, list) or len(samples) != 2:
        return ["Required HLOD orthographic proof needs exactly two consecutive actual samples."]
    if not isinstance(last_positive, dict):
        return ["HLOD orthographic proof has no valid preceding perspective sample."]
    failures: List[str] = []
    exact = {
        "camera_projection": 1,  # Camera3D.PROJECTION_ORTHOGONAL, recorded by the producer.
        "hlod_active": True, "hlod_reason": "active",
        "hlod_selected_nodes": 1, "hlod_selected_splats": 2, "hlod_selected_parents": 0,
        "hlod_bound_relative": True, "hlod_bound_atlas_valid": True,
        "hlod_relative_atlas_valid": True,
        "hlod_relative_world_submission_active": False, "stage_metrics_valid": True,
        "stage_cull_route_uid": "INSTANCE.CULL.HLOD_CPU", "cull_route_uid": "INSTANCE.CULL.HLOD_CPU",
        "cull_route_reason": "hlod_cpu_view_admission_selection_upload",
        "sort_route_uid": "INSTANCE.SORT.GPU", "stage_sort_sorted_count": 2,
        "sorted_splats": 2, "rendered_content": True,
        "stage_cull_status": "success", "stage_sort_status": "success",
        "stage_raster_status": "success", "stage_composite_status": "success",
    }
    identity_keys = (
        "hlod_source_generation", "hlod_bound_source_generation", "hlod_bound_atlas_rid",
        "hlod_relative_atlas_rid", "renderer_device_object_id", "server_device_object_id",
    )
    for index, sample in enumerate(samples):
        if not isinstance(sample, dict):
            failures.append(f"HLOD orthographic sample {index} is not an object.")
            continue
        for key, expected in exact.items():
            if type(sample.get(key)) is not type(expected) or sample.get(key) != expected:
                failures.append(f"HLOD orthographic sample {index}: {key} must equal {expected!r}.")
        for key in identity_keys:
            if (type(sample.get(key)) is not int or sample[key] == 0
                    or type(last_positive.get(key)) is not int or sample[key] != last_positive[key]):
                failures.append(f"HLOD orthographic sample {index}: {key} must retain the nonzero perspective identity.")
        for key in ("engine_frame", "frame_count"):
            if (type(sample.get(key)) is not int or type(last_positive.get(key)) is not int
                    or sample[key] <= last_positive[key]):
                failures.append(f"HLOD orthographic sample {index}: {key} must follow the perspective proof.")
    if all(isinstance(sample, dict) for sample in samples):
        first, second = samples
        for key in ("engine_frame", "frame_count"):
            if type(first.get(key)) is not int or type(second.get(key)) is not int or second[key] != first[key] + 1:
                failures.append(f"HLOD orthographic {key} samples are not consecutive.")
    # The orthographic view takes the same relative cut as the perspective view (CPU view admission and selection);
    # the GPU-culled canonical mode (path c) no longer exists (PR-11a-1).
    return failures


def _hlod_transition_proof_failures(metrics: Dict[str, object]) -> List[str]:
    """Check real TESTS_ENABLED readbacks, faults and recovery, never inferred flags."""
    failures: List[str] = []
    reasons = (
        "hlod_sort_allocation_failed", "resource_ledger_warmup_or_unavailable",
        "hlod_candidate_memory_limit", "hlod_candidate_allocation_failed",
        "hlod_candidate_readiness_or_memory_failed",
    )

    def fail(label: str, message: str) -> None:
        failures.append(f"HLOD transition {label}: {message}.")

    def exact(obj: dict, key: str, value: object, label: str) -> None:
        if key not in obj or type(obj[key]) is not type(value) or obj[key] != value:
            fail(label, f"{key} must equal {value!r}")

    def retained_limit(row: dict, required_splats: int, label: str, current_key: str = "max_splats_after") -> None:
        # set_max_splats accepts a positive signed int. A refusal must preserve the previous
        # limit, which still has to accommodate the complete cut.
        before, after = row.get("max_splats_before"), row.get(current_key)
        if (type(before) is not int or type(after) is not int
                or not required_splats <= before <= 2**31 - 1 or after != before):
            fail(label, f"max_splats_before and {current_key} must retain a valid limit for {required_splats} splats")

    def sample(value: object, label: str, count: int, mode: int = 0) -> dict:
        if not isinstance(value, dict) or not isinstance(value.get("stats"), dict):
            fail(label, "actual observation/stats missing")
            return {}
        stats = value["stats"]
        active = mode == 0
        # PR-11a-1: an active route's bound atlas is the relative bundle's (leaves, then parents); a refused publication
        # binds the resident direct publisher's (leaves only).
        parents = value.get("bound_parent_count")
        if type(parents) is not int or parents < 0 or (not active and parents != 0):
            fail(label, "bound_parent_count must be a nonnegative integer (0 off the HLOD route)")
            parents = 0
        for key, expected in (("source_leaf_count", count), ("bound_atlas_count", count + parents),
                              ("source_first_order_count", 3), ("source_high_order_count", 12),
                              ("input_current", True), ("prepared_current", mode == 0),
                              ("rendered_content", True), ("failure_mode", mode)):
            exact(value, key, expected, label)
        for key in ("source_data_id", "input_source_generation", "device_instance_id"):
            if type(value.get(key)) is not int or value[key] == 0:
                fail(label, f"{key} must be a nonzero signed integer")
        for key in ("engine_frame", "source_revision", "current_instance_generation", "current_grading_generation", "failure_hits"):
            if type(value.get(key)) is not int or value[key] < 0:
                fail(label, f"{key} must be a nonnegative integer")
        if "error" in value:
            fail(label, "readback reported an error")
        # ABI sizes from gaussian_gpu_layout.h; the consumer checks full current
        # bytes, not a caller-supplied success bit or a hash of an unknown range.
        payload = value.get("source_payload_hex")
        if (not isinstance(payload, str) or len(payload) != count * 176 * 2
                or any(c not in "0123456789abcdef" for c in payload)):
            fail(label, "source_payload_hex is not the complete packed source payload")
        for actual, expected, size in (("atlas_hex", "source_leaf_hex", (count + parents) * 176),
                                       ("instance_hex", "expected_instance_hex", 128),
                                       ("grading_hex", "expected_grading_hex", 32)):
            raw = value.get(actual)
            if (not isinstance(raw, str) or len(raw) != size * 2
                    or any(c not in "0123456789abcdef" for c in raw) or raw != value.get(expected)):
                fail(label, f"{actual} differs from complete current bytes")
        reason = reasons[mode - 1] if mode else "active"
        for key, expected in (("hlod_active", active), ("hlod_reason", reason),
                              ("hlod_bound_relative", active), ("hlod_bound_atlas_valid", True),
                              ("stage_metrics_valid", True), ("sort_route_uid", "INSTANCE.SORT.GPU")):
            exact(stats, key, expected, label)
        for stage in ("cull", "sort", "raster", "composite"):
            exact(stats, f"stage_{stage}_status", "success", label)
        for key in ("frame_count", "hlod_selected_nodes", "hlod_selected_splats", "hlod_selected_parents"):
            if type(stats.get(key)) is not int or stats[key] < 0:
                fail(label, f"{key} must be a nonnegative integer")
        for key in ("hlod_bound_atlas_rid", "renderer_device_object_id"):
            if type(stats.get(key)) is not int or stats[key] == 0:
                fail(label, f"{key} must be a valid signed identity")
        route = "INSTANCE.CULL.HLOD_CPU" if active else "INSTANCE.CULL.GPU"
        for key in ("cull_route_uid", "stage_cull_route_uid"):
            exact(stats, key, route, label)
        selected = stats.get("hlod_selected_splats")
        emitted = selected if active else count
        # These are intentionally retained as lagged CPU statistics. The actual
        # current GPU header below, captured before the idle restore, is the
        # coverage oracle across a changing cut/source.
        for key in ("stage_sort_sorted_count", "sorted_splats"):
            if type(stats.get(key)) is not int or stats[key] < 0:
                fail(label, f"{key} must remain a nonnegative asynchronous statistic")
        gpu = value.get("gpu_sort_count")
        if not isinstance(gpu, dict):
            fail(label, "current actual GPU count/header provenance missing")
        else:
            exact(gpu, "header_bytes", 24, label)
            header_hex = gpu.get("header_hex")
            header = (bytes.fromhex(header_hex) if isinstance(header_hex, str) and len(header_hex) == 48
                      and all(c in "0123456789abcdef" for c in header_hex) else b"")
            if len(header) != 24:
                fail(label, "complete actual IndirectDispatchLayout bytes missing")
            expected_header = ((emitted + 255) // 256, 1, 1, emitted, 0, emitted) if type(emitted) is int and emitted >= 0 else None
            if expected_header is None or len(header) != 24 or struct.unpack("<6I", header) != expected_header:
                fail(label, "actual GPU dispatch/count/overflow header differs from current selected or canonical payload")
            for index, key in enumerate(("dispatch_x", "dispatch_y", "dispatch_z", "element_count", "overflow_flag", "unclamped_total")):
                if expected_header is not None:
                    exact(gpu, key, expected_header[index], label)
            exact(gpu, "relative", active, label)
            exact(gpu, "renderer_frame", stats.get("frame_count"), label)
            if (type(gpu.get("pass_frame")) is not int or gpu["pass_frame"] < 0
                    or type(stats.get("frame_count")) is not int or gpu["pass_frame"] + 1 != stats["frame_count"]):
                fail(label, "GPU pass frame does not identify this completed renderer frame")
            for key in ("source_data_id", "input_source_generation", "device_instance_id"):
                exact(gpu, key, value.get(key), label)
            if type(gpu.get("count_buffer_rid")) is not int or gpu["count_buffer_rid"] == 0:
                fail(label, "actual count buffer RID missing")
            if (type(gpu.get("content_generation")) is not int or gpu["content_generation"] < 0
                    or (active and gpu["content_generation"] == 0)):
                fail(label, "actual relative content generation missing")
        async_count = value.get("async_sort_count")
        if not isinstance(async_count, dict):
            fail(label, "separate asynchronous sample provenance missing")
        else:
            if type(async_count.get("valid")) is not bool:
                fail(label, "async sample validity missing")
            for key in ("element_count", "sample_pass_frame"):
                if type(async_count.get(key)) is not int or async_count[key] < 0:
                    fail(label, f"async {key} must be a nonnegative integer")
            if (isinstance(gpu, dict) and type(gpu.get("pass_frame")) is int
                    and type(async_count.get("sample_pass_frame")) is int
                    and async_count["sample_pass_frame"] > gpu["pass_frame"]):
                fail(label, "async sample comes from a future GPU pass")
        if active and (type(selected) is not int or not 0 < selected <= count
                       or type(stats.get("hlod_selected_nodes")) is not int or stats["hlod_selected_nodes"] <= 0):
            fail(label, "active cut has no selected payload")
        if not active:
            for key in ("hlod_selected_nodes", "hlod_selected_splats", "hlod_selected_parents"):
                exact(stats, key, 0, label)
        if mode:
            exact(value, "prepared_source_generation", 0, label)
            if type(value.get("failure_hits")) is not int or value["failure_hits"] <= 0:
                fail(label, "actual failure branch was not exercised")
        else:
            exact(value, "failure_hits", 0, label)
            exact(value, "prepared_source_generation", value.get("input_source_generation"), label)
            exact(stats, "hlod_source_generation", value.get("input_source_generation"), label)
            exact(stats, "hlod_bound_source_generation", value.get("input_source_generation"), label)
            exact(stats, "hlod_relative_atlas_valid", True, label)
            exact(stats, "hlod_bound_atlas_rid", stats.get("hlod_relative_atlas_rid"), label)
        return value

    # PR-11a-3b-2 (plan section 2.4): a refused publication of a route-owned frame brakes. hlod_reason keeps the concrete
    # key, the brake names its cause and counts the frame, the world-only frame is empty (a retained contract would be
    # "held"), path (b) is not entered and nothing is bound, so the refused sample is the frame's stats, not a readback.
    causes = ("sort_allocation_failed", "resource_ledger_unavailable", "candidate_memory_limit",
              "candidate_allocation_failed", "same_frame_rebuild_failed")

    def refusal(value: object, before: dict, label: str, mode: int) -> dict:
        if not isinstance(value, dict) or not isinstance(value.get("stats"), dict):
            fail(label, "actual refusal stats missing")
            return {}
        stats = value["stats"]
        before_stats = before.get("stats", {}) if isinstance(before, dict) else {}
        for key, expected in (("hlod_active", False), ("hlod_reason", reasons[mode - 1]),
                              ("hlod_emergency_brake_reason", "hlod_emergency_brake:" + causes[mode - 1]),
                              ("hlod_emergency_brake_action", "empty"), ("hlod_bound_relative", False),
                              ("hlod_bound_atlas_valid", False), ("hlod_selected_nodes", 0),
                              ("hlod_selected_splats", 0), ("hlod_selected_parents", 0)):
            exact(stats, key, expected, label)
        for key in ("hlod_emergency_brake_frames", "resident_direct_entries"):
            if type(stats.get(key)) is not int or type(before_stats.get(key)) is not int:
                fail(label, f"{key} must be published as an integer")
        if (type(stats.get("hlod_emergency_brake_frames")) is int and type(before_stats.get("hlod_emergency_brake_frames")) is int
                and stats["hlod_emergency_brake_frames"] <= before_stats["hlod_emergency_brake_frames"]):
            fail(label, "the brake did not count the refused frame")
        if stats.get("resident_direct_entries") != before_stats.get("resident_direct_entries"):
            fail(label, "a refused route frame entered path (b)")
        if (stats.get("stage_metrics_valid") is True
                and all(stats.get(f"stage_{stage}_status") == "success" for stage in ("cull", "sort", "raster", "composite"))):
            fail(label, "a refused frame reports every stage as success")
        if type(value.get("failure_hits")) is not int or value["failure_hits"] <= 0:
            fail(label, "actual failure branch was not exercised")
        if type(value.get("source_data_id")) is not int or value["source_data_id"] == 0:
            fail(label, "source_data_id must be a nonzero signed integer")
        for key in ("engine_frame", "max_splats"):
            if type(value.get(key)) is not int or value[key] <= 0:
                fail(label, f"{key} must be a positive integer")
        return value

    def later(a: dict, b: dict, label: str) -> None:
        for x, y, key in ((a, b, "engine_frame"), (a.get("stats", {}), b.get("stats", {}), "frame_count")):
            if type(x.get(key)) is not int or type(y.get(key)) is not int or y[key] <= x[key]:
                fail(label, f"{key} must strictly advance")

    def refused_between(before: dict, refused: dict, recovered: dict, label: str) -> None:
        # PR-11a-3b-2: a refused frame is skipped before the raster pass: the engine frame advances, the drawn-frame
        # counter does not (the brake's own counter does, see refusal()); the recovery draws again.
        later(before, recovered, label)
        for x, y in ((before, refused), (refused, recovered)):
            if type(x.get("engine_frame")) is not int or type(y.get("engine_frame")) is not int or y["engine_frame"] <= x["engine_frame"]:
                fail(label, "engine_frame must strictly advance")
        rs, bs = refused.get("stats", {}), before.get("stats", {})
        if type(rs.get("frame_count")) is not int or type(bs.get("frame_count")) is not int or rs["frame_count"] < bs["frame_count"]:
            fail(label, "frame_count must not go back")

    def same(a: dict, b: dict, keys: tuple, label: str) -> None:
        for key in keys:
            if key not in a or key not in b or a[key] != b[key]:
                fail(label, f"current {key} changed unexpectedly")

    # PR-11a-1: a refused frame binds the resident direct atlas, a recovered one the relative bundle's; payload identity
    # across them is the source payload both were checked against (source_payload_hex), never the bound atlas bytes.
    current_keys = ("source_data_id", "source_revision", "source_payload_hex", "input_source_generation", "device_instance_id")
    last: dict = {}
    transitions = metrics.get("publication_transitions")
    if not isinstance(transitions, list) or len(transitions) != 5:
        fail("publication", "all five actual A-to-B refusal/recovery transitions are required")
    else:
        for mode, row in enumerate(transitions, 1):
            label = f"publication[{mode}]"
            if not isinstance(row, dict):
                fail(label, "observation row missing")
                continue
            exact(row, "failure", mode, label)
            before = sample(row.get("before"), label + ".before", 2)
            refused = refusal(row.get("refused"), before, label + ".refused", mode)
            recovered = sample(row.get("recovered"), label + ".recovered", 2)
            if last:
                if before != last:
                    fail(label, "before must retain the preceding actual recovery")
            elif isinstance(metrics.get("orthographic_samples"), list) and metrics["orthographic_samples"]:
                prior = metrics["orthographic_samples"][-1]
                if isinstance(prior, dict):
                    later({"engine_frame": prior.get("engine_frame"), "stats": prior}, before, label)
            refused_between(before, refused, recovered, label)
            for key in ("source_data_id", "source_payload_hex", "input_source_generation"):
                if key not in before or key not in recovered or before[key] == recovered[key]:
                    fail(label, f"A-to-B must discriminate {key}")
            same(refused, recovered, ("source_data_id",), label)
            last = recovered
    identities = metrics.get("identity_transitions")
    if not isinstance(identities, list) or len(identities) != 3:
        fail("identity", "instance, grading and capacity refusal/recovery are required")
    else:
        for change, row in zip(("instance", "grading", "capacity"), identities):
            label = "identity." + change
            if not isinstance(row, dict):
                fail(label, "observation row missing")
                continue
            exact(row, "change", change, label)
            before = sample(row.get("before"), label + ".before", 2)
            refused = refusal(row.get("refused"), before, label + ".refused", 4)
            recovered = sample(row.get("recovered"), label + ".recovered", 2)
            if before != last:
                fail(label, "before must retain preceding actual recovery")
            refused_between(before, refused, recovered, label)
            # Isolate the identity predicate: a simultaneous snapshot replacement would invalidate independently and mask a
            # missing guard. The refused frame binds nothing (PR-11a-3b-2), so the source identity is held from before to
            # the recovery; the brake's "empty" action (not "held") proves the change invalidated the retained contract.
            same(before, recovered, current_keys, label)
            same(refused, recovered, ("source_data_id",), label)
            if change == "instance":
                same(before, recovered, ("current_grading_generation", "grading_hex", "relative_capacity"), label)
            if change in ("instance", "grading"):
                key, generation = change + "_hex", "current_" + change + "_generation"
                if change == "grading" and (key not in recovered or key not in before or recovered[key] == before[key]):
                    fail(label, "actual GPU grading rows did not change")
                if (type(recovered.get(generation)) is not int or type(before.get(generation)) is not int
                        or recovered[generation] <= before[generation]):
                    fail(label, "actual identity generation did not advance")
            else:
                # PR-11a-3c2: the capacity change is an object whose splats exceed the route's splat reserve (max_splats no
                # longer resizes the bundle inside it); max_splats itself is unchanged, and the drawn capacity of the
                # recovered world (its object gone) is the one before.
                reserve, splats = refused.get("capacity_reserve"), refused.get("capacity_object_splats")
                if type(reserve) is not int or type(splats) is not int or not 0 < reserve < splats:
                    fail(label, "the capacity object must exceed a positive splat reserve")
                # Review D2: both values are required (a missing field fails), and the bundle grew past the reserve through
                # the capacity branch of the contract check while the object was there.
                retained_limit(refused, 2, label, "max_splats")
                grown = refused.get("capacity_grown")
                if not isinstance(grown, dict):
                    fail(label, "the grown capacity sample is missing")
                else:
                    cap, why = grown.get("relative_capacity"), grown.get("rebuild_reason")
                    if type(cap) is not int or type(reserve) is not int or cap <= reserve:
                        fail(label, "the bundle's capacity did not grow past the splat reserve")
                    # The object is caught by the asset-set branch of the contract check (the capacity is priced from
                    # the prepared region); the capacity branch is proven by the C++ max_splats-raise case.
                    if not isinstance(why, str) or not why.endswith(":asset_set_not_streamed"):
                        fail(label, "the bundle was not rebuilt for the capacity object")
                same(before, recovered, ("relative_capacity",), label)
            last = recovered
    refusal_row = metrics.get("max_splats_refusal")
    if not isinstance(refusal_row, dict):
        fail("max_splats_refusal", "actual below-coarsest-cut refusal row required")
    else:
        exact(refusal_row, "last_refusal", "max_splats_below_coarsest_cut", "max_splats_refusal")
        retained_limit(refusal_row, 2, "max_splats_refusal")
        if (type(refusal_row.get("refusals_after")) is not int or type(refusal_row.get("refusals_before")) is not int
                or refusal_row["refusals_after"] != refusal_row["refusals_before"] + 1):
            fail("max_splats_refusal", "the refusal was not counted once")
        after = sample(refusal_row.get("after"), "max_splats_refusal.after", 2)
        later(last, after, "max_splats_refusal.after")
        last = after
    device = metrics.get("device_transition")
    if not isinstance(device, dict) or not isinstance(device.get("foreign"), dict):
        fail("device", "actual distinct-device refusal and main-device recovery required")
    else:
        before = sample(device.get("before"), "device.before", 2)
        recovered = sample(device.get("recovered"), "device.recovered", 2)
        if before != last:
            fail("device", "before must retain preceding actual recovery")
        foreign = device["foreign"]
        exact(foreign, "original_device", before.get("device_instance_id"), "device")
        if (type(foreign.get("foreign_device")) is not int or foreign["foreign_device"] == 0
                or foreign["foreign_device"] == foreign.get("original_device") or "error" in foreign):
            fail("device", "actual distinct device unavailable")
        exact(foreign, "publication_succeeded", False, "device")
        exact(foreign, "prepared_retained", False, "device")
        same(before, recovered, current_keys, "device")
        later(before, recovered, "device")
        last = recovered
    lod = metrics.get("lod_policy_transition")
    if not isinstance(lod, dict):
        fail("LOD", "actual parent-selecting on/off/on proof required")
    else:
        on = sample(lod.get("on"), "LOD.on", 8)
        # One-route PR-7 (OD-3): LOD off is the leaves cut on the HLOD route (active, every leaf, no parent).
        off = sample(lod.get("off"), "LOD.off", 8)
        enabled = sample(lod.get("reenabled"), "LOD.reenabled", 8)
        later(last, on, "LOD.on")
        later(on, off, "LOD.off")
        later(off, enabled, "LOD.reenabled")
        off_stats = off.get("stats", {})
        exact(off_stats, "hlod_selected_parents", 0, "LOD.off")
        exact(off_stats, "hlod_selected_splats", 8, "LOD.off")
        # PR-11a-3c2: with LOD off a max_splats below the leaves is refused when it is set (the old value stays) and the
        # world keeps drawing its complete leaves cut on the HLOD route.
        over = lod.get("off_over_cap")
        if not isinstance(over, dict):
            fail("LOD.off_over_cap", "actual over-cap refusal sample required")
        else:
            exact(over, "refusal_key", "max_splats_below_coarsest_cut", "LOD.off_over_cap")
            exact(over, "hlod_reason", "active", "LOD.off_over_cap")
            exact(over, "hlod_active", True, "LOD.off_over_cap")
            exact(over, "hlod_selected_splats", 8, "LOD.off_over_cap")
            exact(over, "hlod_selected_parents", 0, "LOD.off_over_cap")
            retained_limit(over, 8, "LOD.off_over_cap")
            if type(over.get("hlod_world_draw_records")) is not int or over["hlod_world_draw_records"] <= 0:
                fail("LOD.off_over_cap", "the world drew no record after the refusal")
            if (type(over.get("max_splats_refusals")) is not int or type(over.get("refusals_before")) is not int
                    or over["max_splats_refusals"] != over["refusals_before"] + 1):
                fail("LOD.off_over_cap", "max_splats_refusals must count the refusal once")
            frame = over.get("frame_count")
            if (type(frame) is not int or type(off_stats.get("frame_count")) is not int
                    or not off_stats["frame_count"] < frame < enabled.get("stats", {}).get("frame_count", -1)):
                fail("LOD.off_over_cap", "refusal must lie between the LOD-off and the re-enabled samples")
        same(on, off, current_keys[:3] + ("device_instance_id",), "LOD.off")
        same(off, enabled, current_keys[:3] + ("device_instance_id",), "LOD.reenabled")
        for label, value in (("LOD.on", on), ("LOD.reenabled", enabled)):
            stats = value.get("stats", {})
            if (type(stats.get("hlod_selected_parents")) is not int or stats["hlod_selected_parents"] <= 0
                    or type(stats.get("hlod_selected_splats")) is not int or not 0 < stats["hlod_selected_splats"] < 8):
                fail(label, "fixture must actually select a reduced parent payload")
    return failures


def _hlod_main_view_proof_failures(metrics: Dict[str, object]) -> List[str]:
    """Validate actual native samples; absent or ambiguous observations fail.

    IDs are signed Variant bit patterns, not positive counters. Both RIDs must
    be valid before equality can establish restoration. No timing minimum.
    """
    if metrics.get("hlod_main_view_proof_status") != "passed":
        return ["Required HLOD main-view proof did not report passed."]
    samples = metrics.get("samples")
    if not isinstance(samples, list) or len(samples) != 2:
        return ["Required HLOD proof needs exactly two consecutive actual samples."]
    failures: List[str] = []
    exact = {
        "hlod_active": True, "hlod_reason": "active", "hlod_selected_nodes": 1,
        "hlod_selected_splats": 2, "hlod_selected_parents": 0,
        "hlod_bound_relative": True, "hlod_bound_atlas_valid": True,
        "hlod_relative_atlas_valid": True,
        "hlod_relative_world_submission_active": False, "stage_metrics_valid": True,
        "stage_cull_route_uid": "INSTANCE.CULL.HLOD_CPU", "cull_route_uid": "INSTANCE.CULL.HLOD_CPU",
        "cull_route_reason": "hlod_cpu_view_admission_selection_upload",
        "hlod_cpu_prepare_timing_scope": "cpu_view_admission_selection_draw_upload",
        "sort_route_uid": "INSTANCE.SORT.GPU", "stage_sort_sorted_count": 2,
        "sorted_splats": 2, "rendered_content": True,
        "stage_cull_status": "success", "stage_sort_status": "success",
        "stage_raster_status": "success", "stage_composite_status": "success",
    }
    identity_keys = (
        "hlod_source_generation", "hlod_view_epoch", "hlod_bound_atlas_rid",
        "hlod_relative_atlas_rid", "renderer_device_object_id", "server_device_object_id",
        "hlod_bound_source_generation",
    )
    counter_keys = ("engine_frame", "frame_count", "hlod_content_generation", "hlod_cpu_cut_usec", "hlod_cpu_prepare_usec")
    for index, sample in enumerate(samples):
        if not isinstance(sample, dict):
            failures.append(f"HLOD sample {index} is not an object.")
            continue
        for key, expected in exact.items():
            if type(sample.get(key)) is not type(expected) or sample.get(key) != expected:
                failures.append(f"HLOD sample {index}: {key} must equal {expected!r}.")
        for key in identity_keys:
            if type(sample.get(key)) is not int or sample[key] == 0:
                failures.append(f"HLOD sample {index}: {key} must be a nonzero signed integer.")
        for key in counter_keys:
            if type(sample.get(key)) is not int or sample[key] < 0:
                failures.append(f"HLOD sample {index}: {key} must be a nonnegative integer.")
        for first, second in (
            ("hlod_bound_atlas_rid", "hlod_relative_atlas_rid"),
            ("hlod_bound_source_generation", "hlod_source_generation"),
            ("renderer_device_object_id", "server_device_object_id"),
        ):
            if first not in sample or second not in sample or sample[first] != sample[second]:
                failures.append(f"HLOD sample {index}: {first} differs from {second}.")
        prep, cut = sample.get("hlod_cpu_prepare_usec"), sample.get("hlod_cpu_cut_usec")
        stage, perf = sample.get("stage_cull_time_ms"), sample.get("culling_time_ms")
        if type(prep) is int and type(cut) is int and prep >= cut >= 0:
            try:
                f32 = lambda value: struct.unpack("<f", struct.pack("<f", value))[0]
                expected_ms = f32(f32(prep) * f32(0.001))
                if (type(stage) not in (int, float) or type(perf) not in (int, float)
                        or not math.isfinite(stage) or not math.isfinite(perf)
                        or stage != expected_ms or perf != stage):
                    failures.append(f"HLOD sample {index}: CPU timing scope/propagation mismatch.")
            except (OverflowError, struct.error):
                failures.append(f"HLOD sample {index}: CPU duration is not representable.")
        else:
            failures.append(f"HLOD sample {index}: preparation does not contain selection duration.")
    if all(isinstance(sample, dict) for sample in samples):
        first, second = samples
        for key in ("engine_frame", "frame_count"):
            if type(first.get(key)) is not int or type(second.get(key)) is not int or second[key] != first[key] + 1:
                failures.append(f"HLOD {key} samples are not consecutive.")
        for key in ("hlod_source_generation", "hlod_view_epoch", "hlod_relative_atlas_rid", "server_device_object_id"):
            if key not in first or key not in second or first[key] != second[key]:
                failures.append(f"HLOD {key} changed across the static proof.")
        if (type(first.get("hlod_content_generation")) is not int
                or type(second.get("hlod_content_generation")) is not int
                or second["hlod_content_generation"] <= first["hlod_content_generation"]):
            failures.append("HLOD cut content generation did not advance.")
    failures.extend(_hlod_orthographic_proof_failures(metrics.get("orthographic_samples"), samples[-1]))
    failures.extend(_hlod_transition_proof_failures(metrics))
    for key, expected in (("project_file_present", True), ("editor_hint", False),
                          ("initial_root_children", 0), ("capture_root_children", 1),
                          ("capture_scene_is_only_root_child", True)):
        if type(metrics.get(key)) is not type(expected) or metrics.get(key) != expected:
            failures.append(f"HLOD native project context requires {key}={expected!r}.")
    if not isinstance(metrics.get("project_path"), str) or not metrics["project_path"]:
        failures.append("HLOD actual project path missing.")
    for key in ("image_width", "image_height"):
        if type(metrics.get(key)) is not int or metrics[key] != 64:
            failures.append(f"HLOD target capture requires {key}=64.")
    nonblack = metrics.get("image_nonblack_rgb_pixels")
    if type(nonblack) is not int or not 0 < nonblack < 64 * 64:
        failures.append("HLOD target must contain visible RGB signal and black background.")
    if not isinstance(metrics.get("image_path"), str) or not metrics["image_path"]:
        failures.append("HLOD target capture path missing.")
    digest = metrics.get("image_sha256")
    if not isinstance(digest, str) or len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
        failures.append("HLOD target capture SHA256 missing or malformed.")
    return failures


def _hlod_live_output_failures(metrics: Dict[str, object]) -> List[str]:
    """Cross-check both shadow arms and both independent starts of the resize producer."""
    samples = metrics.get("samples")
    if metrics.get("live_output") != "passed" or not isinstance(samples, dict):
        return ["Required HLOD live output proof is missing."]
    for casting, suffix in ((False, "_off"), (True, "_on")):
        cuts = {}
        for step in ("small", "large", "grow", "return", "shrink"):
            key = step + suffix
            sample = samples.get(key)
            if not isinstance(sample, dict) or not isinstance(sample.get("cut"), dict):
                return [f"Missing HLOD live output sample {key}."]
            cut = sample["cut"]
            if any(type(sample.get(k)) is not int for k in ("peak", "scaled", "shadow_transfers", "native_idle", "frames")):
                return [f"Missing HLOD live output counts for {key}."]
            startup = step in ("small", "large")
            if not (0 < sample["peak"] <= 128 * 1024**2 and 0 <= sample["scaled"] <= sample["frames"] - sample["native_idle"]
                    and 10 <= sample["native_idle"] and 0 <= sample["shadow_transfers"] <= sample["frames"]
                    and (sample["shadow_transfers"] > 0) == (casting and not startup)
                    and (step != "grow" or sample["scaled"] > 0) and (not startup or sample["scaled"] == 0)):
                return [f"Invalid HLOD live output transition or memory budget for {key}."]
            cascades = cut.get("cascades")
            if (not isinstance(cascades, list) or len(cascades) != (4 if casting else 0)
                    or any(type(cut.get(k)) is not int or cut[k] <= 0 for k in ("pages", "reserve", "capacity", "records", "splats"))
                    or cut["reserve"] >= cut["pages"] or cut["records"] > cut["capacity"]
                    or any(not isinstance(d, str) or re.fullmatch(r"[a-f0-9]{16}", d) is None
                           for d in [cut.get("digest"), *cascades])):
                return [f"Invalid HLOD live output cut for {key}."]
            atlas, targets = sample.get("atlas"), cut.get("targets")
            if (not isinstance(atlas, dict) or type(atlas.get("resident")) is not int
                    or type(atlas.get("free")) is not int or atlas["free"] < 0
                    or atlas["resident"] + atlas["free"] != cut["pages"]
                    or type(cut.get("closure")) is not int or cut["closure"] <= 0
                    or not isinstance(targets, list) or len(targets) != len(cascades)
                    or any(type(n) is not int for n in targets)):
                return [f"Invalid HLOD live output atlas for {key}."]
            required = [cut["closure"], *targets]
            if (required != sorted(required) or required[-1] > atlas["resident"]
                    or required[-1] + cut["reserve"] > cut["pages"]):
                return [f"Invalid HLOD live output required union for {key}."]
            cuts[step] = cut
        if not (cuts["small"] == cuts["return"] == cuts["shrink"] and cuts["large"] == cuts["grow"]
                and cuts["small"]["pages"] > cuts["large"]["pages"]):
            return [f"Inconsistent HLOD live output pool or cut for {suffix}."]
    for key, steps in (("object", ("grow", "return")), ("object_reverse", ("shrink", "regrow"))):
        errors = _live_object_failures(metrics.get(key), steps)
        if errors:
            return errors
    for start, other, step in (("object", "object_reverse", "shrink"), ("object_reverse", "object", "grow")):
        sample = metrics[other]["samples"][step]
        if metrics[start]["initial_price"] != sample["price"] or metrics[start]["initial_cut"] != sample["cut"]:
            return [f"Path-dependent live resize moving-object start at {step}."]
    return []


def _live_object_failures(moving, steps: tuple[str, str]) -> list[str]:
    if (not isinstance(moving, dict) or type(moving.get("uncovered")) is not int
            or not 0 < moving["uncovered"] <= 25 or not isinstance(moving.get("samples"), dict)):
        return ["Missing live resize moving-object depth control."]
    motion = moving["samples"]
    for step in steps:
        sample = motion.get(step)
        fields = ("frames", "peak", "scaled", "transfers", "moving_transfers", "marker_pixels_min", "caster_splats_min", "pages")
        if (not isinstance(sample, dict) or any(type(sample.get(k)) is not int for k in fields)
                or not (sample["frames"] >= 23 and 0 < sample["peak"] <= 128 * 1024**2
                        and 0 <= sample["scaled"] <= sample["frames"] - 10
                        and (step != "grow" or sample["scaled"] > 0) and 0 < sample["moving_transfers"] <= 12
                        and sample["moving_transfers"] <= sample["transfers"] <= sample["frames"]
                        and 0 < sample["marker_pixels_min"] <= 25 and sample["caster_splats_min"] in (1024, 2048, 3072, 4096)
                        and sample["pages"] > 0)):
            return [f"Invalid live resize moving-object evidence for {step}."]
        price = sample.get("price")
        if (not isinstance(price, dict) or any(type(price.get(k)) is not int or price[k] <= 0
                                              for k in ("reserve", "object", "capacity"))
                or any(type(price.get(k)) not in (int, float) or not 0 < price[k] <= price["capacity"]
                       for k in ("records", "demand"))):
            return [f"Invalid live resize moving-object price for {step}."]
        cut = sample.get("cut")
        if (not isinstance(cut, dict) or cut.get("pages") != sample["pages"]
                or cut.get("capacity") != price["capacity"] or cut.get("records") != int(price["records"])
                or type(cut.get("splats")) is not int or cut["splats"] <= 0
                or not isinstance(cut.get("cascades"), list) or len(cut["cascades"]) != 4
                or any(not isinstance(d, str) or re.fullmatch(r"[a-f0-9]{16}", d) is None
                       for d in [cut.get("digest"), *cut["cascades"]])):
            return [f"Invalid live resize moving-object cut for {step}."]
    if motion[steps[1]]["price"] != moving.get("initial_price") or motion[steps[1]]["cut"] != moving.get("initial_cut"):
        return ["Path-dependent live resize moving-object price or cut."]
    wide, small = steps if steps[0] == "grow" else steps[::-1]
    if motion[wide]["pages"] >= motion[small]["pages"]:
        return ["Missing live resize moving-object pool change."]
    return []


def _classify_result(
        result: TestResult,
        *,
        fail_on_skip: bool,
        allow_skip_tests: set[str],
        zero_assertion_allowlist: Optional[Dict[str, Dict[str, object]]] = None,
        require_completion: bool = False,
) -> TestResult:
    result = _classify_base_result(result, fail_on_skip=fail_on_skip, require_completion=require_completion,
        allow_skip_tests=allow_skip_tests, zero_assertion_allowlist=zero_assertion_allowlist)
    if result.name in GS_COMBINED_1_SCENARIOS:
        return _classify_gs_combined_1(result)
    if result.name == HLOD_LIVE_OUTPUT_SCENARIO:
        lines = (result.stdout + "\n" + result.stderr).splitlines()
        errors = [line for line in lines if line.lstrip().startswith(("SCRIPT ERROR:", "ERROR:"))]
        if errors:
            result.status = "failed"
            result.reasons.append(f"Native HLOD live output error: {errors[0]}")
        elif result.status != "passed" or sum(line.lstrip().startswith(METRICS_MARKER) for line in lines) != 1:
            result.status = "failed"
            result.reasons.append("Required HLOD live output needs native completion and exactly one metrics record.")
        else:
            failures = _hlod_live_output_failures(result.metrics)
            if failures:
                result.status = "failed"
                result.reasons.extend(failures)
        return result
    if result.name != HLOD_MAIN_VIEW_SCENARIO:
        return result
    if result.status != "passed":
        result.status = "failed"
        result.reasons.append("Required native HLOD main-view completion is unavailable; no skip/advisory substitute.")
        return result
    failures = _hlod_main_view_proof_failures(result.metrics)
    metric_lines = [line for line in (result.stdout + "\n" + result.stderr).splitlines()
                    if line.lstrip().startswith(METRICS_MARKER)]
    if len(metric_lines) != 1:
        failures.append("Required HLOD proof needs exactly one producer metrics record.")
    if failures:
        result.status = "failed"
        result.reasons.extend(failures)
    return result


def _load_gs_combined_1_verdict_module(path: Path = GS_COMBINED_1_VERDICT):
    import importlib.util
    spec = importlib.util.spec_from_file_location(path.stem, path)
    if spec is None or spec.loader is None:
        raise ImportError(f"cannot load {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# Only the filenames produced by gs_combined_1_harness.gd belong to this capture.
_COMBINED_SHOT = re.compile(r"(?:frame|character_reference|split_(?:root|[1-9][0-9]{0,19}))_[0-9]{3}\.png")


def _combined_link(path: Path) -> bool:
    # Also refuse junctions on Python 3.11 for Windows.
    try:
        info = path.lstat()
    except FileNotFoundError:
        return False
    return stat.S_ISLNK(info.st_mode) or bool(getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT)


def _prepare_combined_artifacts(variant: str, source: Optional[Path] = None, *, start=False) -> Path:
    """Invalidate only this variant's previous evidence, including on an aborted capture."""
    if variant not in GS_COMBINED_1_SCENARIOS.values():
        raise ValueError("unknown combined variant")
    out = GS_COMBINED_1_OUTPUT.absolute() / variant
    for path in (out, source):
        if path is not None and any(_combined_link(p) for p in (*reversed(path.parents), path)):
            raise ValueError(f"linked evidence path: {path.name}")
    out.mkdir(parents=True, exist_ok=True)
    if source is not None and source.parent.exists() and source.parent.samefile(out):
        raise ValueError("the capture and artifact directories must be different")
    # Invalidate the replay entry points first. Keep this run's machine state at classification.
    for name in ("record.json", "verdict.json", "verdict.md"):
        (out / name).unlink(missing_ok=True)
    if start:
        (out / "gpu_state.json").unlink(missing_ok=True)
    elif _combined_link(out / "gpu_state.json"):
        raise ValueError("linked machine state")
    for old in out.iterdir():
        if _COMBINED_SHOT.fullmatch(old.name):
            old.unlink()  # Removes the entry itself, never a link target.
    return out


def _run_gs_combined_1(name: str, command: List[str], *, timeout: int) -> TestResult:
    """One variant with the state of the machine recorded beside it (#1835)."""
    # Also called directly. The recorder must always start with a clean slot,
    # even when the outer command builder did not prepare the variant.
    output = _prepare_combined_artifacts(GS_COMBINED_1_SCENARIOS[name], start=True) / "gpu_state.json"
    with _load_gs_combined_1_verdict_module(GS_COMBINED_1_GPU_STATE).Recorder(output):
        return run_command(name, command, cwd=ROOT, timeout=timeout)


def _gs_combined_1_machine_state(out_dir: Path) -> str:
    try:
        state, record, verdict = (json.loads((out_dir / name).read_text(encoding="utf-8"))
                                  for name in ("gpu_state.json", "record.json", "verdict.json"))
        module = _load_gs_combined_1_verdict_module(GS_COMBINED_1_GPU_STATE)
        p1_ms = verdict["assertions"]["P1"]["detail"].get("measured_ms")
        return module.clock_note(state, record, p1_ms) + "\n\n" + module.describe(state)
    except Exception as exc:  # The recording decides nothing, so it fails nothing.
        return f"Machine state during this variant: **not recorded** ({type(exc).__name__}: {exc})"


def _classify_gs_combined_1(result: TestResult) -> TestResult:
    """Turn a GS-COMBINED-1 record into the scenario result. Fail-closed throughout.

    The GDScript completion marker only says the record is complete. The scenario
    passes iff gs_combined_1_verdict.py reports the gate met for this variant; every
    blocked or failing assertion is listed in the reasons. The verdict (with the six
    forcing controls evaluated on the same record) and the record are written under
    tests/runtime/build/gs_combined_1/ for the workflow to upload.
    """
    import shutil
    variant = GS_COMBINED_1_SCENARIOS[result.name]
    record_path = result.metrics.get("record_path")
    try:
        source = Path(record_path).absolute() if isinstance(record_path, str) else None
        out_dir = _prepare_combined_artifacts(variant, source)
    except (ValueError, OSError) as exc:
        result.status = "failed"
        result.reasons.append(f"GS-COMBINED-1 {variant}: cannot prepare artifacts: {exc}")
        return result
    if result.status != "passed":
        result.status = "failed"
        result.reasons.append(f"GS-COMBINED-1 {variant}: record capture did not complete; no verdict is possible.")
        return result
    metric_lines = [line for line in (result.stdout + "\n" + result.stderr).splitlines()
                    if line.lstrip().startswith(METRICS_MARKER)]
    if len(metric_lines) != 1 or source is None or not source.is_file():
        result.status = "failed"
        result.reasons.append(
            f"GS-COMBINED-1 {variant}: exactly one metrics record naming an existing run record is required.")
        return result
    try:
        module = _load_gs_combined_1_verdict_module()
        raw_expectations = json.loads(GS_COMBINED_1_EXPECTATIONS.read_text(encoding="utf-8"))
        expectations = module.load_expectations(raw_expectations)
        notes = module.load_notes(raw_expectations)
        record = module.load_record(source)
        if record.get("variant") != variant:
            raise ValueError("record variant does not match the scenario")
        log_text = result.stdout + "\n" + result.stderr
        verdict = module.verdict(record, expectations, log_text, notes, panel_dir=source.parent)
        verdict["controls"] = module.run_controls(record, log_text)
    except Exception as exc:  # malformed record or expectations: a failure, never a skip
        result.status = "failed"
        result.reasons.append(f"GS-COMBINED-1 {variant}: verdict could not be computed: {exc}")
        return result
    # Never turn a rejected symlink into an apparently valid image in the uploaded replay.
    for shot in source.parent.iterdir():
        if _COMBINED_SHOT.fullmatch(shot.name) and not _combined_link(shot) and shot.is_file():
            shutil.copy2(shot, out_dir / shot.name, follow_symlinks=False)
    shutil.copy2(source, out_dir / "record.json", follow_symlinks=False)
    (out_dir / "verdict.json").write_text(json.dumps(verdict, indent=2, sort_keys=True), encoding="utf-8")
    (out_dir / "verdict.md").write_text(
        module.markdown_table([verdict]) + "\n\n" + _gs_combined_1_machine_state(out_dir) + "\n", encoding="utf-8")
    result.metrics = {
        "gs_combined_1_gate_met": verdict["gate_met"],
        "gs_combined_1_counts": verdict["counts"],
        "gs_combined_1_regressions": verdict["regressions"],
        "gs_combined_1_blocked": verdict["blocked"],
        "gs_combined_1_stale_blocks": verdict["stale_blocks"],
        "gs_combined_1_controls": {n: c["state"] for n, c in verdict["controls"].items()},
        "gs_combined_1_verdict_path": str(out_dir / "verdict.json"),
    }
    if not verdict["gate_met"]:
        result.status = "failed"
        result.reasons.append(
            f"GS-COMBINED-1 {variant}: gate not met (counts {verdict['counts']}); "
            f"regressions {verdict['regressions']}, blocked {verdict['blocked']}, "
            f"stale blocks {verdict['stale_blocks']}.")
        for aid, row in verdict["assertions"].items():
            if row["state"] != "live-pass":
                issue = f" {row['issue']}" if row.get("issue") else ""
                shown = ", ".join(row.get("unexplained_codes") or row["codes"])
                result.reasons.append(f"  {aid} {row['state']}{issue}: {shown}")
    return result


def _format_command(command: Iterable[str]) -> str:
    return " ".join(shlex.quote(part) for part in command)


def run_command(name: str, command: List[str], *, cwd: Optional[Path], timeout: int) -> TestResult:
    print(f"\n[runtime] Running {name}")
    print(f"[runtime] Command: {_format_command(command)}")
    start = time.time()
    try:
        completed = subprocess.run(
            command,
            capture_output=True,
            text=True,
            # Decode the child's streams explicitly. `text=True` alone uses the
            # host locale (cp1252 on the Windows self-hosted runner), so ONE
            # byte the codepage cannot map raises UnicodeDecodeError inside
            # subprocess's reader thread and discards the ENTIRE captured
            # stream. Observed locally on this gate: the run reported
            # `metrics: {}` and an empty output tail on a test that had printed
            # both. Everything this harness derives from output -- the metrics
            # payload, the [RUNTIME_FAIL] reasons, [RUNTIME_SKIP], and the #883
            # [RUNTIME_ADVISORY] lines -- silently disappears, leaving only the
            # exit code. errors="replace" keeps the rest of the stream instead
            # of trading all of it for one unmappable byte.
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
            cwd=cwd or ROOT,
        )
    except subprocess.TimeoutExpired as exc:
        duration = time.time() - start
        stdout = _coerce_text(exc.stdout)
        stderr = _coerce_text(exc.stderr)
        print(f"[runtime] [FAIL] {name} timed out after {timeout}s")
        result = TestResult(
            name=name,
            command=command,
            duration=duration,
            exit_code=124,
            stdout=stdout,
            stderr=stderr,
            status="failed",
            reasons=[f"Timed out after {timeout}s"],
        )
        # What it said last is the only trace of where it hung, and the log is what a CI run always keeps (#1793).
        tail = result.output_tail()
        print(f"[runtime] Last output of {name}:" if tail else f"[runtime] {name} printed nothing before the timeout.")
        for line in tail:
            print(f"[runtime]   {line}")
        return result
    except (OSError, PermissionError) as exc:
        duration = time.time() - start
        print(f"[runtime] [FAIL] {name} failed to launch: {type(exc).__name__}: {exc}")
        return TestResult(
            name=name,
            command=command,
            duration=duration,
            exit_code=127,
            stdout="",
            stderr=f"{type(exc).__name__}: {exc}",
            status="failed",
            reasons=[f"{type(exc).__name__}: {exc}"],
        )

    duration = time.time() - start
    status = "ok" if completed.returncode == 0 else f"exit={completed.returncode}"
    print(f"[runtime] Completed {name} ({status}) in {duration:.1f}s")
    return TestResult(
        name=name,
        command=command,
        duration=duration,
        exit_code=completed.returncode,
        stdout=_coerce_text(completed.stdout),
        stderr=_coerce_text(completed.stderr),
    )


def _load_cpp_build_config(link_mode: str, manifest_path_value: Optional[str]) -> CppBuildConfig:
    if link_mode == "standalone":
        return CppBuildConfig(link_mode=link_mode)

    if not manifest_path_value:
        raise ValueError("module-linked C++ mode requires --cpp-build-manifest.")

    manifest_path = Path(manifest_path_value)
    if not manifest_path.is_absolute():
        manifest_path = (ROOT / manifest_path).resolve()
    else:
        manifest_path = manifest_path.resolve()

    with manifest_path.open("r", encoding="utf-8") as handle:
        raw = json.load(handle)

    if not isinstance(raw, dict):
        raise ValueError("C++ build manifest must be a JSON object.")

    include_values = raw.get("include_dirs", [])
    compile_values = raw.get("compile_flags", [])
    link_values = raw.get("link_flags", [])
    if not isinstance(include_values, list) or not all(isinstance(value, str) for value in include_values):
        raise ValueError("Manifest field 'include_dirs' must be a string list.")
    if not isinstance(compile_values, list) or not all(isinstance(value, str) for value in compile_values):
        raise ValueError("Manifest field 'compile_flags' must be a string list.")
    if not isinstance(link_values, list) or not all(isinstance(value, str) for value in link_values):
        raise ValueError("Manifest field 'link_flags' must be a string list.")

    include_dirs: list[Path] = []
    for include_dir in include_values:
        path = Path(include_dir)
        if not path.is_absolute():
            path = (ROOT / path).resolve()
        else:
            path = path.resolve()
        include_dirs.append(path)

    return CppBuildConfig(
        link_mode=link_mode,
        include_dirs=tuple(include_dirs),
        compile_flags=tuple(str(value) for value in compile_values),
        link_flags=tuple(str(value) for value in link_values),
    )


def compile_cpp_test(name: str, source: Path, cpp_build_config: CppBuildConfig) -> Path:
    ensure_build_dir()
    output = BUILD_DIR / source.stem
    command: List[str] = [
        os.environ.get("CXX", "g++"),
        "-std=c++17",
        "-O2",
        "-Wall",
        "-Wextra",
    ]
    for include_dir in cpp_build_config.include_dirs:
        command.append(f"-I{include_dir}")
    command.extend(cpp_build_config.compile_flags)
    command.extend([str(source), "-o", str(output)])
    command.extend(cpp_build_config.link_flags)
    print(f"\n[runtime] Compiling {name}: {source.relative_to(ROOT)}")
    print(f"[runtime] C++ link mode: {cpp_build_config.link_mode}")
    print(f"[runtime] Command: {_format_command(command)}")
    try:
        result = subprocess.run(command, capture_output=True, text=True)
    except (OSError, PermissionError) as exc:
        raise RuntimeError(f"Compiler invocation failed: {type(exc).__name__}: {exc}") from exc

    if result.returncode != 0:
        detail = (
            _first_non_empty_line(result.stderr)
            or _first_non_empty_line(result.stdout)
            or f"Compiler exited with code {result.returncode}"
        )
        raise RuntimeError(detail)

    print(f"[runtime] Built {output.relative_to(ROOT)}")
    return output


def run_cpp_harnesses(
        timeout: int,
        selected_tests: Iterable[str],
        cpp_build_config: CppBuildConfig,
        zero_assertion_allowlist: Optional[Dict[str, Dict[str, object]]] = None,
        *,
        fail_on_skip: bool,
        require_completion: bool,
        allow_skip_tests: tuple[str, ...],
) -> List[TestResult]:
    try:
        cpp_tests = _resolve_named_test_map(CPP_TESTS, selected_tests, kind="C++ runtime test")
    except ValueError as exc:
        return [
            TestResult(
                name="C++ Runtime Selection",
                command=[],
                duration=0.0,
                exit_code=1,
                stdout="",
                stderr=str(exc),
                status="failed",
                reasons=[str(exc)],
            )
        ]

    results: List[TestResult] = []
    for name, source in cpp_tests.items():
        try:
            binary = compile_cpp_test(name, source, cpp_build_config)
        except RuntimeError as exc:
            result = TestResult(
                name=name,
                command=[os.environ.get("CXX", "g++"), str(source)],
                duration=0.0,
                exit_code=1,
                stdout="",
                stderr=str(exc),
                status="failed",
                reasons=[f"Compilation failed: {exc}"],
            )
            results.append(result)
            continue

        result = run_command(name, [str(binary)], cwd=ROOT, timeout=timeout)
        results.append(
            _classify_result(
                result,
                fail_on_skip=fail_on_skip,
                require_completion=require_completion,
                allow_skip_tests=set(allow_skip_tests),
                zero_assertion_allowlist=zero_assertion_allowlist,
            )
        )
    return results


def _godot_binary_is_available(godot_binary: str) -> Optional[str]:
    try:
        probe = subprocess.run(
            [godot_binary, "--version"],
            check=False,
            capture_output=True,
            text=True,
        )
    except (OSError, PermissionError) as exc:
        return f"{type(exc).__name__}: {exc}"

    if probe.returncode != 0:
        output = (probe.stdout or "") + (probe.stderr or "")
        reason = _first_non_empty_line(output) or f"exit code {probe.returncode}"
        return f"Godot binary probe failed: {reason}"
    return None


def _resolve_mode_args(mode: str) -> List[str]:
    if mode == "headless":
        return ["--headless"]
    if mode == "windows-vulkan":
        return ["--render-thread", "safe", "--display-driver", "windows", "--rendering-driver", "vulkan"]
    if mode == "gpu-vulkan":
        # The GPU render path of THIS host: `windows` driver on Windows, `x11` on
        # Linux (the Linux GPU runner renders on the real Xorg of the NVIDIA GPU,
        # DISPLAY=:0). Unlike "non-headless" an unknown host is an error, not a
        # silent fall-back to no driver flags, because a GPU profile that does not
        # get an explicit Vulkan driver has no RenderingDevice to prove anything.
        import platform as _platform
        system = _platform.system()
        driver = {"Windows": "windows", "Linux": "x11", "Darwin": "macos"}.get(system)
        if driver is None:
            raise ValueError(f"gd_mode 'gpu-vulkan' has no display driver for host platform {system!r}")
        return ["--render-thread", "safe", "--display-driver", driver, "--rendering-driver", "vulkan"]
    if mode == "non-headless":
        # Resolve "non-headless" per host platform so the default release-ci
        # profile stays portable across Windows/Linux/macOS while still picking
        # an explicit vulkan driver. Without a driver flag, Godot 4.5 falls
        # back to OpenGL Compatibility on Windows, which has no RenderingDevice
        # singleton and silently fails any test that needs one (driver-roulette
        # observed in #382: 9/12 vs 5/12 pass rates on the same machine).
        import platform as _platform
        system = _platform.system()
        if system == "Windows":
            return ["--render-thread", "safe", "--display-driver", "windows", "--rendering-driver", "vulkan"]
        if system == "Linux":
            return ["--render-thread", "safe", "--display-driver", "x11", "--rendering-driver", "vulkan"]
        if system == "Darwin":
            return ["--render-thread", "safe", "--display-driver", "macos", "--rendering-driver", "vulkan"]
        # Unknown platform: leave the driver flag off rather than guess; CI
        # for unsupported platforms can fall back to the prior behavior.
        return []
    return []


def _build_godot_command(config: GodotRunConfig, script: Path) -> List[str]:
    command = [config.binary, *_resolve_mode_args(config.mode)]
    project_path = config.project_path
    if script in {GDS_TESTS[name] for name in (
            HLOD_MAIN_VIEW_SCENARIO, HLOD_RESIZE_VIEWS_SCENARIO, HLOD_LIVE_OUTPUT_SCENARIO, HLOD_CHANGING_RESOLUTION_SCENARIO, HLOD_MOVING_NODES_SCENARIO,
            COLOR_GRADING_SCENARIO, "Quality Preset Undo",
            ANIMATED_REGIONS_SCENARIO, PHYSICS_INTERPOLATION_SCENARIO, WORLD_CHANGE_SCENARIO, WORLD_EFFECTOR_INTERPOLATION_SCENARIO, WIND_EDGE_SCENARIO,
            EFFECTOR_PUSH_SCENARIO, REST_COST_SCENARIO, OMNI_SHADOW_SCENARIO, SHADOW_ENERGY_SCENARIO, NORMALS_SCENARIO, LIGHT_LINEAR_SCENARIO, TRANSPARENT_ORDER_SCENARIO, WORLD_UPGRADE_SCENARIO, WORLD_STREAMING_GATE_SCENARIO,
            HLOD_STREAMING_STRESS_SCENARIO, FLAT_SPLAT_SCENARIO, OBJECT_REPLACEMENT_SCENARIO, EARLY_OBJECT_REPLACEMENT_SCENARIO,
            ATLAS_REPLACEMENT_SCENARIO, ATLAS_REGROW_SCENARIO, ATLAS_SAME_SIZE_SCENARIO, PACKED_PROJECTION_SCENARIO,
            OBJECT_COVERAGE_SCENARIO, OBJECT_RETURN_SCENARIO)}:
        # An editor binary with --script but no project silently starts the
        # project manager. Keep this isolated default local to the HLOD proof;
        # an explicit caller project still has precedence.
        if project_path is None:
            project_path = HLOD_MAIN_VIEW_PROJECT
        if not (project_path / "project.godot").is_file():
            raise ValueError(f"Required HLOD project.godot missing under {project_path}.")
    if script in {GDS_TESTS[name] for name in (*GS_COMBINED_1_SCENARIOS, GS_COMBINED_1_OCCLUDERS)}:
        # The pinned settings file of the gate (ADR 9.1); an explicit caller project wins.
        if project_path is None:
            project_path = GS_COMBINED_1_PROJECT
        if not (project_path / "project.godot").is_file():
            raise ValueError(f"Required GS-COMBINED-1 project.godot missing under {project_path}.")
    for name, physics_project in PHYSICS_SCENARIO_PROJECTS.items():
        if script == GDS_TESTS[name]:
            project_path = physics_project
            if not (project_path / "project.godot").is_file():
                raise ValueError(f"Required physics project.godot missing under {project_path}.")
    if project_path is not None:
        command.extend(["--path", str(project_path)])
    command.extend(config.extra_args)
    if script == GDS_TESTS[HLOD_LIVE_OUTPUT_SCENARIO]:
        # This offscreen image proof needs neither a screen reader nor an audio device.
        if "--accessibility" not in command:
            command.extend(["--accessibility", "disabled"])
        if "--audio-driver" not in command:
            command.extend(["--audio-driver", "Dummy"])
    if script in (GDS_TESTS[HLOD_MOVING_NODES_SCENARIO], GDS_TESTS[ANIMATED_REGIONS_SCENARIO], GDS_TESTS[PHYSICS_INTERPOLATION_SCENARIO],
            GDS_TESTS[WORLD_CHANGE_SCENARIO], GDS_TESTS[WORLD_EFFECTOR_INTERPOLATION_SCENARIO],
            GDS_TESTS[WIND_EDGE_SCENARIO], GDS_TESTS[EFFECTOR_PUSH_SCENARIO], GDS_TESTS[REST_COST_SCENARIO],
            GDS_TESTS[OBJECT_REPLACEMENT_SCENARIO], GDS_TESTS[EARLY_OBJECT_REPLACEMENT_SCENARIO],
            GDS_TESTS[ATLAS_REPLACEMENT_SCENARIO], GDS_TESTS[ATLAS_REGROW_SCENARIO], GDS_TESTS[ATLAS_SAME_SIZE_SCENARIO], GDS_TESTS[PACKED_PROJECTION_SCENARIO],
            GDS_TESTS[OBJECT_COVERAGE_SCENARIO], GDS_TESTS[OBJECT_RETURN_SCENARIO]):
        # One frame is one animation step; the scenarios refuse any other step.
        command.extend(["--fixed-fps", "60"])
    script_arg: Path
    if project_path is None:
        script_arg = script.relative_to(ROOT)
    else:
        try:
            script_arg = script.relative_to(project_path)
        except ValueError:
            script_arg = script
    command.extend(["--verbose", "--script", str(script_arg)])
    return command


def _resolve_gd_test_map(selected_scripts: Iterable[str]) -> Dict[str, Path]:
    selected_list = [entry.strip() for entry in selected_scripts if entry and entry.strip()]
    if not selected_list:
        return dict(GDS_TESTS)

    resolved: Dict[str, Path] = {}
    # T3 (#891): reverse map so registered scripts keep their registry name.
    registry_names = {path.resolve(): name for name, path in GDS_TESTS.items()}
    for script_path_str in selected_list:
        script_path = Path(script_path_str)
        if not script_path.is_absolute():
            script_path = (ROOT / script_path).resolve()
        else:
            script_path = script_path.resolve()

        if not script_path.exists():
            raise FileNotFoundError(f"GDScript runtime test not found: {script_path_str}")

        try:
            relative = script_path.relative_to(ROOT)
        except ValueError as exc:
            raise FileNotFoundError(
                f"GDScript runtime test must be inside repository: {script_path_str}"
            ) from exc

        # T3 (#891): a registered script keeps its registry name so the
        # completion marker it emits (bound to the registry name) matches the
        # scenario identity under --gd-script runs too. Only unregistered
        # ad-hoc scripts fall back to the filename-derived display name.
        display_name = registry_names.get(
            script_path, relative.stem.replace("_", " ").title()
        )
        resolved[display_name] = script_path
    return resolved


def _resolve_named_test_map(
        all_tests: Dict[str, Path],
        selected_names: Iterable[str],
        *,
        kind: str,
) -> Dict[str, Path]:
    selected_list = [entry.strip() for entry in selected_names if entry and entry.strip()]
    if not selected_list:
        # Empty profile selection must stay empty; this allows profiles to explicitly disable suites.
        return {}

    resolved: Dict[str, Path] = {}
    unknown: List[str] = []
    for name in selected_list:
        if name not in all_tests:
            unknown.append(name)
            continue
        resolved[name] = all_tests[name]

    if unknown:
        available = ", ".join(sorted(all_tests.keys()))
        missing = ", ".join(sorted(unknown))
        raise ValueError(f"Unknown {kind} name(s): {missing}. Available: {available}")

    return resolved


def _resolve_selected_gd_test_map(
    selected_scripts: Iterable[str],
    selected_tests: Iterable[str],
) -> Dict[str, Path]:
    gd_scripts = [entry for entry in selected_scripts if entry and entry.strip()]
    if gd_scripts:
        return _resolve_gd_test_map(gd_scripts)
    return _resolve_named_test_map(
        GDS_TESTS,
        selected_tests,
        kind="GDScript runtime test",
    )


def _selected_fixture_consumer_sources(
    *,
    selected_cpp_tests: Iterable[str],
    run_cpp: bool,
    selected_gd_scripts: Iterable[str],
    selected_gd_tests: Iterable[str],
    run_gd: bool,
) -> Dict[str, Path]:
    """Resolve source files that the selected run will actually execute.

    Selection errors remain owned by their harness and are therefore omitted
    here; the harness will report them as a failed result. Both harness kinds
    contribute sources so a future C++ fixture consumer cannot accidentally
    inherit today's C++-only exemption.
    """
    selected: Dict[str, Path] = {}
    if run_cpp:
        try:
            cpp_tests = _resolve_named_test_map(
                CPP_TESTS,
                selected_cpp_tests,
                kind="C++ runtime test",
            )
        except ValueError:
            cpp_tests = {}
        selected.update({f"C++: {name}": path for name, path in cpp_tests.items()})

    if run_gd:
        try:
            gd_tests = _resolve_selected_gd_test_map(
                selected_gd_scripts,
                selected_gd_tests,
            )
        except (FileNotFoundError, ValueError):
            gd_tests = {}
        selected.update({f"GDScript: {name}": path for name, path in gd_tests.items()})
    return selected


def _direct_floor_governed_fixture_references(
    name: str,
    source: Path,
) -> set[str]:
    try:
        text = source.read_text(encoding="utf-8")
    except OSError as exc:
        raise RuntimeError(
            f"Could not inspect runtime scenario '{name}' for fixture use: {exc}"
        ) from exc

    # Read through the shared reader, not the bare pattern: a quoted path may
    # contain spaces, and the pattern alone cannot see one.
    direct_references = set(fixture_references_in(text))
    missing_direct_floors = sorted(
        reference
        for reference in direct_references
        if int(ASSET_MIN_SPLAT_COUNTS.get(reference, 0)) <= 0
    )
    if missing_direct_floors:
        raise RuntimeError(
            "Runtime scenario '{name}' references fixture(s) without a positive "
            "ASSET_MIN_SPLAT_COUNTS floor: {paths}".format(
                name=name,
                paths=", ".join(missing_direct_floors),
            )
        )
    return direct_references


def _validate_scenario_fixture_contracts() -> None:
    expected_sources = {
        **{f"C++: {name}": path for name, path in CPP_TESTS.items()},
        **{f"GDScript: {name}": path for name, path in GDS_TESTS.items()},
    }
    contract_names = set(SCENARIO_FIXTURE_CONTRACTS)
    expected_names = set(expected_sources)
    if contract_names != expected_names:
        missing = sorted(expected_names - contract_names)
        extra = sorted(contract_names - expected_names)
        raise RuntimeError(
            "Runtime scenario fixture contract is incomplete or stale: "
            f"missing={missing}, extra={extra}"
        )

    for name, source in expected_sources.items():
        contract = SCENARIO_FIXTURE_CONTRACTS[name]
        if contract.source.resolve() != source.resolve():
            raise RuntimeError(
                f"Runtime scenario fixture contract source mismatch for '{name}': "
                f"declared={contract.source}, registered={source}"
            )
        missing_floors = [
            fixture
            for fixture in contract.fixtures
            if int(ASSET_MIN_SPLAT_COUNTS.get(fixture, 0)) <= 0
        ]
        if missing_floors:
            raise RuntimeError(
                "Runtime scenario fixture contract for '{name}' references fixture(s) "
                "without a positive ASSET_MIN_SPLAT_COUNTS floor: {paths}".format(
                    name=name,
                    paths=", ".join(missing_floors),
                )
            )

        # Scan the complete registry, not only this run's selected scenarios.
        # Preparation remains selected-only below, while contract drift is a
        # deterministic guard failure even for an unselected scenario.
        direct_references = _direct_floor_governed_fixture_references(name, source)
        undeclared_direct = sorted(direct_references - set(contract.fixtures))
        if undeclared_direct:
            raise RuntimeError(
                "Registered runtime scenario '{name}' directly references fixture(s) "
                "missing from SCENARIO_FIXTURE_CONTRACTS: {paths}".format(
                    name=name,
                    paths=", ".join(undeclared_direct),
                )
            )


def _floor_governed_fixture_consumers(
    selected_sources: Dict[str, Path],
) -> Dict[str, tuple[str, ...]]:
    """Return selected scenarios whose explicit contract requires fixture prep."""
    _validate_scenario_fixture_contracts()
    consumers: Dict[str, tuple[str, ...]] = {}
    for name, source in selected_sources.items():
        registered_contract = SCENARIO_FIXTURE_CONTRACTS.get(name)
        if (
            registered_contract is None
            or registered_contract.source.resolve() != source.resolve()
        ):
            # An ad-hoc --gd-script has no reviewed dependency declaration. It
            # may construct a path or load it through a helper, so conservatively
            # preflight every governed fixture instead of inferring exemption
            # from source text.
            _direct_floor_governed_fixture_references(name, source)
            consumers[name] = tuple(sorted(ASSET_MIN_SPLAT_COUNTS))
            continue

        if registered_contract.fixtures:
            consumers[name] = registered_contract.fixtures
    return consumers


def _validate_hlod_profile_wiring(config: Dict[str, object]) -> None:
    # Every required native HLOD scenario: registry entry, source, in-memory fixture declaration and exactly one selection
    # in each required GPU profile, so none can be silently dropped.
    for scenario, source_name in (
            (HLOD_MAIN_VIEW_SCENARIO, "test_hlod_resident_main_view.gd"),
            (HLOD_RESIZE_VIEWS_SCENARIO, "test_hlod_streamed_resize_views.gd"),
            (HLOD_LIVE_OUTPUT_SCENARIO, "test_hlod_resize_live_output.gd"),
            (HLOD_CHANGING_RESOLUTION_SCENARIO, "test_hlod_changing_resolution.gd"),
            (HLOD_MOVING_NODES_SCENARIO, "test_hlod_moving_nodes.gd"),
            (ANIMATED_REGIONS_SCENARIO, "test_splat_region_animation.gd"),
            (COLOR_GRADING_SCENARIO, "test_splat_color_grading.gd"),
            (PHYSICS_INTERPOLATION_SCENARIO, "test_splat_physics_interpolation.gd"),
            (WORLD_CHANGE_SCENARIO, "test_splat_world_change.gd"),
            (WORLD_EFFECTOR_INTERPOLATION_SCENARIO, "test_world_effector_physics_interpolation.gd"),
            (WIND_EDGE_SCENARIO, "test_splat_wind_edge.gd"),
            (EFFECTOR_PUSH_SCENARIO, "test_splat_effector_push.gd"),
            (REST_COST_SCENARIO, "test_splat_rest_cost.gd"),
            (OMNI_SHADOW_SCENARIO, "test_splat_omni_shadow_faces.gd"),
            (SHADOW_ENERGY_SCENARIO, "test_splat_shadow_light_energy.gd"),
            (NORMALS_SCENARIO, "test_splat_normals_lighting.gd"),
            (LIGHT_LINEAR_SCENARIO, "test_splat_light_linear.gd"),
            (FLAT_SPLAT_SCENARIO, "test_flat_splat_projection.gd"),
            (TRANSPARENT_ORDER_SCENARIO, "test_splat_transparent_order.gd"),
            (OBJECT_REPLACEMENT_SCENARIO, "test_standalone_object_replacement.gd"),
            (EARLY_OBJECT_REPLACEMENT_SCENARIO, "test_standalone_object_replacement_early.gd"),
            (ATLAS_REPLACEMENT_SCENARIO, "test_standalone_atlas_replacement.gd"),
            (ATLAS_REGROW_SCENARIO, "test_standalone_atlas_regrow.gd"),
            (ATLAS_SAME_SIZE_SCENARIO, "test_standalone_atlas_same_size.gd"),
            (PACKED_PROJECTION_SCENARIO, "test_shared_asset_packed_projection.gd"),
            (OBJECT_COVERAGE_SCENARIO, "test_object_screen_coverage_unthinned.gd"),
            (OBJECT_RETURN_SCENARIO, "test_object_screen_return.gd"),
            (WORLD_UPGRADE_SCENARIO, "test_world_upgrade.gd")):
        source = RUNTIME_DIR / source_name
        if GDS_TESTS.get(scenario) != source or not source.is_file():
            raise ValueError(f"Required {scenario} registry/source is missing.")
        if not (HLOD_MAIN_VIEW_PROJECT / "project.godot").is_file():
            raise ValueError(f"Required {scenario} native project is missing.")
        contract = SCENARIO_FIXTURE_CONTRACTS.get(f"GDScript: {scenario}")
        if contract is None or contract.source != source or contract.fixtures != ():
            raise ValueError(f"Required HLOD scenario {scenario} must declare its in-memory fixture producer.")
        profiles = config.get("profiles", {})
        required = ("streaming-gpu-ci",) if scenario in (HLOD_LIVE_OUTPUT_SCENARIO, HLOD_CHANGING_RESOLUTION_SCENARIO) else HLOD_REQUIRED_PROFILES
        for name in required:
            profile = profiles.get(name, {}) if isinstance(profiles, dict) else {}
            if profile.get("gd_tests", []).count(scenario) != 1:
                raise ValueError(f"Required {name} must select {scenario} exactly once.")
            # Any rendering mode, never headless: "gpu-vulkan" is the host-resolved GPU mode the Linux runner uses
            # (master #1297 moved streaming-gpu-ci to it); "windows-vulkan" stays valid for a Windows host.
            if profile.get("fail_on_skip") is not True or profile.get("gd_mode") not in (
                    "gpu-vulkan", "windows-vulkan", "non-headless"):
                raise ValueError(f"Required {name} must execute native HLOD without skips.")


def _validate_gs_combined_1_profile_wiring(config: Dict[str, object]) -> None:
    # Both variants run in the gate's profile, exactly once, on a GPU, without skips (ADR 9.1).
    profiles = config.get("profiles", {})
    profile = profiles.get(GS_COMBINED_1_PROFILE) if isinstance(profiles, dict) else None
    if not isinstance(profile, dict):
        raise ValueError(f"Required profile {GS_COMBINED_1_PROFILE} is missing.")
    for required in (GS_COMBINED_1_PROJECT / "project.godot", GS_COMBINED_1_VERDICT, GS_COMBINED_1_EXPECTATIONS):
        if not required.is_file():
            raise ValueError(f"GS-COMBINED-1 requires {required.relative_to(ROOT)}.")
    for scenario in GS_COMBINED_1_SCENARIOS:
        if profile.get("gd_tests", []).count(scenario) != 1:
            raise ValueError(f"{GS_COMBINED_1_PROFILE} must select {scenario} exactly once.")
    if profile.get("gd_mode") != "gpu-vulkan" or profile.get("fail_on_skip") is not True:
        raise ValueError(f"{GS_COMBINED_1_PROFILE} must run on gpu-vulkan with fail_on_skip.")


def _validate_every_scenario_has_a_ci_profile(config: Dict[str, object]) -> None:
    # #891: a scenario that no CI profile selects never runs, and a run without it is green.
    profiles = config.get("profiles", {})
    covered = set()
    for name in CI_PROFILES:
        profile = profiles.get(name) if isinstance(profiles, dict) else None
        if not isinstance(profile, dict) or not profile.get("gd_tests"):
            raise ValueError(f"Required CI profile {name} is missing or selects no GDScript scenario.")
        covered.update(profile["gd_tests"])
    orphans = sorted(set(GDS_TESTS) - covered)
    if orphans:
        raise ValueError(f"No CI profile runs: {', '.join(orphans)}.")


def _validate_minimum_assertions(config: Dict[str, object]) -> None:
    minimums = config.get("minimum_assertions")
    if not isinstance(minimums, dict):
        raise ValueError("Scenario config field 'minimum_assertions' must be an object.")
    expected = (set(GDS_TESTS) | set(CPP_TESTS)) - set(_load_zero_assertion_allowlist(config))
    if set(minimums) != expected:
        raise ValueError(
            f"minimum_assertions: missing {sorted(expected - set(minimums))}, "
            f"unknown {sorted(set(minimums) - expected)}."
        )
    wrong = sorted(name for name, value in minimums.items() if type(value) is not int or value < 1)
    if wrong:
        raise ValueError(f"minimum_assertions must be integers of at least 1: {', '.join(wrong)}.")


def _apply_minimum_assertions(results: List[TestResult], minimums: Dict[str, int]) -> None:
    """Fail a scenario that passed with far fewer assertions than its CI runs show."""
    for result in results:
        minimum = minimums.get(result.name)
        if result.status != "passed" or minimum is None:
            continue
        assertions = result.completion["assertions"]
        if assertions < minimum:
            result.status = "failed"
            result.reasons = [
                f"Only {assertions} assertions, at least {minimum} are required "
                "(minimum_assertions in runtime_scenarios.json)."
            ]


def _load_scenario_config(path: Path) -> Dict[str, object]:
    with path.open("r", encoding="utf-8") as handle:
        raw = json.load(handle)

    if not isinstance(raw, dict):
        raise ValueError("Scenario config must be a JSON object.")

    version = raw.get("version")
    if not isinstance(version, int):
        raise ValueError("Scenario config field 'version' must be an integer.")

    default_profile = raw.get("default_profile")
    if not isinstance(default_profile, str) or not default_profile.strip():
        raise ValueError("Scenario config field 'default_profile' must be a non-empty string.")

    profiles = raw.get("profiles")
    if not isinstance(profiles, dict) or not profiles:
        raise ValueError("Scenario config field 'profiles' must be a non-empty object.")

    for profile_name, profile_config in profiles.items():
        if not isinstance(profile_name, str) or not profile_name.strip():
            raise ValueError("Scenario profile names must be non-empty strings.")
        if not isinstance(profile_config, dict):
            raise ValueError(f"Profile '{profile_name}' must be a JSON object.")

        cpp_tests = profile_config.get("cpp_tests", [])
        gd_tests = profile_config.get("gd_tests", [])
        godot_args = profile_config.get("godot_args", [])

        if not isinstance(cpp_tests, list) or not all(isinstance(value, str) for value in cpp_tests):
            raise ValueError(f"Profile '{profile_name}' field 'cpp_tests' must be a string list.")
        if not isinstance(gd_tests, list) or not all(isinstance(value, str) for value in gd_tests):
            raise ValueError(f"Profile '{profile_name}' field 'gd_tests' must be a string list.")
        if not isinstance(godot_args, list) or not all(isinstance(value, str) for value in godot_args):
            raise ValueError(f"Profile '{profile_name}' field 'godot_args' must be a string list.")

        if "cpp_timeout" in profile_config and not isinstance(profile_config["cpp_timeout"], int):
            raise ValueError(f"Profile '{profile_name}' field 'cpp_timeout' must be an integer.")
        if "gd_timeout" in profile_config and not isinstance(profile_config["gd_timeout"], int):
            raise ValueError(f"Profile '{profile_name}' field 'gd_timeout' must be an integer.")
        if "fail_on_skip" in profile_config and not isinstance(profile_config["fail_on_skip"], bool):
            raise ValueError(f"Profile '{profile_name}' field 'fail_on_skip' must be a boolean.")
        if "requires_renderer_proof" in profile_config and not isinstance(
            profile_config["requires_renderer_proof"], bool
        ):
            raise ValueError(f"Profile '{profile_name}' field 'requires_renderer_proof' must be a boolean.")
        if "gd_mode" in profile_config:
            gd_mode = profile_config["gd_mode"]
            valid_modes = {"headless", "non-headless", "windows-vulkan", "gpu-vulkan"}
            if not isinstance(gd_mode, str) or gd_mode not in valid_modes:
                raise ValueError(
                    f"Profile '{profile_name}' field 'gd_mode' must be one of: {', '.join(sorted(valid_modes))}."
                )

    if default_profile not in profiles:
        raise ValueError(
            f"default_profile '{default_profile}' is not defined in profiles: "
            f"{', '.join(sorted(str(name) for name in profiles.keys()))}"
        )

    _validate_zero_assertion_allowlist(raw.get("zero_assertion_allowlist", []))

    # The shipped CI profiles own this additional requirement. Custom/ad-hoc
    # configs retain their existing semantics; they cannot alter these lanes.
    if path.resolve() == DEFAULT_SCENARIO_CONFIG.resolve():
        _validate_hlod_profile_wiring(raw)
        _validate_gs_combined_1_profile_wiring(raw)
        _validate_every_scenario_has_a_ci_profile(raw)
        _validate_minimum_assertions(raw)

    return raw


# T3 (#891, ADR section 4.3): required fields of a zero_assertion_allowlist
# entry -- the programme's one waiver idiom (quarantine-manifest shape).
ZERO_ASSERTION_ALLOWLIST_FIELDS = ("scenario", "reason", "issue_url", "owner", "expires_utc")


def _validate_zero_assertion_allowlist(raw_entries: object) -> None:
    """Fail closed on any malformed zero_assertion_allowlist.

    Entry lifecycle (stated at design time, ADR section 2.10):
      - ENTRY: one diff adds the allowlist record (all fields, a real issue,
        an expiry) together with the scenario change that makes it emit
        `assertions: 0` plus a `no_assertions_reason`. A record without the
        emission is unused; the emission without a record fails the run.
      - EXIT: one diff removes the record together with the scenario change
        that makes it assert again. Either half alone is loud: a scenario
        asserting past a live record fails as STALE, and a zero-assertion
        scenario without a record fails as untracked. Expiry passing is the
        third loud exit, and it is loud HERE, at config load, on every run of
        every profile -- not only when the exempted scenario is selected --
        until the entry is renewed deliberately or removed.
    Membership is pinned: an entry naming a scenario outside the registry is a
    config error, so a renamed scenario cannot silently keep an exemption.
    """
    if not isinstance(raw_entries, list):
        raise ValueError("Scenario config field 'zero_assertion_allowlist' must be a list.")
    known_scenarios = set(GDS_TESTS.keys()) | set(CPP_TESTS.keys())
    seen: set[str] = set()
    for index, entry in enumerate(raw_entries):
        prefix = f"zero_assertion_allowlist[{index}]"
        if not isinstance(entry, dict):
            raise ValueError(f"{prefix} must be a JSON object.")
        for field_name in ZERO_ASSERTION_ALLOWLIST_FIELDS:
            value = entry.get(field_name)
            if not isinstance(value, str) or not value.strip():
                raise ValueError(f"{prefix} field '{field_name}' must be a non-empty string.")
        unknown_fields = sorted(set(entry.keys()) - set(ZERO_ASSERTION_ALLOWLIST_FIELDS))
        if unknown_fields:
            raise ValueError(f"{prefix} carries unknown field(s): {', '.join(unknown_fields)}.")
        scenario = str(entry["scenario"])
        if scenario not in known_scenarios:
            raise ValueError(
                f"{prefix} names unknown scenario '{scenario}'; allowlist membership is "
                "pinned to the registry (GDS_TESTS + CPP_TESTS)."
            )
        if scenario in seen:
            raise ValueError(f"{prefix} duplicates scenario '{scenario}'.")
        seen.add(scenario)
        expiry = _parse_allowlist_expiry(str(entry["expires_utc"]))
        if expiry is None:
            raise ValueError(
                f"{prefix} field 'expires_utc' is not a parseable ISO-8601 UTC timestamp."
            )
        # Codex review (PR #915 round 1): expiry must be loud on EVERY run, not
        # only on runs whose profile selects the exempted scenario -- otherwise
        # an expired entry for an unselected scenario survives silently, which
        # is the renewed-on-reflex rot the expiry exists to prevent. Same
        # posture as the quarantine manifest: staleness fails at load.
        if datetime.now(timezone.utc) >= expiry:
            raise ValueError(
                f"{prefix} for scenario '{scenario}' expired at {entry['expires_utc']}; "
                "renew it deliberately (new expiry + review) or remove it."
            )


def _load_zero_assertion_allowlist(scenario_config: Dict[str, object]) -> Dict[str, Dict[str, object]]:
    """Allowlist keyed by scenario name; config was already validated on load."""
    entries = scenario_config.get("zero_assertion_allowlist", [])
    allowlist: Dict[str, Dict[str, object]] = {}
    if isinstance(entries, list):
        for entry in entries:
            if isinstance(entry, dict) and isinstance(entry.get("scenario"), str):
                allowlist[entry["scenario"]] = entry
    return allowlist


def _build_renderer_proof_summary(
    results: List[TestResult],
    *,
    required: bool,
) -> Dict[str, object]:
    proof_tests: List[Dict[str, object]] = []
    for result in results:
        metrics = result.metrics if isinstance(result.metrics, dict) else {}
        proof_kind = metrics.get("renderer_proof_kind")
        proof_status = metrics.get("renderer_proof_status")
        if proof_kind is None and proof_status is None:
            continue
        status_text = str(proof_status or "unknown").strip() or "unknown"
        proof_tests.append(
            {
                "name": result.name,
                "result_status": result.status,
                "proof_kind": str(proof_kind or "unknown"),
                "proof_status": status_text,
                "reason": str(metrics.get("reason", "")),
                "asset_path": str(metrics.get("asset_path", "")),
                "visible_splats_max": metrics.get("visible_splats_max"),
                "visual_luma_variance_max": metrics.get("visual_luma_variance_max"),
                "visual_luma_range_max": metrics.get("visual_luma_range_max"),
                "visual_non_background_samples_max": metrics.get("visual_non_background_samples_max"),
                "visual_non_background_ratio_max": metrics.get("visual_non_background_ratio_max"),
            }
        )

    # A positive metrics line cannot substitute for scenario completion.
    passed = [entry for entry in proof_tests if entry["proof_status"] == "passed" and entry["result_status"] == "passed"]
    unavailable = [
        entry
        for entry in proof_tests
        if str(entry["proof_status"]).startswith("skipped")
        or str(entry["proof_status"]).startswith("unavailable")
    ]
    failed = [
        entry
        for entry in proof_tests
        if str(entry["proof_status"]) in {"failed", "failure", "error"}
        or (entry["proof_status"] == "passed" and entry["result_status"] != "passed")
    ]

    failure_reasons: List[str] = []
    if required and not proof_tests:
        failure_reasons.append("No renderer proof metrics were emitted by the selected runtime tests.")
    if required and not passed:
        failure_reasons.append("No renderer proof test reported renderer_proof_status=passed.")
    if required and unavailable:
        names = ", ".join(str(entry["name"]) for entry in unavailable)
        failure_reasons.append(f"Required renderer proof was unavailable or skipped: {names}.")
    if required and failed:
        names = ", ".join(str(entry["name"]) for entry in failed)
        failure_reasons.append(f"Required renderer proof failed: {names}.")

    status = "failed" if failure_reasons else ("passed" if required else "not_required")
    return {
        "required": required,
        "status": status,
        "passed": len(passed),
        "unavailable": len(unavailable),
        "failed": len(failed),
        "total": len(proof_tests),
        "failure_reasons": failure_reasons,
        "proof_tests": proof_tests,
    }


def _print_profiles(config: Dict[str, object], *, source: Path) -> None:
    profiles = config.get("profiles", {})
    default_profile = config.get("default_profile", "")
    print(f"[runtime] Scenario config: {source}")
    print("[runtime] Available profiles:")
    for profile_name in sorted(profiles.keys()):
        profile_config = profiles[profile_name]
        description = ""
        if isinstance(profile_config, dict):
            description = str(profile_config.get("description", "")).strip()
        default_tag = " (default)" if profile_name == default_profile else ""
        if description:
            print(f"  - {profile_name}{default_tag}: {description}")
        else:
            print(f"  - {profile_name}{default_tag}")


def _validate_summary_schema(summary: Dict[str, object]) -> List[str]:
    errors: List[str] = []
    required_fields = ("total", "passed", "failed", "skipped", "no_completion_marker", "duration", "tests")
    for field_name in required_fields:
        if field_name not in summary:
            errors.append(f"Missing summary field '{field_name}'.")

    for integer_field in ("total", "passed", "failed", "skipped", "no_completion_marker"):
        value = summary.get(integer_field)
        if not isinstance(value, int):
            errors.append(f"Field '{integer_field}' must be an integer.")
        elif value < 0:
            errors.append(f"Field '{integer_field}' must be >= 0.")

    duration = summary.get("duration")
    if not isinstance(duration, (int, float)):
        errors.append("Field 'duration' must be numeric.")
    elif duration < 0:
        errors.append("Field 'duration' must be >= 0.")

    tests = summary.get("tests")
    if not isinstance(tests, list):
        errors.append("Field 'tests' must be a list.")
        return errors

    # T3 (#891): the advisory no-completion-marker status is schema-legal during
    # ladder step 1 so an advisory scenario cannot flip schema_valid and re-fail
    # the run through the second term of the exit expression. The fail-closed
    # flip removes it from this vocabulary.
    allowed_statuses = {"passed", "failed", "skipped", NO_COMPLETION_MARKER_STATUS}
    for index, test_entry in enumerate(tests):
        prefix = f"tests[{index}]"
        if not isinstance(test_entry, dict):
            errors.append(f"{prefix} must be an object.")
            continue
        for required_key in ("name", "status", "reasons", "command", "duration", "exit_code", "metrics", "completion", "output_tail"):
            if required_key not in test_entry:
                errors.append(f"{prefix} missing '{required_key}'.")
        name = test_entry.get("name")
        if not isinstance(name, str) or not name.strip():
            errors.append(f"{prefix}.name must be a non-empty string.")
        status = test_entry.get("status")
        if not isinstance(status, str) or status not in allowed_statuses:
            errors.append(f"{prefix}.status must be one of {sorted(allowed_statuses)}.")
        reasons = test_entry.get("reasons")
        if not isinstance(reasons, list) or not all(isinstance(reason, str) for reason in reasons):
            errors.append(f"{prefix}.reasons must be a string list.")
        command = test_entry.get("command")
        if not isinstance(command, list) or not all(isinstance(part, str) for part in command):
            errors.append(f"{prefix}.command must be a string list.")
        test_duration = test_entry.get("duration")
        if not isinstance(test_duration, (int, float)) or test_duration < 0:
            errors.append(f"{prefix}.duration must be numeric >= 0.")
        exit_code = test_entry.get("exit_code")
        if not isinstance(exit_code, int):
            errors.append(f"{prefix}.exit_code must be an integer.")
        metrics = test_entry.get("metrics")
        if not isinstance(metrics, dict):
            errors.append(f"{prefix}.metrics must be an object.")
        completion = test_entry.get("completion")
        if not isinstance(completion, dict):
            errors.append(f"{prefix}.completion must be an object.")
        output_tail = test_entry.get("output_tail")
        if not isinstance(output_tail, list) or not all(isinstance(line, str) for line in output_tail):
            errors.append(f"{prefix}.output_tail must be a string list.")
        # #787: a failing scenario that produced output must carry it. Without this the key
        # could regress to an always-empty list and the summary would look well-formed while
        # losing the only diagnostic a crashed run ever emits. Timeouts and launch failures are
        # exempt, as is a clean exit with explicitly observed silence (#891). A
        # diagnostic without a completion marker must still retain its tail.
        elif (
            status == "failed"
            and not output_tail
            and test_entry.get("reasons")
            and exit_code not in HARNESS_SYNTHESIZED_EXIT_CODES
            and not (exit_code == 0 and isinstance(completion, dict)
                     and completion.get("marker_present") is False and completion.get("silent") is True)
        ):
            errors.append(f"{prefix}.output_tail must not be empty for a failed scenario.")

    if isinstance(tests, list):
        expected_total = summary.get("total")
        if isinstance(expected_total, int) and expected_total != len(tests):
            errors.append(
                f"Field 'total' ({expected_total}) does not match number of test entries ({len(tests)})."
            )
        # T3 (#891): the four status buckets must partition the run, so a new
        # status can never silently drop scenarios out of every counter.
        bucket_fields = ("passed", "failed", "skipped", "no_completion_marker")
        bucket_values = [summary.get(field_name) for field_name in bucket_fields]
        if isinstance(expected_total, int) and all(isinstance(v, int) for v in bucket_values):
            if sum(bucket_values) != expected_total:
                errors.append(
                    "Status buckets {buckets} sum to {total_buckets}, but 'total' is {total}.".format(
                        buckets="+".join(bucket_fields),
                        total_buckets=sum(bucket_values),
                        total=expected_total,
                    )
                )

    renderer_proof = summary.get("renderer_proof")
    if renderer_proof is not None:
        if not isinstance(renderer_proof, dict):
            errors.append("Field 'renderer_proof' must be an object when present.")
        else:
            status = renderer_proof.get("status")
            if status not in {"not_required", "passed", "failed"}:
                errors.append("renderer_proof.status must be one of ['failed', 'not_required', 'passed'].")
            required = renderer_proof.get("required")
            if not isinstance(required, bool):
                errors.append("renderer_proof.required must be a boolean.")
            proof_tests = renderer_proof.get("proof_tests")
            if not isinstance(proof_tests, list):
                errors.append("renderer_proof.proof_tests must be a list.")
            failure_reasons = renderer_proof.get("failure_reasons")
            if not isinstance(failure_reasons, list) or not all(
                isinstance(reason, str) for reason in failure_reasons
            ):
                errors.append("renderer_proof.failure_reasons must be a string list.")

    return errors


def run_gd_tests(
        config: GodotRunConfig,
        selected_scripts: Iterable[str],
        selected_tests: Iterable[str],
        zero_assertion_allowlist: Optional[Dict[str, Dict[str, object]]] = None,
) -> List[TestResult]:
    try:
        gd_tests = _resolve_selected_gd_test_map(selected_scripts, selected_tests)
    except (FileNotFoundError, ValueError) as exc:
        return [
            TestResult(
                name="GDScript Runtime Selection",
                command=[],
                duration=0.0,
                exit_code=1,
                stdout="",
                stderr=str(exc),
                status="failed",
                reasons=[str(exc)],
            )
        ]

    availability_error = _godot_binary_is_available(config.binary)
    if not availability_error:
        print(
            "[runtime] GDScript mode="
            f"{config.mode} fail_on_skip={'yes' if config.fail_on_skip else 'no'} "
            f"allow_skip_tests={len(config.allow_skip_tests)}"
        )
    results: List[TestResult] = []
    allow_skip_tests = set(config.allow_skip_tests)
    for name, script in gd_tests.items():
        try:
            if name in GS_COMBINED_1_SCENARIOS:
                _prepare_combined_artifacts(GS_COMBINED_1_SCENARIOS[name], start=True)
            command = _build_godot_command(config, script)
        except (ValueError, OSError) as exc:
            results.append(TestResult(name=name, command=[], duration=0.0,
                exit_code=1, stdout="", stderr=str(exc), status="failed", reasons=[str(exc)]))
            continue
        if availability_error:
            results.append(
                TestResult(
                    name=name,
                    command=command,
                    duration=0.0,
                    exit_code=127,
                    stdout="",
                    stderr=availability_error,
                    status="failed",
                    reasons=[availability_error],
                )
            )
            continue
        if name in GS_COMBINED_1_SCENARIOS:
            result = _run_gs_combined_1(name, command, timeout=config.timeout)
        else:
            result = run_command(name, command, cwd=ROOT, timeout=config.timeout)
        results.append(
            _classify_result(
                result,
                fail_on_skip=config.fail_on_skip,
                require_completion=config.require_completion,
                allow_skip_tests=allow_skip_tests,
                zero_assertion_allowlist=zero_assertion_allowlist,
            )
        )
    return results


def _source_commit() -> Optional[str]:
    """The commit of this checkout, or None when git cannot say."""
    try:
        completed = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "HEAD"],
            capture_output=True, text=True, timeout=60, check=False)
    except (OSError, subprocess.SubprocessError):
        return None
    return (completed.stdout.strip() or None) if completed.returncode == 0 else None


def _godot_version(godot_binary: str) -> Optional[str]:
    """What the tested binary prints for --version, or None. It ends with the build's short commit."""
    try:
        completed = subprocess.run([godot_binary, "--version"], capture_output=True, text=True, timeout=60, check=False)
    except (OSError, subprocess.SubprocessError):
        return None
    return _last_non_empty_line(completed.stdout) if completed.returncode == 0 else None


def summarise(results: List[TestResult]) -> Dict[str, object]:
    summary = {
        "total": len(results),
        "passed": sum(1 for r in results if r.status == "passed"),
        "failed": sum(1 for r in results if r.status == "failed"),
        "skipped": sum(1 for r in results if r.status == "skipped"),
        # Advisory cases only. Strict failures retain completion.marker_present=false.
        "no_completion_marker": sum(
            1 for r in results if r.status == NO_COMPLETION_MARKER_STATUS
        ),
        "duration": sum(r.duration for r in results),
        "tests": [
            {
                "name": r.name,
                "status": r.status,
                "reasons": r.reasons,
                "command": r.command,
                "duration": r.duration,
                "exit_code": r.exit_code,
                "metrics": r.metrics,
                # T3 (#891): marker presence + assertion count, for the soak
                # and the step-2 assertion floor.
                "completion": r.completion,
                # #787: always present so the key is uniformly validatable; populated only for
                # non-passing scenarios, where it is the only record of why the run died.
                "output_tail": r.output_tail(),
                "gpu_release_errors": {"count": len(r.gpu_release_errors()), "first": r.gpu_release_errors()[:3]},
            }
            for r in results
        ],
    }
    return summary


def _print_summary(summary: Dict[str, object]) -> None:
    print("\n=== Runtime Validation Summary ===")
    print(
        "[runtime] total={total} passed={passed} failed={failed} skipped={skipped} "
        "no_completion_marker={no_marker} duration={duration:.1f}s".format(
            total=summary["total"],
            passed=summary["passed"],
            failed=summary["failed"],
            skipped=summary["skipped"],
            no_marker=summary.get("no_completion_marker", 0),
            duration=summary["duration"],
        )
    )
    # T3 (#891) ladder step 1: an advisory result must be visibly advisory.
    advisory_tests = [
        entry
        for entry in summary.get("tests", [])
        if isinstance(entry, dict) and entry.get("status") == NO_COMPLETION_MARKER_STATUS
    ]
    for entry in advisory_tests:
        print(
            "[runtime] [ADVISORY] {name}: ran with no [RUNTIME_PASS] completion marker.".format(
                name=entry.get("name"),
            )
        )
    schema_valid = bool(summary.get("schema_valid", False))
    if schema_valid:
        print("[runtime] summary schema validation: ok")
    else:
        print("[runtime] summary schema validation: FAILED")
    print(json.dumps(summary, indent=2))


def main() -> int:
    args = _parse_args()
    ensure_build_dir()

    report_path = Path(args.report_path)
    if not report_path.is_absolute():
        report_path = (ROOT / report_path).resolve()
    else:
        report_path = report_path.resolve()

    scenario_config_path = Path(args.scenario_config)
    if not scenario_config_path.is_absolute():
        scenario_config_path = (ROOT / scenario_config_path).resolve()
    else:
        scenario_config_path = scenario_config_path.resolve()

    try:
        scenario_config = _load_scenario_config(scenario_config_path)
    except (OSError, json.JSONDecodeError, ValueError) as exc:
        print(f"[runtime] [FAIL] invalid scenario config: {exc}")
        return 1

    if args.list_profiles:
        _print_profiles(scenario_config, source=scenario_config_path)
        return 0

    cpp_build_config = CppBuildConfig(link_mode=args.cpp_link_mode)

    raw_profiles = scenario_config.get("profiles", {})
    if not isinstance(raw_profiles, dict):
        print("[runtime] [FAIL] scenario config has invalid 'profiles' section.")
        return 1

    profile_name = args.profile or str(scenario_config.get("default_profile", "")).strip()
    if not profile_name:
        print("[runtime] [FAIL] no profile selected and scenario config has no default_profile.")
        return 1
    if profile_name not in raw_profiles:
        print(
            "[runtime] [FAIL] unknown profile '{profile}'. available: {available}".format(
                profile=profile_name,
                available=", ".join(sorted(str(name) for name in raw_profiles.keys())),
            )
        )
        return 1

    profile_config = raw_profiles[profile_name]
    if not isinstance(profile_config, dict):
        print(f"[runtime] [FAIL] scenario profile '{profile_name}' must be an object.")
        return 1

    profile_cpp_tests = [str(name) for name in profile_config.get("cpp_tests", [])]
    profile_gd_tests = [str(name) for name in profile_config.get("gd_tests", [])]
    profile_godot_args = tuple(str(value) for value in profile_config.get("godot_args", []))
    profile_gd_mode = str(profile_config.get("gd_mode", "")).strip()
    requires_renderer_proof = bool(profile_config.get("requires_renderer_proof", False))
    cpp_timeout = int(profile_config.get("cpp_timeout", args.cpp_timeout))
    gd_timeout = int(profile_config.get("gd_timeout", args.gd_timeout))
    env_gd_mode = os.environ.get("GS_RUNTIME_GD_MODE")
    resolved_gd_mode = args.gd_mode or profile_gd_mode or env_gd_mode or "headless"
    if env_gd_mode and not args.gd_mode and profile_gd_mode and env_gd_mode != profile_gd_mode:
        print(
            "[runtime] Ignoring GS_RUNTIME_GD_MODE={env!r}; profile '{profile}' requires gd_mode={mode!r}.".format(
                env=env_gd_mode,
                profile=profile_name,
                mode=profile_gd_mode,
            )
        )

    selected_cpp_tests = args.cpp_test if args.cpp_test else profile_cpp_tests
    selected_gd_tests = args.gd_test if args.gd_test else profile_gd_tests
    should_run_cpp_harnesses = not args.skip_cpp and len(selected_cpp_tests) > 0
    if should_run_cpp_harnesses:
        try:
            cpp_build_config = _load_cpp_build_config(args.cpp_link_mode, args.cpp_build_manifest)
        except (OSError, json.JSONDecodeError, ValueError) as exc:
            print(f"[runtime] [FAIL] invalid C++ build configuration: {exc}")
            return 1
    allow_skip_tests = tuple(dict.fromkeys(str(name) for name in args.allow_skip_test if str(name).strip()))

    default_fail_on_skip = resolved_gd_mode != "headless"
    if args.fail_on_skip:
        fail_on_skip = True
    elif args.allow_skips:
        fail_on_skip = False
    elif "fail_on_skip" in profile_config:
        fail_on_skip = bool(profile_config.get("fail_on_skip"))
    else:
        fail_on_skip = default_fail_on_skip

    project_path = Path(args.project_path).resolve() if args.project_path else None
    gd_config = GodotRunConfig(
        binary=args.godot_binary,
        mode=resolved_gd_mode,
        timeout=gd_timeout,
        extra_args=tuple(profile_godot_args) + tuple(args.godot_arg),
        fail_on_skip=fail_on_skip,
        # Only an explicit advisory profile can opt out. Losing a CLI flag or
        # deleting a profile field must never waive proof of completion.
        require_completion=requires_renderer_proof or profile_config.get("fail_on_skip") is not False,
        allow_skip_tests=allow_skip_tests,
        project_path=project_path,
    )

    try:
        config_display = scenario_config_path.relative_to(ROOT)
    except ValueError:
        config_display = scenario_config_path
    print(
        f"[runtime] profile='{profile_name}' scenario_config='{config_display}' "
        f"cpp_tests={len(selected_cpp_tests)} gd_tests={len(selected_gd_tests)} "
        f"gd_mode={resolved_gd_mode} cpp_link_mode={cpp_build_config.link_mode}"
    )

    zero_assertion_allowlist = _load_zero_assertion_allowlist(scenario_config)

    try:
        # T7a (#895) + #935: the runtime consumer owns the final floor decision,
        # but only selected registered scenarios whose explicit contract declares
        # floor-governed fixtures need the producer. Resolve this after profile/CLI
        # selection across both harness kinds. Unregistered ad-hoc scripts preflight
        # conservatively because their indirect dependencies are unknown.
        selected_fixture_consumers = _floor_governed_fixture_consumers(
            _selected_fixture_consumer_sources(
                selected_cpp_tests=selected_cpp_tests,
                run_cpp=should_run_cpp_harnesses,
                selected_gd_scripts=args.gd_script,
                selected_gd_tests=selected_gd_tests,
                run_gd=not args.skip_gd,
            )
        )
        if selected_fixture_consumers:
            consumer_names = ", ".join(sorted(selected_fixture_consumers))
            print(f"[runtime] Fixture preflight required by: {consumer_names}")
            # The floor check validates the fixtures under
            # prepare_synthetic_assets.ASSET_CONSUMER_PROJECT_ROOTS -- the repo
            # root and the canonical test project. With --project-path pointing
            # somewhere else, Godot resolves res://tests/fixtures/... beneath
            # THAT project, so an undersized fixture there reaches the scenario
            # while the floor check reports green about two copies nobody loaded.
            #
            # Rejected rather than validated: preparing and floor-checking an
            # arbitrary project root is a real feature, and guessing at it here
            # would be the fail-open half of the trade. Refusing names the
            # limitation instead of quietly not enforcing what it advertises.
            if project_path is not None:
                known_roots = {
                    (ROOT / candidate).resolve()
                    for candidate in _asset_consumer_project_roots()
                }
                if project_path not in known_roots:
                    print(
                        f"[runtime] [FAIL] --project-path {project_path} is outside the "
                        "project roots the fixture floor check validates "
                        + ", ".join(sorted(str(r) for r in known_roots))
                        + "; a fixture consumer selected under it would run against "
                        "fixtures no floor was enforced on."
                    )
                    return 1
            ensure_synthetic_assets(args.godot_binary)
    except RuntimeError as exc:
        print(f"[runtime] [FAIL] {exc}")
        return 1

    all_results: List[TestResult] = []
    if should_run_cpp_harnesses:
        all_results.extend(
            run_cpp_harnesses(
                timeout=cpp_timeout,
                selected_tests=selected_cpp_tests,
                cpp_build_config=cpp_build_config,
                fail_on_skip=gd_config.fail_on_skip,
                require_completion=gd_config.require_completion,
                allow_skip_tests=gd_config.allow_skip_tests,
                zero_assertion_allowlist=zero_assertion_allowlist,
            )
        )
    if not args.skip_gd:
        all_results.extend(
            run_gd_tests(
                gd_config,
                args.gd_script,
                selected_gd_tests,
                zero_assertion_allowlist=zero_assertion_allowlist,
            )
        )

    _apply_minimum_assertions(all_results, scenario_config.get("minimum_assertions", {}))

    # A full required profile must not go green when its execution wiring drops
    # the migrated positive scenario. Named local subsets remain subsets.
    if profile_name in HLOD_REQUIRED_PROFILES and not args.gd_test and not args.gd_script:
        matches = [result for result in all_results if result.name == HLOD_MAIN_VIEW_SCENARIO]
        if len(matches) != 1:
            reason = "Required HLOD main-view result missing or duplicated in full profile."
            all_results.append(TestResult(name="Required HLOD Main View Execution", command=[],
                duration=0.0, exit_code=1, stdout="", stderr=reason, reasons=[reason]))

    if profile_name == "streaming-gpu-ci" and not args.gd_test and not args.gd_script:
        if sum(result.name == HLOD_LIVE_OUTPUT_SCENARIO for result in all_results) != 1:
            reason = "Required streamed HLOD live output result missing or duplicated in full profile."
            all_results.append(TestResult(name="Required HLOD Live Output Execution", command=[],
                duration=0.0, exit_code=1, stdout="", stderr=reason, reasons=[reason]))

    if profile_name == GS_COMBINED_1_PROFILE and not args.gd_test and not args.gd_script:
        names = [result.name for result in all_results]
        for scenario in GS_COMBINED_1_SCENARIOS:
            if names.count(scenario) != 1:
                reason = f"Required {scenario} result missing or duplicated in the {GS_COMBINED_1_PROFILE} profile."
                all_results.append(TestResult(name=f"Required {scenario} Execution", command=[],
                    duration=0.0, exit_code=1, stdout="", stderr=reason, reasons=[reason]))

    if not all_results:
        # "Nothing ran" is not "everything passed".
        reason = "No runtime scenario was executed."
        all_results.append(TestResult(name="Required Scenario Execution", command=[],
            duration=0.0, exit_code=1, stdout="", stderr=reason, reasons=[reason]))

    summary = summarise(all_results)
    summary["schema"] = REPORT_SCHEMA
    # Null when unknown; the release candidate gate refuses such a report (#1863).
    summary["commit"] = _source_commit()
    summary["godot_version"] = None if args.skip_gd else _godot_version(args.godot_binary)
    summary["profile"] = profile_name
    summary["gd_mode"] = resolved_gd_mode
    summary["scenario_config"] = str(config_display)
    summary["renderer_proof"] = _build_renderer_proof_summary(
        all_results,
        required=requires_renderer_proof,
    )
    schema_errors = _validate_summary_schema(summary)
    summary["schema_valid"] = len(schema_errors) == 0
    summary["schema_errors"] = schema_errors
    if schema_errors:
        for error in schema_errors:
            print(f"[runtime] [FAIL] schema: {error}")
    _print_summary(summary)

    report_path.parent.mkdir(parents=True, exist_ok=True)
    with report_path.open("w", encoding="utf-8") as handle:
        json.dump(summary, handle, indent=2)
    try:
        report_display = report_path.relative_to(ROOT)
    except ValueError:
        report_display = report_path
    print(f"[runtime] Report saved to {report_display}")

    renderer_proof = summary.get("renderer_proof", {})
    renderer_proof_failed = isinstance(renderer_proof, dict) and renderer_proof.get("status") == "failed"
    if renderer_proof_failed:
        for reason in renderer_proof.get("failure_reasons", []):
            print(f"[runtime] [FAIL] renderer proof: {reason}")

    return 0 if summary["failed"] == 0 and summary["schema_valid"] and not renderer_proof_failed else 1


if __name__ == "__main__":
    sys.exit(main())
