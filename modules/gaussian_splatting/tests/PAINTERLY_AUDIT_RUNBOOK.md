# Painterly Audit Runbook

> **Status: painterly is refused, and the screen-space pass is deleted.** The screen-space painterly pass
> (Sobel/brush resolve and composite) was not ported to the one render route (owner decision OD-4a) and has
> been removed from the tree (PR-11b-2a, #1611). Enabling painterly draws the world and the objects normally,
> without the effect, and the renderer reports the refusal: render stats `painterly_refusal_reason` =
> `painterly_pending_per_splat_stylisation` and `painterly_refused_frames`, plus a one-time warning. The
> legacy stat `stage_raster_painterly` stays and is always `false`.
>
> The painterly settings stay settable so that existing scenes load, but they have no effect. The per-splat
> painterly data (GaussianData, GSQ, writer, PLY loader, persistence, `PainterlyMaterial`) stays in the
> formats, for the per-splat stylisation that will replace the pass on real demand (OD-4).
>
> The regression harness (`scripts/tools/run_painterly_regression.gd`), the reference capture script
> (`scripts/tools/capture_painterly_references.gd`) and the CPU demo scenes
> (`modules/gaussian_splatting/tests/painterly_scenes/`) measured the removed pass and were deleted with it.
> There is no painterly image to audit today; this runbook only checks that the refusal is visible and that
> nothing disappears silently.

Use this runbook when validating issue `#815` scope (stability and demo readiness) after the removal.

## 1) Prerequisites

- Godot editor binary built with `tests=yes` (pass its full path in the commands below).
- Vulkan/RenderingDevice available for the GPU proof in step 3.
- Run from repository root.

## 2) Baseline CI guard checks

```bash
python3 tests/ci/run_module_tests.py --guard-only
```

Expected result:
- Static/render guards pass, including `check_painterly_test_non_vacuity.py`: a GDScript test that turns
  painterly on must read the refusal probe, and the product must still publish it (record call, counter,
  stats keys, and no painterly raster path in `render_pipeline_stages.cpp`).
- Command exits `0`.

## 3) GPU proof of the refusal

The proof is `_run_painterly_refusal_proof()` in `tests/runtime/test_hlod_resident_main_view.gd`, in the
`Resident HLOD Main View` scenario of the `streaming-gpu-ci` profile:

```bash
python3 tests/runtime/run_runtime_validation.py --godot-binary <path to godot> \
  --profile streaming-gpu-ci --gd-test "Resident HLOD Main View"
```

It runs three scenes (`whole`, `paged`, `no_world`). With painterly on, each scene must report the one
refusal key, a refusal counter that rose by at least 9 over 10 stable frames, the route
`active`, and drawn content (the wall in the two world scenes, the object in `no_world`). The world in `paged`
must still stream (`hlod_streaming`).

## 4) Readiness verdict (`815_ready`)

`tests/ci/collect_production_evidence.ps1` decides `815_ready` with `tests/ci/painterly_refusal_evidence.py`
from the runtime report of step 3 (`tests/runtime/runtime_validation_report_streaming_gpu_ci.json` in CI).
It is fail-closed: a missing, unreadable or incomplete report is `NOT_RUN`, never ready. To check a local
report:

```bash
python3 tests/ci/painterly_refusal_evidence.py <runtime report json>
```

## 5) Smoke checks (no readiness)

These still run, but they assert only the property surface and toggle safety. They are not evidence of a
painterly image or of the refusal:

- `godot --headless --path tests/examples/godot/test_project --script res://scenes/painterly_test.gd`
  (prints `PAINTERLY_TEST_PASSED`; its `SCOPE` line says what it does not establish).
- `tests/examples/godot/test_toggle_painterly.gd` (the toggle smoke the evidence collector records as
  `painterly_toggle_smoke`; it prints visibility and asserts nothing).

## 6) Known limitations

- The refusal proof runs on the GPU lane only; headless runs without a RenderingDevice cannot show it.
- Painterly has no visible effect until per-splat stylisation is ported. See
  `docs/development/known-public-alpha-limitations.md`.
