# Gaussian Splatting ProjectSettings — migration notes

One authoritative place describing the supported
`rendering/gaussian_splatting/*` ProjectSettings surface after the settings
remediation tracked by [#162](https://github.com/klausi3D/godotGS/issues/162),
and the migration path for any key that was removed, renamed, or turned into a
read-only alias.

If you are updating a `project.godot` or saved content authored before this
cleanup, this page tells you what to change and why — no need to reverse-engineer
it from source.

## Where the surface is defined

- **Inventory + labels:** `modules/gaussian_splatting/config/project_settings_manifest.json`
  (every key, its `publicness`, `visibility`, `scope`, and notes).
- **Public-settings change record:** `modules/gaussian_splatting/config/project_settings_public_api_baseline.json`
  (`public_settings[]` and `retired_settings[]`), enforced by
  `modules/gaussian_splatting/tests/check_project_settings_manifest.py`. The guard
  compares the baseline against the default branch's history: the merge-base with
  `origin/main`, `main`, `origin/master` or `master`, or the ref in
  `GS_PROJECT_SETTINGS_MANIFEST_BASE_REF`. It rejects deleting a key that is present
  there without a `retired_settings` record. It does not cover a stacked PR's own base,
  and it is skipped when none of those refs resolves. During the public alpha it
  is **not** a stability promise; see [API Stability](../development/api-stability.md).
- **Design rationale + labeling rules:** [`docs/architecture/gaussian-project-settings-contract.md`](../architecture/gaussian-project-settings-contract.md).
- **Generated reference of live keys:** [`docs/reference/project-settings.md`](project-settings.md).

The manifest and baseline are the source of truth; this document is the
human-readable migration companion.

## Deprecation lifecycle

> **During the public alpha there is no deprecation period** (maintainer decision,
> 2026-09-27; see [API Stability](../development/api-stability.md)). Settings may be
> renamed or removed in any release without passing through an alias. The lifecycle below
> describes how the renames listed on this page were handled; it is not a commitment for
> the next one, and nothing enforces it. For keys present in the default branch's
> history (see above), the guard requires a removed key to be *recorded*, not to be
> aliased first. A deprecation lifecycle begins at v1.0.

The renames listed below were handled like this. A renamed key is not deleted immediately. It becomes a **read-only deprecated
alias**:

1. The **canonical** key is what the supported surface uses going forward.
2. The old (alias) key is still **read** as a fallback — but only when the
   canonical key is not explicitly set — and reading it emits a **one-time
   deprecation `WARN`** per session.

To stop the warning and move to the supported key, **manually** set the canonical
key (or rename the old key to it) in `project.godot` / the Project Settings
dialog. The engine does **not** automatically migrate the value on a normal
project save — the old key persists until you change it. (The module's
`save_to_project_settings()` helpers do rewrite the canonical key and clear the
alias, but they run only from an init-time *validation-failure* reset that also
restores defaults — not a value-preserving migration, and not something a normal
save triggers.)

So existing projects keep working unchanged; they just log one deprecation warning
per session until the old key is manually renamed. A removed (not aliased) key has
no runtime effect at all — delete any `project.godot` entry for it at your
convenience.

## Removed keys

These were registered but had **no runtime effect** (never read, or read but
never reaching the render path). Removing them changes no behavior. Delete any
`project.godot` entry; there is nothing to migrate to. Keys whose underlying
feature is planned carry a tracking issue for a future, deliberate
re-introduction.

If a project still sets one of the keys recorded in `retired_settings[]`, the engine lists it in
one warning at startup, in the editor and in the running game. The `data/*` keys at the end of
the table have no such record and are not listed.

| Removed key (`rendering/gaussian_splatting/…`) | Why it was inert | Future work |
| --- | --- | --- |
| `compression/adaptive_chunk_size` | configured feature not implemented; value never consumed | [#482](https://github.com/klausi3D/godotGS/issues/482) |
| `compression/max_chunk_size` | loaded/validated by `QuantizationConfig` but unused in chunk construction | [#482](https://github.com/klausi3D/godotGS/issues/482) |
| `compression/min_chunk_size` | loaded only for a cosmetic compression-ratio log line | [#482](https://github.com/klausi3D/godotGS/issues/482) |
| `debug/enable_mainloop_probes` | registered but never read | — |
| `debug/layout_hint_validation_strict` | alias of `streaming/layout_hint_validation_strict`, removed with it | — |
| `max_gpu_buffer_count` | registered but never read | — |
| `pipeline/enable_two_stage_sort` | configured feature not implemented; value never consumed | [#481](https://github.com/klausi3D/godotGS/issues/481) |
| `pipeline/sh_amortization_disable_on_visibility_change` | validated by `PipelineFeatureSet` but never reaches `render_params` | [#487](https://github.com/klausi3D/godotGS/issues/487) |
| `pipeline/sh_amortization_visibility_threshold` | validated by `PipelineFeatureSet` but never reaches `render_params` | [#487](https://github.com/klausi3D/godotGS/issues/487) |
| `sorting/hybrid_batch_size` | configured feature not implemented; value never consumed | [#480](https://github.com/klausi3D/godotGS/issues/480) |
| `sorting/hybrid_trigger_elements` | configured feature not implemented; value never consumed | [#480](https://github.com/klausi3D/godotGS/issues/480) |
| `sorting/onesweep_max_elements` | read/sanitized but the AUTO selector uses only the two documented strategy boundaries | — (incoherent under the 2-boundary AUTO model) |
| `streaming/async_io_enabled` | registered but never read | — |
| `streaming/layout_hint_validation_strict` | checked the layout of the chunk-streaming route, whose code is deleted | — |
| `streaming/sh_progressive_load` | configured feature not implemented; value never consumed | [#483](https://github.com/klausi3D/godotGS/issues/483) |
| `data/use_float16_storage` | selected a Float16 GPU layout that no shader could read; `is_float16_storage_enabled()` had zero callers | — (the layout saved nothing: it narrowed fields then padded back to the same 144 bytes) |
| `data/float16_positions` | fed only the above; never reached any shader | — |
| `data/float16_rotations` | fed only the above; never reached any shader | — |
| `data/float16_sh_coefficients` | fed only the above; never reached any shader | — |
| `data/enable_position_quantization` | Float16-path flag; unrelated to the live per-chunk quantized path, which is governed by `compression/per_chunk_quantization` | — |
| `data/quantization_chunk_size` | Float16-path value with no consumer; the shipping quantized path sizes chunks from the streaming system, not this key | — |

**`debug/enable_state_guardrails`** was also removed (with its
`GaussianSplatRenderer` node property and the
`set_debug_state_guardrails_enabled` / `get_debug_state_guardrails_enabled`
methods). Its only gate had already been deleted, so the toggle was inert
(stored but never consumed) and it was not part of the public API baseline — so,
unlike the keys above, it has **no `retired_settings[]` record** (that list only
tracks retired *baseline* keys). No migration is needed; remove any
`project.godot` entry or node override.

## Settings of the chunk-streaming route

The route is deleted, and all `streaming/*` settings went with it, as did `lod/blend_distance`, `lod/blend_enabled`,
`lod/diagnostic_logging` (with its older name `lod/debug_visualization`), `lod/hysteresis_zone`, `lod/num_levels`,
`lod/opacity_fade_enabled`, `lod/sh_reduction_enabled` and `lod/splat_skip_enabled`. Nothing read them any more. A project
that still sets one loads normally and gets one warning at startup that lists them; delete them from `project.godot`.

| Removed key | Use instead |
| --- | --- |
| `streaming/vram_budget_mb` | `hlod/route_vram_budget_mb` (0, the default, is the limit of the graphics card). The value is not carried over. |

## Renamed keys (read-only deprecated aliases)

The old key still works as a read-only fallback and logs a one-time deprecation
warning (see [Deprecation lifecycle](#deprecation-lifecycle)). Move to the
canonical key by renaming it manually — the value is not auto-migrated on save.

| Old key (`rendering/gaussian_splatting/…`) | Canonical key (`rendering/gaussian_splatting/…`) | Why renamed |
| --- | --- | --- |
| `sorting/target_sort_time_ms` | `diagnostics/sort_target_time_ms` | it is a diagnostics/telemetry target, not a sorting control ([#168](https://github.com/klausi3D/godotGS/issues/168)) |
| `gpu_sorting/target_sort_time_ms` | `diagnostics/sort_target_time_ms` | older spelling of the same key; `sorting/…` is the intermediate alias ([#168](https://github.com/klausi3D/godotGS/issues/168)) |
| `pipeline/enable_all_experimental` | `pipeline/enable_all_pipeline_experimental` | old name wrongly implied engine-wide scope ([#169](https://github.com/klausi3D/godotGS/issues/169)) |

Read precedence for the target-sort-time family is
`diagnostics/sort_target_time_ms` → `sorting/target_sort_time_ms` →
`gpu_sorting/target_sort_time_ms` → default; the first explicitly set key wins.

## Removed manager flag

Delete `rendering/gaussian_splatting/gpu_sorting_enabled` from `project.godot`.
The engine lists it in the startup warning for retired settings. This flag only
reported its stored value and never selected a sorting algorithm.

In code that uses `GaussianSplatManager`, remove the old `gpu_sorting_enabled` property,
`set_gpu_sorting_enabled()`, `is_gpu_sorting_enabled()` and the `gpu_sorting_enabled`
entry of `get_global_stats()`. There is no equivalent flag. For the requested
sorting policy, use `get_sorting_config()`. The policy can differ from the actual
sort path, for example when the instance pipeline refuses forced CPU sorting.

## Ownership boundaries (intentionally not global settings)

Some behavior is deliberately owned somewhere other than a global
ProjectSetting. Do not expect a project-wide key for these:

- **Per-renderer node properties with a project-wide default.** The culling
  knobs `culling/visibility_threshold`, `culling/opacity_aware_bounds`, and
  `cull/overflow_autotune_enabled` are ProjectSettings that only seed the
  **default** for the matching `GaussianSplatRenderer` property
  (`cull/visibility_threshold`, `cull/opacity_aware_culling`,
  `cull/overflow_autotune_enabled`). A per-node value set in the inspector or from script
  overrides the project default; `GPUCuller::update_culling_settings()` applies
  the precedence.
- **Per-node debug toggles.** `debug/enable_pipeline_trace`,
  `debug/enable_splat_audit`, and `debug/splat_audit_sample_count` are bound
  `GaussianSplatRenderer` node properties (with a raw ProjectSettings read as the
  seed). Prefer setting them per node when you only want to instrument one
  renderer.
- **Per-asset / import-time controls.** Import and decode defaults are captured
  into the imported asset at import time; changing the ProjectSetting later does
  not retroactively rewrite already-imported `.gsplatworld` content — re-import
  to pick up new defaults.
- **Test-only and diagnostic levers.** Keys under `scope: debug` /
  `scope: diagnostic` (e.g. `sorting/validate_sorted_output`,
  `gpu_sorting/enable_stage_timestamps`, `gpu_sorting/enable_prefix_readback`,
  `gpu_sorting/debug_validate_prefix`,
  `gpu_sorting/profiling_preserve_gpu_timestamps`) are advanced
  debug/profiling instrumentation. They are editor-visible and settable via
  ProjectSettings (`PROPERTY_USAGE_NO_EDITOR` is a no-op for ProjectSettings —
  see [#491](https://github.com/klausi3D/godotGS/issues/491)) but are not general
  runtime controls; several force GPU sync stalls and should stay off in
  shipping projects.

## History

This surface was cleaned up across the S1–S7 slices under
[#162](https://github.com/klausi3D/godotGS/issues/162): dead-key removals
(#488), renames to canonical names with aliases (#489), and label/de-dup of the
debug/profiling hooks plus removal of the inert `enable_state_guardrails` (#490).
Earlier slices wired or truthfully documented the remaining public keys.
