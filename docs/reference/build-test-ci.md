# Build / Test / CI Command Reference

Use this page when you already know you need a build, test, or CI command.
For the main build walkthrough, start with [Build from Source](../BUILDING.md).

## Build

- Base editor builds: use the canonical [Build from Source](../BUILDING.md) page.
- First visible result after a successful build: use [First Run](../getting-started/quick-start.md).

For test-enabled editor builds:

```bash
scons platform=<platform> target=editor dev_build=yes tests=yes -j<jobs>
```

> **Binary naming:** `dev_build=yes` adds a `.dev` segment to the output binary name.
> For example, Windows produces `bin/godot.windows.editor.dev.x86_64.exe`
> (not `bin/godot.windows.editor.x86_64.exe`).

## Test Runners

- Baseline QA:
  - `python3 tests/ci/run_baseline_qa.py --godot <module-built-binary>`
- Module checks/tests:
  - `python3 tests/ci/run_module_tests.py --guard-only`
  - `python3 tests/ci/run_module_tests.py --godot-binary <module-built-binary>`
  - `--guard-only` includes the renderer release-gate contract check.
  - `--skip-guards` runs only the guards that need the binary (runtime-validation real-producer
    capture, StringName orphan count) before the doctest lanes; the PR CI uses it because the
    required `agentic-pr-gate` already ran the rest of the guard phase.
  - `--guard-self-tests auto` (used by `agentic-pr-gate`) skips the path-gated guard self-tests
    when the diff against the review base touches none of their inputs; the default `always`
    runs all of them (nightly and every local run).
  - `--lane-report <path>` additionally writes the per-lane ledger below as JSON (see [Per-lane result ledger](#per-lane-result-ledger)).
- Runtime validation:
  - `python3 tests/runtime/run_runtime_validation.py --godot-binary <module-built-binary> --profile headless-ci`
  - Always pass `--profile`. Without it the runner uses the scenario config's `default_profile`, which is
    `release-ci`: the non-headless suite with a required renderer proof, which needs a GPU and a display.
    `headless-ci` is what baseline QA runs; `--gd-mode` defaults to the profile's own mode.
    `--list-profiles` prints every profile and marks the default.
  - GS-COMBINED-1 gate (GPU, both variants): `python3 tests/runtime/run_runtime_validation.py --godot-binary <module-built-binary> --profile gs-combined-1 --gd-mode gpu-vulkan --skip-cpp --fail-on-skip`.
    Reported by `.github/workflows/gs_combined_1.yml`, not a required check yet; see `tests/runtime/README.md`.
    On `pull_request` that workflow is path-filtered, so a PR outside the filtered paths reports no `GS-COMBINED-1`
    status at all. Before the check is made required, replace the path filter with in-job change detection (a job that
    always runs and reports), or unrelated PRs block on a check that never reports.
  - GS-ROOM-1, the playable room (GPU): `python3 tests/runtime/gs_room_1.py play|capture|compare|check`. Nightly except Sundays on a
    real scan through `.github/workflows/gs_room_1.yml`, report-only; see `tests/runtime/README.md`.
- Benchmark suite:
  - `python3 tests/runtime/run_benchmark.py --godot-binary <module-built-binary> --profile everything`
- GPU test harness (visual gate):
  - `python3 tests/ci/run_gpu_harness.py --batch CompositorHazard --godot <module-built-binary>`
  - Direct doctest invocation: `<module-built-binary> --gs-gpu-test --test-case="*HazardRepro*"`

For module-only build commands and SCons targets, see [Gaussian Splatting Build and Test Guide](../../modules/gaussian_splatting/docs/BUILD_AND_TEST.md). For test-runner overviews, see [Tests Overview](../../tests/README.md).

## Per-lane result ledger

`tests/ci/run_module_tests.py` declares 39 doctest lanes in `MODULE_TEST_FILTERS`:
**35 strict, 4 advisory** (`strict=False`), as derived at the time of writing.

These counts are **derived, not hand-tallied** — re-derive them from the tuple itself
(`strict` is index 3) rather than recounting the source by eye, which is how they last
drifted:

```
python -c "import importlib.util,sys; s=importlib.util.spec_from_file_location('r','tests/ci/run_module_tests.py'); m=importlib.util.module_from_spec(s); sys.modules['r']=m; s.loader.exec_module(m); f=m.MODULE_TEST_FILTERS; print(len(f),'lanes;',sum(1 for x in f if x[3]),'strict;',sum(1 for x in f if not x[3]),'advisory')"
```

When an advisory lane fails the ordinary way — the lane process exits nonzero, or crashes —
the failure is **tolerated and does not itself fail the run**. The same holds when it executes
nothing or self-skips its coverage. Since doctest exits nonzero whenever a test fails, that
covers the normal shape of an advisory failure.

**Two outcomes still fail the run for _any_ lane, `strict` or not**, and the claim above
does not extend to them: a lane that exits 0 while its doctest summary reports failures, and
a lane that exits 0 with no doctest summary at all. Both are harness anomalies rather than
ordinary test failures, and both are recorded as `FAIL` (see the table). Read "advisory" as
"failures of the ordinary shape are tolerated", not as an unconditional exemption.

Since #705 the runner records what each lane actually did. **The ledger reports; it gates
nothing** — see [`docs/architecture/adr-advisory-lane-ledger.md`](../architecture/adr-advisory-lane-ledger.md).

One line per lane, in lane order:

```
[module-tests][lane-result] lane=<name> strict=<0|1> outcome=<OUTCOME> passed_tests=<n> passed_assertions=<n> failed_tests=<n> failed_assertions=<n> skipped_markers=<n> exit_code=<n> exit_code_reported=<0|1> summary_reported=<0|1> zero_coverage=<0|1|-1>
```

`exit_code_reported=0` means **no return code exists** for that lane — it was never
attempted, or the process could not be launched — and `exit_code` is then the `-1`
placeholder. Read `exit_code` only when `exit_code_reported=1`, because `-1` is also a return
code a real process produces: `subprocess` reports a POSIX `SIGHUP` termination as `-1`. The
`-1`-means-unknown convention is safe for the *counts* (no count can be negative) and unsafe
for an exit code, which is why the availability is carried beside the value (#822 round 10).

`summary_reported=1` means doctest printed a summary — **not** that anything ran; a
`0 passed | 0 failed` summary is reported and executes nothing. (It was called `executed`
until #822 round 4; renamed rather than redefined, because a rename breaks a parser loudly
while a silent change of meaning does not.)

`zero_coverage=1` means the lane executed no coverage, derived from **passed + failed**
counts. A lane in which every test fails has both *passed* counts at zero while having
executed the most coverage of any shape there is, so a passed-only derivation would file
the maximally-informative case under "nothing ran" — the exact inverse of what this field
exists to expose. `zero_coverage=1` together with a nonzero failed count is a
self-contradictory record and is reported as a harness-integrity failure.

| `OUTCOME` | Meaning | Exit code effect |
| --- | --- | --- |
| `PASS` | exit 0 with real executed coverage | none |
| `FAIL` | strict lane failed/crashed, or any lane exited 0 with a missing/failing summary | run fails |
| `ADVISORY-FAIL` | advisory lane failed or crashed | **none — does not itself fail the run** |
| `ADVISORY-NO-COVERAGE` | advisory lane executed nothing (0 passed tests or 0 passed assertions — this path is only reached once failures are known to be 0, so passed *is* the executed total here) | **none — does not itself fail the run** |
| `UNAVAILABLE` | binary has no `--test` support | fails only in strict tests-unavailable mode |
| `QUARANTINE-TOLERATED` | known failure tolerated per `tests/ci/quarantine_manifest.json` | none |
| `QUARANTINE-REJECTED` | quarantine entry stale/misconfigured | run fails |
| `NOT-RUN` | the runner never reached this lane (an earlier lane aborted the run) | none |

A count of `-1` means **not known** (the lane produced no doctest summary), never zero.
`NOT-RUN` lanes are printed rather than omitted: an absent lane reading as a passed lane is
the defect this ledger exists to remove.

After the per-lane block, printed unconditionally — including when `advisory_failures=0`, so
that absence of output can never be read as absence of failures:

```
[module-tests][lane-ledger] lanes=<n> strict_lanes=<n> advisory_lanes=<n> advisory_failures=<n> advisory_zero_coverage=<n> quarantine_tolerated=<n> unavailable=<n> quarantine_rejected=<n> fail_outcomes=<n> run_ending_outcomes=<n> passed=<n> not_run=<n>
[module-tests][lane-ledger] ADVISORY-RED lane=<name> reason=<failed|no-coverage|nonzero-exit-no-test-failures|crashed>
```

`fail_outcomes` counts lanes whose outcome was `FAIL` — that and nothing more. It is
deliberately **not** called `strict_failures`: an advisory lane also records `FAIL` when it
exits 0 with a missing or failing summary, so counting `FAIL` outcomes as strict failures
could print `strict_lanes=0 strict_failures=1` and charge an advisory harness anomaly to a
strict lane. The strict/advisory split is derived from each lane's declared `strict` flag
and is in the JSON as `fail_outcomes_on_strict_lanes` / `fail_outcomes_on_advisory_lanes`.

`run_ending_outcomes` counts lanes whose outcome **ended the run**, whatever that outcome
was. Read this one, not `fail_outcomes`, for "did a lane stop this run": `UNAVAILABLE` under
strict tests-unavailable mode and `QUARANTINE-REJECTED` both abort the lane loop and set the
exit code while recording no `FAIL`, so a gated run can legitimately report
`fail_outcomes=0`. It is derived from each record's `ended_run` — the flag the loop sets from
the value it actually broke on — so a future abort path is counted the day it is added. (The
field was called `gating_failures` until #822 round 10 and counted only `FAIL`; it was
renamed rather than widened in place, so a stale consumer breaks loudly instead of silently
reading a number whose meaning changed. `schema_version` is now `2`.)

`advisory_zero_coverage` counts advisory lanes whose `zero_coverage` is 1, **whatever their
outcome**. It is not tied to the `ADVISORY-NO-COVERAGE` outcome, because a lane can execute
nothing while its outcome is `ADVISORY-FAIL`, `QUARANTINE-TOLERATED` or `FAIL`; counting it
from the outcome alone under-reported the very thing the field exists to expose. A lane that
produced no doctest summary has `zero_coverage=-1` (not knowable) and is never counted.

**An `ADVISORY-RED` line means that lane failed, crashed, or executed nothing, and that
outcome did not itself fail the run.** (It does *not* mean the run passed: the loop
continues after an advisory failure, so a later strict lane can still fail — read
`run_ending_outcomes` for that.) It is not a warning about a future problem; it is a lane
outcome that nothing gates on today, and `reason=` says which kind:

| `reason=` | What was observed |
| --- | --- |
| `failed` | the doctest summary reports failed tests or assertions |
| `no-coverage` | the lane executed nothing — whatever its outcome or exit code |
| `nonzero-exit-no-test-failures` | tests **ran** and passed, and the process still exited nonzero (teardown/harness failure, not a test failure) |
| `crashed` | no doctest summary at all — the lane died before reporting |

**The rows are in evaluation order**, first match wins, and the row order is asserted
against the order of the `return` statements in `advisory_red_reason()` — a table that
merely *claims* to be the evaluation order is a copy that drifts. `no-coverage` is checked
**before** `nonzero-exit-no-test-failures`: a lane that exits nonzero after printing a
summary in which nothing ran is a no-coverage lane, and reporting it as a teardown failure
would tell a reader that tests ran and passed when none ran. `crashed` is last because it is
the fallback for "there was no summary to read at all": `no-coverage` requires
`zero_coverage=1` exactly, and `-1` ("not knowable", no summary) reports `crashed`.

`nonzero-exit-no-test-failures` exists because "a summary was printed, therefore tests
failed" is wrong, and reporting it as `failed` would announce a test failure where none
occurred. `_classify_quarantined_lane_outcome()` already draws the same distinction.

Arming those lanes is #705 / #519, and must be done against the measured values this ledger
produces — not a guessed threshold. The first full measured run (2026-08-03) reported
`advisory_failures=0` with one `ADVISORY-RED … reason=no-coverage`; see the ADR for what
that does and does not license.

`--lane-report <path>` writes the same records as JSON
(`{schema_version, baseline_note, generated_utc, lane_loop_exit_code, lanes, totals}`).
`lane_loop_exit_code` is narrowly named on purpose: it is what the **lane loop** returned,
which is not the same claim as "the process that wrote this file exited with it". The order
is run the lanes → print the block → check ledger integrity → write, so a ledger that fails
its integrity check is never written, and a write that fails leaves the *previous* report on
disk — in both cases the process exits nonzero while the path holds an older report
describing a different run. After a successful write nothing else changes the exit code, so a
freshly written report and its process do agree; a consumer that cannot tell the two cases
apart must read `generated_utc` rather than assume the file is this run's. The file is a build
output and must stay untracked. It is rejected together with `--guard-only`, where it could
only produce an empty report. An unwritable path fails the run rather than being skipped —
checked before the lanes run, using a sibling probe file so an existing report is never
truncated. The preflight additionally rejects the destination classes the sibling probe
structurally cannot see, because "can I create a file next to this path" is a different
question from "can I replace this path": an existing **directory** (or any other non-regular
file), and an existing file this process may not write (the Windows read-only attribute, a
POSIX mode without write permission). Without those checks the run executes every lane
before `os.replace()` finally raises. What the preflight deliberately does **not** claim is
that the write will succeed: a destination can be opened by another process without delete
sharing, have its permissions changed, or lose its parent directory afterwards — unavoidable
time-of-check/time-of-use races that no probe can rule out, which is why the end-of-run write
still fails closed on its own. A ledger that fails its own integrity check is **not written at all**, so a
known-untrustworthy report can never replace the last valid measurement; the refusal is
printed and the full block is on stdout regardless. The write itself is
serialize-then-temp-then-`os.replace`, so the destination is
either the previous report or the complete new one, never empty or partial.

The ledger's own unit test (`tests/ci/test_run_module_tests_lane_ledger.py`) runs in the
`--guard-only` lane; it asserts exit-code parity per outcome class and ledger completeness
against `MODULE_TEST_FILTERS` — plus, on a `--gpu` run, `REQUIRES_RD_TEST_FILTERS`, so the
opt-in GPU lanes are covered by the same totality check rather than escaping it.

## GPU Test Harness and Visual Gate

The `--gs-gpu-test` entrypoint in `main/main.cpp` is a second doctest runner that boots `RenderingDevice` offscreen (no window) for tests tagged `[RequiresGPU]`. `tests/ci/run_gpu_harness.py` is the Python supervisor that drives it in per-batch subprocesses so a driver hang or GPU OOM in one batch can't corrupt the next.

Since #329 the harness also registers the mock `DisplayServer` driver, so `[SceneTree]`-tagged `[RequiresGPU]` cases **do** get a full `SceneTree` — they run in the `NodeSceneTree` / `WorldSceneTree` / `RouteBudgetSceneTree` / `KeptGridSceneTree` / `StreamedPromiseSceneTree` / `RecordStorageSceneTree` / `SceneDirectorSceneTree` / `RendererSceneTree` / `RouteSHSceneTree` / `RoutePipelineSceneTree` batches, which pass explicit `--test-case=` filters. (A bare `--gs-gpu-test` with no filter still excludes `*[SceneTree]*` as a conservative convenience default, which is why the harness can look `SceneTree`-less when invoked by hand.) This page previously said the harness has "no `SceneTree`"; that has not been true since #329, and the stale line was cited as evidence that a device-plus-`SceneTree` lane still had to be built (#675).

- Canonical detail (per-batch table, contracts, troubleshooting): [Testing Setup Guide — GPU Test Harness](../testing/setup-guide.md#gpu-test-harness-gs-gpu-test).
- Per-batch filter table and listener semantics: [`modules/gaussian_splatting/tests/README.md`](../../modules/gaussian_splatting/tests/README.md).
- Seeded golden captures and recapture workflow: [`tests/visual_baselines/README.md`](../../tests/visual_baselines/README.md).

Required-batch contract: `REQUIRED_BATCHES = {"CompositorHazard", "RendererPipeline", "Lifetime", "OutputCompositor", "RendererSceneTree", "RouteSHSceneTree", "RoutePipelineSceneTree", "WorldSceneTree", "RouteBudgetSceneTree", "KeptGridSceneTree", "StreamedPromiseSceneTree", "RecordStorageSceneTree", "SceneDirectorSceneTree", "GpuSorting", "HlodResize"}` in `tests/ci/run_gpu_harness.py`; an import-time assertion checks that every name in it is a defined batch. A required batch whose doctest filter matches zero test cases fails the gate — this prevents a silently-green CI when a rename empties the canonical `#256` regression batch, `#351`'s route/stage cascade coverage, `#352`'s GPU-resource lifetime proof, the SceneTree/OutputCompositor coverage promoted in #724, or the `GpuSorting` sort-pipeline and sort-order cases promoted in #744. `NodeSceneTree` is deliberately NOT required — #630's contention variance on the shared self-hosted runner would make it a flaky gate (its measured wall times and its 300 s budget are recorded beside its `BatchSpec` in `tests/ci/run_gpu_harness.py`); it stays advisory until #630 is resolved.

### Render-thread dispatch characterization (live RenderingServer)

The render-thread dispatch/timeout/teardown characterization (the #75 bounded-wait behavior) needs a **live `RenderingServer` with a running render loop**, running **off** the render thread. The `--gs-gpu-test` doctest boot never creates a `RenderingServer` at all, so the equivalent `[RequiresGPU]` cases in `test_renderer_pipeline.h` can only ever *skip* (a vacuous zero-assertion pass) — the gap tracked as #104.

The executable harness for it is `tests/examples/godot/test_project/tests/test_render_thread_dispatch.gd`, run under the full engine via the baseline QA `renderer` category:

```
python tests/ci/run_baseline_qa.py --godot <module-built-binary> --category renderer
```

It is launched with `--display-driver <windows|x11> --rendering-driver vulkan --render-thread separate --path tests/examples/godot/test_project`, and the script lives *inside* that project (`res://tests/test_render_thread_dispatch.gd`).

**The `--path` is load-bearing, not cosmetic.** `--render-thread separate` is what makes the script run *off* the render thread, which the characterization asserts as a precondition — but an editor build that finds no project falls back to the project manager (`main/main.cpp:2031-2034`), and `if (editor || project_manager) { separate_thread_render = 0; }` (`main/main.cpp:2760-2763`) then downgrades the mode silently: no warning, no non-zero exit, `RenderingServer.is_on_render_thread()` simply returns `true` on the main thread. Measured on the GPU runner with one binary and identical flags, differing only in whether a project was loaded: without `--path`, `on_render_thread=true`; with it, `false`. A test that requests `separate` must therefore also declare a `project_path`, which `test_baseline_qa_require_flag.py` asserts for every such entry rather than for this one by name.

This test is classified by its verdict markers rather than by the process exit code (see `classify_by_marker` in `run_baseline_qa.py`): it passes only if `[GS-RTD] RESULT: PASS` is present and neither `[RUNTIME_FAIL]` nor `SCRIPT ERROR` appears. `SCRIPT ERROR` is a failure marker because a GDScript runtime error aborts the *function* it occurs in, not the script: against a binary without the `TESTS_ENABLED` bindings, every case died on its first call, the failure list stayed empty, and the harness printed a PASS verdict having characterized nothing. The harness now also proves execution positively — it checks each hook with `has_method()` before running, and each case records its own completion, with the verdict requiring all five.

The GDScript bindings it drives (`test_dispatch_call_on_render_thread_blocking_*`, `test_is_render_thread_dispatch_path_active`, …) exist only in `TESTS_ENABLED` builds and never ship in a release template. CI runs it in the self-hosted GPU lane (`--categories sorting,renderer` in `baseline_qa.yml`); a requested category that selects no tests now fails the run, so dropping or renaming this entry cannot leave the lane green.

## CI Source of Truth

- [Workflow overview](../../.github/workflows/README.md)
- [Baseline QA workflow (per-PR CI and nightly: cpu-tests + gpu-tests)](../../.github/workflows/baseline_qa.yml)
- [Production gate workflow (weekly open-world proof)](../../.github/workflows/gaussian_production_gates.yml)
- [Renderer release gate contract](renderer-release-gates.md)

Fork-PR safety gate: the self-hosted `gpu-tests` job in `baseline_qa.yml` guards on `github.event.pull_request.head.repo.full_name == github.repository`, so untrusted fork-PR code never executes on the self-hosted GPU runner. Same-repo branch PRs and the merge queue still exercise the visual gate. The hosted `cpu-tests` job runs for fork PRs too.

### CI layout and where each moved check runs (CI diet, 2026-11-07)

Maintainer approval 2026-11-07: per-merge release builds and duplicate gate runs moved to
nightly; up to one-day detection window for regressions on master accepted (recorded in
[recorded relaxations](../governance/recorded-relaxations.md)). Per PR there is one self-hosted Godot build
and one self-hosted GPU job; a push to `master` runs nothing self-hosted; the nightly runs the
union of everything with no path filter. Measured before (medians of the last 5 successful
runs, audit of 2026-11-07): 26-33 self-hosted runner-minutes per PR iteration, about 34 per
master push, 26-90 min PR wall time.

| Removed or moved | Its coverage now runs in |
| --- | --- |
| Production Gates `guards` (PR, merge_group, push) | `agentic-pr-gate` (identical command, required) on every PR; `baseline_qa.yml` `cpu-tests` full guard phase nightly |
| Guard phase inside Production Gates `module-validation` | same as above (`run_module_tests.py --skip-guards`); the two binary-dependent guards still run in `cpu-tests` |
| Guard self-tests on every PR | `agentic-pr-gate` when the PR touches `tests/`, `.github/`, `.agentic/`, `scripts/`, `docs/`, `thirdparty/doctest/`, `modules/gaussian_splatting/tests/` or a root file; all of them nightly (`cpu-tests`) |
| Production Gates `module-validation`: the module doctest lanes | `baseline_qa.yml` `cpu-tests` (GitHub-hosted) on every code PR and nightly, as the matrix jobs `rest`, `worldio`, `orderpass` and `planreads` (`run_module_tests.py --lane-set`) |
| The second run of all module doctest lanes and of the D2-4 producer tests inside the evidence collector (31 min of the GPU job on 2026-12-22) | the same `cpu-tests` jobs, same commit; the collector's `summary.json` says `module_tests_status: NOT_RUN_HERE` |
| The evidence collector's own QA scene run, on PRs | the `gpu-tests` step "Run QA scene suite" (same scenes and binary, plus the baseline comparison); the collector's run stays nightly and on dispatch, and a PR's `summary.json` says `qa_preparation_status: SKIPPED` |
| Repeats 2 and 3 of the evidence collector's runtime scripts, on PRs | one repeat on PRs, three nightly (`runtime_loops` in `summary.json`) |
| `gpu-tests` on PRs that change only guards, Python unit tests or `run_module_tests.py` | `agentic-pr-gate` and `cpu-tests`, which run those files; `gpu-tests` executes none of them |
| `gpu-tests` on draft PRs | `gpu-tests` when the PR is marked ready for review (`ready_for_review` starts the full run). `beyond_vram_flythrough.yml` and `gs_game_1.yml` accept a Baseline QA run only if its GPU job succeeded, so a draft's green run is no GPU evidence |
| Production Gates `module-validation`: pipeline smoke (`--category pipeline`) | `cpu-tests` (`--categories ply,pipeline,runtime`) |
| Production Gates `module-validation`: headless-ci runtime profile | `cpu-tests` (same command, own report artifact `runtime-validation-report-headless-ci`) |
| Production Gates `module-validation`: streaming-gpu-ci | `baseline_qa.yml` `gpu-tests`; the slow scenario (Resident HLOD Main View) only on PRs touching streaming/HLOD/renderer paths, always nightly and in `release_ci_runtime.yml` |
| Production Gates evidence collector + readiness enforcement | `gpu-tests` (same render/streaming path filter, nightly unfiltered) |
| Production Gates and Baseline QA `build-linux-editor` (2 builds, 2 uploads, 2-3 downloads per PR) | one in-job build in `gpu-tests` from the persistent scons cache |
| Baseline QA `gpu-harness` | `gpu-tests` (same path filter and baseline modes) |
| Baseline QA `cpu-tests` (push only) | `cpu-tests` on every code PR (earlier, not removed) and nightly |
| Baseline QA / Production Gates push runs on `master` | nightly `baseline_qa.yml` on master HEAD |
| Release Builds on PR (Linux editor, fast-math guard, Linux export template) and on push (plus Windows builds, export smoke) | `release_builds.yml` nightly (02:30), `v*` tags and dispatch |
| Shader validation on push | PR (path-filtered, unchanged) and nightly (00:15, unfiltered) |
| CodeQL default setup on every push and PR | `codeql.yml` weekly (Sun 04:00) and on dispatch |

### Self-hosted Linux GPU runner

The only self-hosted runner is `gpu-linux-3080` (labels `self-hosted, X64, gpu, Linux, rtx3080`; Ubuntu 24.04, RTX 3080 with 10 GB of VRAM, 24 GB RAM). Every self-hosted GPU/guard/shader job runs there; the Windows editor and export-template builds run on GitHub-hosted `windows-latest`; the one job that needs Windows *and* a GPU (`export_smoke_windows`) waits for a Windows GPU workstation labelled `self-hosted, Windows, X64, gpu, d3d12`.

- **Display and driver.** Godot renders on the real Xorg of the NVIDIA GPU (`DISPLAY=:0`, `--display-driver x11 --rendering-driver vulkan`). Do not use Xvfb: it has no NVIDIA Vulkan. The runner `.env` pins `VK_ICD_FILENAMES` to the NVIDIA ICD; jobs must not override it.
- **No sudo.** Jobs never install system packages. `bash tests/ci/linux_gpu_runner.sh check-tools` fails closed and lists what is missing (Python 3.11 via `uv`, else `python3.11`, else a `python3` >= 3.11 — the hash-locked requirements were compiled for 3.11 and 3.12.3 is accepted because it was observed to build and pass on the runner; `glslangValidator`/`glslc`, an NVIDIA Vulkan device, `DISPLAY`; `pwsh` only for the production-evidence collector).
- **Build.** `python -m SCons platform=linuxbsd target=editor dev_build=yes tests=yes ... cache_path=/opt/actions-runner/godotgs-scons-cache -j16`. `gpu-tests` adds `optimize=speed_trace` (`-O2`, `DEV_ENABLED` kept). The editor builds against the headers bundled in `thirdparty/linuxbsd_headers` (`use_sowrap=yes`, the default), so no `-dev` packages are needed. `-j16` rather than `nproc` (32) because the machine has 24 GB of RAM. The binary is `bin/godot.linuxbsd.editor.dev.x86_64`.
- **One build per PR, in the GPU job.** `baseline_qa.yml` `gpu-tests` compiles the editor itself from the persistent scons cache (about 2 min on a cache hit) and tests it in the same job; the former separate build jobs, their artifact uploads and the downloads to the same machine cost more than the build (about 8.5-10 runner-minutes per PR, measured). No GPU job name is a required status-check context (only `agentic-pr-gate` and `docs-build` are), so the job names changed freely.
- **Build and GPU tests are separate jobs in the weekly and nightly lanes.** In `gaussian_production_gates.yml` and `release_ci_runtime.yml` the compile runs in a `build-linux-editor` job on `[self-hosted, Linux, X64]` (no `gpu` label, `check-tools --build-only`), so a CPU-only runner can take it and the GPU is never held by a compile. It uploads the binary as the artifact `godot-linuxbsd-editor-tests-<github.sha>` with a `build-provenance.txt` (commit, run id, sha256) written by `linux_gpu_runner.sh stage-binary`, which refuses a checkout that is not `github.sha`. The GPU jobs `needs:` it, download that artifact, and `linux_gpu_runner.sh install-binary` fails closed unless the provenance names the job's own `github.sha`, run id and checkout and the sha256 matches; those GPU jobs compile nothing.
- **Beyond-VRAM fly-through lane (BV-06a/BV-06b).** `beyond_vram_flythrough.yml` runs weekly (Saturday 22:00 UTC, the HLOD route on Tier A) and on dispatch; report-only. Its `build-linux-editor` builds the optimized producer binary (`target=editor optimize=speed_trace dev_build=no tests=yes`, own cache `/opt/actions-runner/godotgs-scons-cache-opt`, `cache_limit=15`) through the same artifact handoff. `prime-world-cache` (dispatch `mode=prime_world_cache`) generates the tier into the runner's world cache `/opt/actions-runner/godotgs-world-cache` (ADR section 9.2); `flythrough` checks the cache (NOT_RUN when absent or stale, quarantine + INVALID on a digest mismatch), drops it from the page cache, requires `mincore` residency <= 1 % (D-14) and runs the BV-07 probe; the lane verdict goes to `verdict.json`. A Monday `liveness-watchdog` (GitHub-hosted) fails when no recent run reached a measured verdict. Helpers: `tests/runtime/flythrough/dispatch_lane.py`, `world_cache.py`, `lane_watchdog.py`. Unit tests: `test_dispatch_lane.py`, `test_world_cache.py`, `test_lane_watchdog.py` in `tests/runtime/flythrough/` (all in `--guard-only`).
- **Runtime mode.** `run_runtime_validation.py --gd-mode gpu-vulkan` resolves to the host's GPU driver (`windows` on Windows, `x11` on Linux); `windows-vulkan` remains for explicitly Windows-only callers.
- **Reporting.** Step summaries and the harness provenance record come from `tests/ci/ci_reports.py` (stdlib only).
- **Baselines.** The visual baselines, the QA scene baseline and any absolute perf budget were recorded on a Windows RTX 3090. A failure on the 3080 that is only about absolute numbers or pixels is a re-baselining decision for the maintainer, not a reason to loosen a threshold.

Required status checks on `master`: two, both GitHub-hosted. They are the
`agentic-pr-gate` job in `.github/workflows/agentic_pr_gate.yml` and the
`docs-build` job in `.github/workflows/docs_pages.yml` (required as of 2026-10-08).
Live protection read back with `gh api repos/klausi3D/godotGS/branches/master/protection`
on 2026-10-08: `contexts: ["agentic-pr-gate", "docs-build"]`, `strict: false`,
`enforce_admins: true`, `required_conversation_resolution: true`,
`required_approving_review_count: 0`, force pushes and branch deletion blocked, no
rulesets. Every other lane in this document — GPU, runtime, visual, release — is
**advisory** at the merge boundary. Full table and the limits of what the gate
enforces: [GitHub settings](../governance/github-settings.md). An earlier revision
of this section said `master` had no required status checks at all; that was stale
in the dangerous direction.

## Common Failure Modes

- Wrong binary (stock Godot instead of module-enabled build)
- Missing toolchain dependencies (`scons`, shader compiler toolchain)
- Build path mismatch (for example using a stale editor outside this fork's `bin/` output)

Use recurring fixes:

- [Recurring issues](../troubleshooting/recurring-issues.md)

## Decision record: QA import preconditions for production evidence

Decision dated 2026-10-11. A clean checkout can remove the example project's
imported resources before production evidence collection. Starting QA directly
then fails to load world resources, and instance candidates correctly reject
reference captures from another process. Baseline QA already prepares these
resources through a headless import and `tests/ci/verify_qa_imports.gd`.

The production collector must run that same import and unchanged verifier before
QA, using the same binary and project. Require both real exit codes to be zero
and exactly one fresh, complete positive verifier marker. Keep separate logs in
an exclusively reserved QA attempt directory. A failed prerequisite prevents QA,
preserves the actual exits and logs, and fails collection after writing its
evidence. Read QA results and logs only from the current, actually invoked
attempt; skipped or blocked QA supplies no results from an earlier attempt.

This adds preparation work and makes missing-resource failures explicit. It
preserves `SkipQA`, same-process capture checks, fixtures, quarantines,
thresholds, other collection stages and readiness policy. Backports must retain
their anchor's stronger failed-command propagation. The existing PowerShell
invocation has no per-command timeout; the CI job's overall bound remains in
effect. This decision adds no process-kill or timeout mechanism.

The decision follows source and raw-log investigation and two independent
design reviews, and precedes the collector correction. Mock PowerShell controls
can prove orchestration only; native import, resource, image and GPU evidence
require separate validation. Existing GPU, lifetime and visual acceptance
findings remain open. Final source review, CODEOWNER and human merge disposition
are still required.
