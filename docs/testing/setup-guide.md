# Testing Setup Guide

## Purpose

Run Gaussian Splatting test lanes through maintained runners in `tests/ci/` and `tests/runtime/`.

References on this page name a file and a symbol (function, constant or block), not a line number.
Run any runner with `--help` for its current option list.

## Usage

| Task | Command | Reference |
| --- | --- | --- |
| Build a test-enabled Godot binary | `scons platform=<platform> target=editor dev_build=yes tests=yes -j<jobs>` | [Repository README](../../README.md), [root build notes](../../BUILDING.md), `modules/gaussian_splatting/SCsub` (the `if env.get("tests", False)` block) |
| Set default Godot binary for Python runners | `export GODOT_BINARY=/path/to/godot` | `tests/ci/run_baseline_qa.py` `main()`, and the `--godot-binary` defaults in `tests/ci/run_module_tests.py` and `tests/runtime/run_runtime_validation.py`. `tests/ci/run_gpu_harness.py` does not read `GODOT_BINARY`; pass `--godot`. |
| Run quick baseline subset (`ply` + `sorting`) | `python3 tests/ci/run_baseline_qa.py --quick` | `BaselineQARunner.run_all_tests()` in `tests/ci/run_baseline_qa.py` |
| Run one baseline category | `python3 tests/ci/run_baseline_qa.py --category <all|ply|pipeline|sorting|runtime|module|qa|renderer>` | `TEST_CATEGORIES`, `CATEGORY_ALIASES` and `normalize_test_category()` in `tests/ci/run_baseline_qa.py` |
| Run several baseline categories | `python3 tests/ci/run_baseline_qa.py --categories ply,pipeline,runtime,module` | `BaselineQARunner.run_all_tests()`: a requested category that selects no tests fails the run |
| Run unified benchmark scene (report-only) | `godot --path tests/examples/godot/test_project --scene res://scenes/benchmark_unified.tscn --benchmark-headless-summary` | `tests/examples/godot/test_project/scenes/benchmark_unified.gd` |
| Run small baseline benchmark scene (high-FPS reference) | `godot --path tests/examples/godot/test_project --scene res://scenes/benchmark_small_baseline.tscn --benchmark-headless-summary` | `tests/examples/godot/test_project/scenes/benchmark_small_baseline.gd` |
| Run benchmark lane suite (profile runner) | `python3 tests/runtime/run_benchmark.py --profile quick --generate-dummy-assets` | `tests/runtime/run_benchmark.py`, `tests/examples/godot/test_project/scenes/benchmark_suite/` |
| Compare QA output against stored baseline (strict) | `python3 tests/ci/run_baseline_qa.py --category qa --qa-require-capture --qa-baseline tests/ci/baselines/qa_results.json --require-qa-baseline` | `BaselineQARunner.compare_qa_baseline()` and `main()` in `tests/ci/run_baseline_qa.py` |
| Refresh QA baseline snapshot from current run | `python3 tests/ci/run_baseline_qa.py --category qa --qa-require-capture --update-qa-baseline` | `BaselineQARunner.compare_qa_baseline()`, `validate_baseline_candidate()`. A baseline change is a contract change and needs its own justification and review ([tests/AGENTS.md](../../tests/AGENTS.md)). |
| Run renderer/static guards without Godot tests | `python3 tests/ci/run_module_tests.py --guard-only` | `main()` in `tests/ci/run_module_tests.py` |
| Run module doctests after guards | `python3 tests/ci/run_module_tests.py --godot-binary "$GODOT_BINARY"` | `MODULE_TEST_FILTERS` in `tests/ci/run_module_tests.py` |
| Run runtime validation harnesses | `python3 tests/runtime/run_runtime_validation.py --godot-binary "$GODOT_BINARY" --profile headless-ci` | `default_profile` and `profiles` in `tests/runtime/runtime_scenarios.json`; `main()` in `tests/runtime/run_runtime_validation.py` |

Always pass `--profile` to `run_runtime_validation.py`. Without it the runner uses the scenario
config's `default_profile`, which is `release-ci`: the non-headless GDScript suite with a required
renderer proof, which needs a GPU and a display. `headless-ci` is the profile baseline QA runs.
`--gd-mode` defaults to the selected profile's mode, so it is only needed to override it.
`--list-profiles` prints every profile and marks the default.

| Baseline category | Executed target | Reference |
| --- | --- | --- |
| `ply` | `tests/ci/test_ply_loader_ci.gd` (headless) | `BaselineQARunner._build_test_table()` |
| `pipeline` | `tests/ci/test_ply_pipeline_ci.gd`, and `res://tests/test_qa_scorer.gd` inside `tests/examples/godot/test_project`, which proves that the QA similarity score sees damaged pictures (both headless) | `BaselineQARunner._build_test_table()` |
| `sorting` | `tests/ci/test_gpu_sorting_ci.gd`, launched on the real display (`--display-driver windows --rendering-driver vulkan --render-thread safe`) because the entry sets `requires_gpu` | `BaselineQARunner._build_test_table()`, `gpu_display_args()` |
| `runtime` | `python3 tests/runtime/run_runtime_validation.py --profile headless-ci --godot-binary <binary>` | `BaselineQARunner._build_test_table()` |
| `module` | `python3 tests/ci/run_module_tests.py --godot-binary <binary>` | `BaselineQARunner._build_test_table()` |
| `qa` | `godot <display flags> --path tests/examples/godot/test_project --script res://scripts/qa_test_runner.gd --qa-output tests/ci/qa_results.json` — runs headless by default, but on the real display (`--display-driver windows --rendering-driver vulkan --render-thread safe`) when `--qa-require-capture` / `GS_CI_GPU_REQUIRED=1` is set. Headless cannot create a RenderingDevice, so the scenes capture nothing and the category degrades to a skip; the blocking lane always passes `--qa-require-capture`. | `BaselineQARunner._build_test_table()`, `gpu_display_args()` |
| `renderer` | `res://tests/test_render_thread_dispatch.gd` inside `tests/examples/godot/test_project`, launched with `--render-thread separate` and classified by its verdict markers, not its exit code. See [Render-thread dispatch characterization](../reference/build-test-ci.md#render-thread-dispatch-characterization-live-renderingserver). | `BaselineQARunner._build_test_table()`, `BaselineQARunner.run_test()` |

The table also holds an `Importer Zero-Init Tests` entry (`tests/ci/test_importer_zero_init_ci.gd`,
category `import`). `import` is not a `--category` choice, so that entry runs only when no category
is selected (the full suite, or `--category all`).

### How the QA scenes score similarity

`calculate_ssim()` in `tests/examples/godot/test_project/scripts/qa_test_base.gd` compares two captures.
It averages each 4x4 pixel block, computes SSIM for red, green and blue, and reports the lowest of the
three. Only the content counts: a pixel is left out when both pictures are within 0.04 of the corner
colour there. A scene passes at `SSIM_MIN_SIMILARITY` = 0.9975 or more. No scene may set a lower value.

The value comes from damaged pictures, not from a passing run. The pictures are captures of
`qa_splats_1024.ply` at 1920x1080 from two sides, rendered with software Vulkan (llvmpipe). They were not
repeated on a real GPU. Two values are the two sides.

| Difference between the two pictures | Score | Must |
| --- | --- | --- |
| Next frames, or the same file loaded again | 1.0000 | pass |
| Noise of one 8-bit step in every channel | 0.9996 | pass |
| Every channel one step brighter | 0.9991, 0.9992 | pass |
| Noise of 45 dB PSNR (the tolerance of the golden images) | 0.9987 | pass |
| Shifted by 2 pixels | 0.9947 to 0.9957 | fail |
| Every 10th splat missing | 0.9651, 0.9690 | fail |
| Every 4th splat missing | 0.9308, 0.9375 | fail |
| 25 percent darker | 0.9460, 0.9452 | fail |
| 30 percent darker | 0.9183, 0.9173 | fail |
| Colour removed | 0.8489, 0.8341 | fail |
| Red and blue swapped | 0.8189, 0.8015 | fail |
| Depth order reversed | 0.7965, 0.8079 | fail |

0.9975 is the middle between the worst noise and the smallest damage, on a logarithmic scale.

The table and the threshold hold for captures of 1920x1080 only: at 816x1549 the shift by 2 pixels scores 0.9976
and would pass. The scenes that score therefore render at `SCORED_CAPTURE_SIZE` in any window, and refuse to
score a capture of another size.

The score does not see:

- **Less than about 5 percent of brightness, or a shift of 1 pixel.**
- **Lost sharpness.** The splats of the test cloud are soft. A capture reduced to half, a quarter or an eighth of its
  resolution and scaled up again scores 0.9992, 0.9986 and 0.9976, so it passes.
- **A small difference around the backdrop.** Where both pictures are within 0.04 of the corner colour, nothing is
  scored, so they can differ by up to 0.08 (20 of 255 steps) there.
- **An error that both captures share,** because it compares two renders of the same run.

For the two rows of missing splats and the reversed order, the splats were changed and rendered again. For the
reversed order, each splat was moved along its view ray and scaled with the distance, so it covers the same
pixels in the opposite order. The other rows change the captured picture. This command repeats them for any
capture of that size, and draws its own cloud for the splat rows:

```bash
godot --headless --path tests/examples/godot/test_project --script res://tests/test_qa_scorer.gd -- --capture=<file.png>
```

The route scenes leave their captures in `user://qa_route_captures`.

**When the scorer changes,** change `SIMILARITY_SCORER` in the same script. The scenes write that name next to
their scores, and the baseline comparison fails with `SIMILARITY NOT COMPARED` until the baseline holds
scores of the same scorer. That is the state of the committed baseline now: its scores of 1.0 come from the
first scorer, which did not see colour ([#1864](https://github.com/klausi3D/godotGS/issues/1864)). To
recapture:

1. Dispatch `baseline_qa.yml` on the branch: `gh workflow run baseline_qa.yml --ref <branch>`. It measures the
   scenes on the GPU runner. No workflow writes this baseline, and `baseline_mode=update` refreshes only the
   golden images of the GPU harness.
2. Check in the artifact `baseline-qa-gpu-results` that the three scenes pass and look at what else differs.
   `capture_luma_range_00` of the four `qa_visual_diff_*` and `qa_sh_rotation_*` scenes must be about 0.408, not
   the 0.567 of the committed baseline. That drop is explained below. Another value is not: find its cause before you
   accept the new scores.
3. Copy from its `tests/ci/qa_results.json` into `tests/ci/baselines/qa_results.json`: the `ssim_*` metrics and
   `similarity_scorer` of the three scenes, and the `capture_*` metrics of the four scenes in step 2. No check compares
   the `capture_*` values, but the old ones describe a brighter picture. Name the run under `provenance`, replace the
   statement there that nothing pins the capture size, and commit it for review.

**Why the pictures are darker than the baseline.** This is a change of the test, not of the renderer. The PLY file has
no normals. Loaded directly, every splat gets the normal (0, 0, 1). Imported by the editor, it gets a zero normal, and
the renderer derives one from the splat's shape. Until 10 October 2026 the QA suite did not import its project, so the
node scenes loaded the PLY directly, and the world file was baked from the same direct load. Since
[#1149](https://github.com/klausi3D/godotGS/pull/1149) the suite imports first. In every GPU result that is still stored
(since 25 November 2026) the node scenes give 0.408 and the old world file gives 0.569; the first scorer passed that
pair with 0.987. With the world file baked from the imported asset, all four scenes draw the darker picture, as a game
does with an imported file. A direct load is still brighter (0.714 today, measured with llvmpipe):
[#1862](https://github.com/klausi3D/godotGS/issues/1862).

## API

| Entry point | Key options | Behavior | Artifacts | Reference |
| --- | --- | --- | --- | --- |
| `tests/ci/run_baseline_qa.py` | `--godot`, `--quick`, `--category`, `--categories`, `--qa-baseline`, `--update-qa-baseline`, `--require-qa-baseline`, `--qa-require-capture`, `--baseline-report`, `--baseline-summary` | Orchestrates baseline categories and QA baseline compare/update flow. | `baseline_qa_results.json`, `tests/ci/qa_results.json`, `baseline_qa_regression_report.json`, `baseline_qa_regression_summary.md` | `main()`, `BaselineQARunner._save_json_report()`, `DEFAULT_BASELINE_REPORT_PATH`, `DEFAULT_BASELINE_SUMMARY_PATH` |
| `tests/ci/run_module_tests.py` | `--godot-binary`, `--base-ref`, `--guard-only`, `--skip-render-guards`, `--skip-static-guards`, `--skip-build-metadata-guard`, `--tests-unavailable-mode`, `--allow-tests-unavailable`, `--gpu`, `--lane-report` | Runs the guards, then the module doctest lanes declared in `MODULE_TEST_FILTERS` (plus `REQUIRES_RD_TEST_FILTERS` with `--gpu`), and prints the per-lane ledger. | Console output; `--lane-report <path>` writes the ledger as JSON | `main()`, `MODULE_TEST_FILTERS`; ledger format in [Build / Test / CI reference](../reference/build-test-ci.md#per-lane-result-ledger) |
| `tests/runtime/run_runtime_validation.py` | `--godot-binary`, `--profile`, `--list-profiles`, `--gd-mode`, `--skip-cpp`, `--skip-gd`, `--gd-test`, `--gd-script`, `--cpp-test`, `--fail-on-skip`, `--allow-skips`, `--allow-skip-test`, `--report-path` | Runs the C++ and GDScript runtime harnesses of the selected profile with its skip/fail policy. | `tests/runtime/runtime_validation_report.json` (or `--report-path`) | `main()`, `tests/runtime/runtime_scenarios.json` |

| Scripted entry point | Command surface | Reference |
| --- | --- | --- |
| `Makefile` | `make test` (= `guard` + `test-baseline`, which builds with `tests=yes` first); also `make test-module`, `make test-runtime`, `make test-quick` | `Makefile` targets `test`, `guard`, `test-baseline`, `test-runtime` |
| `package.json` | `npm run test` (calls `make test`) | `package.json` `scripts.test` |
| `run_tests.bat` | Windows wrapper that forwards to `ci/scripts/run_module_tests.bat` | `run_tests.bat` |
| `ci/scripts/run_module_tests.bat` | Windows: guard-only run, incremental non-dev `tools=yes tests=yes` editor build, then module doctests against that binary | `ci/scripts/run_module_tests.bat` |

## GPU Test Harness (gs-gpu-test)

The `--gs-gpu-test` entrypoint is a second doctest runner specifically for tests tagged `[RequiresGPU]`. It bootstraps `RenderingDevice` offscreen via `Main::test_setup()` + `RenderingContextDriverVulkan` / `RenderingContextDriverD3D12` (no window) and is therefore distinct from the `--test` lane driven by `tests/ci/run_module_tests.py`. Since #329 it also registers the mock `DisplayServer` driver, so `[SceneTree]`-tagged `[RequiresGPU]` cases get a full `SceneTree` and run in the four SceneTree batches listed below.

| Task | Command | Reference |
| --- | --- | --- |
| Run the canonical compositor hazard regression | `python3 tests/ci/run_gpu_harness.py --batch CompositorHazard --godot ./bin/godot.linuxbsd.editor.dev.x86_64` | `tests/ci/run_gpu_harness.py`, `modules/gaussian_splatting/tests/test_output_compositor_composite_hazard.h` |
| List the batch catalogue | `python3 tests/ci/run_gpu_harness.py --list-batches` | `BATCHES` in `tests/ci/run_gpu_harness.py` |
| Run every catalogued batch | `python3 tests/ci/run_gpu_harness.py --godot ./bin/godot.linuxbsd.editor.dev.x86_64` | `tests/ci/run_gpu_harness.py` |
| Direct doctest invocation with a custom filter | `./bin/godot.linuxbsd.editor.dev.x86_64 --gs-gpu-test --test-case="*HazardRepro*"` | `--gs-gpu-test` dispatch to `gs_gpu_test_main()` in `main/main.cpp`; `modules/gaussian_splatting/tests/gs_gpu_test_runner.cpp` |
| Force a specific GPU driver | `./bin/godot.linuxbsd.editor.dev.x86_64 --gs-gpu-test --gs-gpu-driver=d3d12` | `modules/gaussian_splatting/tests/gs_gpu_test_runner.cpp` |

Windows examples:

```powershell
python tests\ci\run_gpu_harness.py --batch CompositorHazard --godot bin\godot.windows.editor.dev.x86_64.console.exe
bin\godot.windows.editor.dev.x86_64.console.exe --gs-gpu-test --test-case="*HazardRepro*"
```

Key contracts:

- Default filter when `--test-case` is omitted: `--test-case=*[RequiresGPU]* --test-case-exclude=*[SceneTree]*,*[Importer]*`. This is only the bare-invocation default. The supervisor's batches pass explicit `--test-case=` filters, and the `[SceneTree]` corpus (#329) runs in the `NodeSceneTree`, `WorldSceneTree`, `RouteBudgetSceneTree`, `StreamedPromiseSceneTree`, `SceneDirectorSceneTree`, `RendererSceneTree`, `RouteSHSceneTree` and `RoutePipelineSceneTree` batches.
- Batches (`python3 tests/ci/run_gpu_harness.py --list-batches`): `CompositorHazard`, `OutputCompositor`, `TileRenderer`, `GpuSorting`, `HlodResize`, `Streaming`, `StreamingPipeline`, `Integration`, `RendererPipeline`, `Lifetime`, `NodeSceneTree`, `WorldSceneTree`, `RouteBudgetSceneTree`, `StreamedPromiseSceneTree`, `SceneDirectorSceneTree`, `RendererSceneTree`, `RouteSHSceneTree`, `RoutePipelineSceneTree`.
  - `GpuSorting` is **required** (#744). Its `*Sort*][RequiresGPU]*` filter selects every case in `test_gpu_sorting.h` whose name has `Sort` before `][RequiresGPU]` (doctest wildcards, case-insensitive). That includes the #508 `[GPUSortPipeline][RequiresGPU]` sticky-overflow case, the three sort-order oracles retagged `[GpuSort]` in #622 (Bitonic, 32-bit radix, 8-bit radix) that compare GPU output against a reference order, the two #764 sorter device-identity cases, and the sorter init-failure-backoff case. `tests/ci/check_gpu_sorting_order_coverage.py` pins that the batch selects the three order oracles. The separate order tests in `test_gpu_sorting.cpp` are still linker-dropped (#622/#631), and the former "GPU Sorting Performance" timing benchmark was deleted in PR-Q5 (#906): a CPU clock does not time GPU passes.
  - `Streaming` is advisory. It selects the one remaining `[Streaming][RequiresGPU]` case retagged in #908, "Stage-B instance depth culling toggles", which checks that the manager exists, then returns at the primary-`RenderingDevice` check because the harness's local-device bootstrap has no primary device, so none of its culling assertions run. The other two #908 cases and the `MemoryStream` batch were deleted with `GaussianMemoryStream` (#1763), and the #917 waiver went with "GPU Memory Streaming Performance".
  - `TileRenderer` excludes one case under a waiver (#643). Every `BatchSpec.excludes` entry must have a matching entry in `deferred_requires_gpu_waivers` in `docs/reference/renderer_release_gate_manifest.json`; `tests/ci/test_gpu_harness_deferred_contract.py` checks that.
  - The structurally empty `ComputeInfrastructure` batch was deleted in #909; its `[ComputeInfra]` cases run in the strict headless `[ComputeInfra]` lane.
- `REQUIRED_BATCHES = {"CompositorHazard", "RendererPipeline", "Lifetime", "OutputCompositor", "RendererSceneTree", "RouteSHSceneTree", "RoutePipelineSceneTree", "StreamingPipeline", "WorldSceneTree", "RouteBudgetSceneTree", "StreamedPromiseSceneTree", "SceneDirectorSceneTree", "GpuSorting", "HlodResize"}` (the four SceneTree/OutputCompositor batches promoted in #724, `GpuSorting` in #744, `StreamingPipeline` in #1195, `HlodResize` with the HLOD D1 resize fix, `RouteSHSceneTree` in #1618, `RoutePipelineSceneTree` in PR-11a-3a, `RouteBudgetSceneTree` split from `WorldSceneTree` in #1716). An import-time assertion checks every name is a defined batch; an empty filter on a required batch fails the gate, and any hollow (zero-assertion) case in a required batch fails it per case (#696). `NodeSceneTree` stays advisory (flaky under runner contention, #630).
- CI strict mode (`GITHUB_ACTIONS=true` or `CI=true`): `--godot` is required and `bin/` fallback is refused.
- The supervisor writes a JSON report atomically (`tempfile.mkstemp` + `os.replace`) and streams subprocess output with one thread per pipe (Windows-compatible).
- The doctest listener prints `[GS-GPU][RID-LEAK?] bytes=N test=advisory` above 4 MiB residual (`LEAK_BYTES_THRESHOLD`, raised from 1 MiB in #341); the supervisor folds non-zero values into a gate failure.

See `modules/gaussian_splatting/tests/README.md#gpu-test-harness` for the per-batch filter table and full listener semantics. The `.github/workflows/baseline_qa.yml` workflow's `gpu-tests` job runs the harness after the QA scene suite on the self-hosted Linux GPU runner; it is gated against fork-PR code via `head.repo.full_name == github.repository`.

## Examples

```bash
python3 tests/ci/run_baseline_qa.py --help
python3 tests/ci/run_module_tests.py --help
python3 tests/runtime/run_runtime_validation.py --help
python3 tests/runtime/run_runtime_validation.py --list-profiles
python3 tests/ci/run_module_tests.py --guard-only
python3 tests/ci/run_gpu_harness.py --help
python3 tests/ci/run_gpu_harness.py --batch CompositorHazard --godot "$GODOT_BINARY"
```

## Troubleshooting

| Symptom | Cause | Action | Reference |
| --- | --- | --- | --- |
| `Could not find Godot binary` | `GODOT_BINARY` is unset and no `godot` binary is on `PATH`. | Set `GODOT_BINARY` or pass `--godot`/`--godot-binary`. | `main()` in `tests/ci/run_baseline_qa.py` |
| `--quick` is ignored | `--category` or `--categories` was also passed; they take precedence. | Run only one selector mode at a time. | `BaselineQARunner.run_all_tests()` |
| Module tests report disabled test runner | Binary was not built with `tests=yes`. | Rebuild the editor from repository root with `tests=yes` so the output in `bin/` includes the in-tree module and test runner. | `_test_runner_is_unavailable()` and `_tests_unavailable()` in `tests/ci/run_module_tests.py`; `modules/gaussian_splatting/SCsub` |
| Need to run only `module` or `qa` checks | Those categories are exposed only through the maintained baseline runner. | Use `tests/ci/run_baseline_qa.py --category module` or `--category qa`. | `TEST_CATEGORIES` in `tests/ci/run_baseline_qa.py` |
| Runtime run fails on skips | Every profile in `runtime_scenarios.json` sets `fail_on_skip: true`, and a profile's setting overrides the mode-based default, so switching `--gd-mode` does not relax it. | Pass `--allow-skips`, or `--allow-skip-test <name>` for a single test. A skip that a CI lane must not tolerate is a real failure there. | `main()` in `tests/runtime/run_runtime_validation.py` (`fail_on_skip` resolution) |
| Runtime run without `--profile` needs a GPU/display or fails a renderer proof | The default profile is `release-ci` (non-headless, `requires_renderer_proof`). | Pass `--profile headless-ci` for the headless lane. | `default_profile` in `tests/runtime/runtime_scenarios.json` |
| `run_gpu_harness.py` refuses to discover a binary | `GITHUB_ACTIONS=true` or `CI=true` is set; CI strict mode requires explicit `--godot`. | Pass `--godot <path>` explicitly when running under CI envs. | `tests/ci/run_gpu_harness.py` |
| GPU harness gate fails on an apparently-empty batch | The batch is in `REQUIRED_BATCHES` and its filter matched no tests. | Find the rename or tag change that emptied it and restore the coverage. Removing a batch from `REQUIRED_BATCHES` is a contract change that needs its own justification and review. | `REQUIRED_BATCHES` in `tests/ci/run_gpu_harness.py` |
| `FATAL: batch '<name>' TIMED OUT` / batch `rc=124`, `status=TIMEOUT`, `cases=0/0` | The batch exceeded its wall-clock budget, so doctest never printed a summary: its case counts parse as `0` and its leak bytes are partial. This is an absence of measurement, not a clean batch — `totals_authoritative` in the report goes `false` and the run totals exclude whatever it never reached. | First establish budget vs hang by re-running that batch alone with a large `--timeout`. If it completes, raise that batch's `BatchSpec.timeout_seconds`. `NodeSceneTree` went from the 60 s default to 180 s (#677) and then to 300 s as its corpus grew; the `BatchSpec` comment records the measured wall times. If it never completes, it is a hang — diagnose it, do not budget around it. | `BatchSpec` in `tests/ci/run_gpu_harness.py` |
| A GPU harness batch is red | A case failed. The log names the case and its failing assertions below the `<< batch=` line. | Read them there. `gpu_harness_report.json` has them as `failure_lines`, with the tails of the output; in CI it is in the artifact `gpu-harness-visual-diffs`, also when the step is red. | `FailureLines` in `tests/ci/run_gpu_harness.py` |
| `[GS-GPU][RID-LEAK?] bytes=N test=advisory` fails the gate | A test left more than 4 MiB resident; the supervisor folds non-zero advisories into a failure. | Audit the offending test's RID lifetimes; ensure `REQUIRE_GPU_DEVICE()` cleanup runs. | `modules/gaussian_splatting/tests/gs_gpu_test_runner.cpp`, `modules/gaussian_splatting/tests/test_macros.h` |

### Narrowing a renderer symptom

Route a recurring renderer or build symptom into the matching validation lane first, so logs, JSON outputs and capture artifacts point at the failing layer before any fix attempt. User-facing symptoms and fixes are on [Recurring Issues](../troubleshooting/recurring-issues.md).

| Symptom | Checks | Typical fixes |
| --- | --- | --- |
| **Sorting regressions and mis-ordering:** transparent splats render in the wrong order; sudden flicker when the camera moves; intermittent switch to the CPU sorting path | `python3 tests/ci/run_baseline_qa.py --category sorting`; `python3 tests/runtime/run_runtime_validation.py --godot-binary <module-built-binary> --profile headless-ci` | Verify shader and host sort contracts are synchronized; verify the requested sort mode is supported by the active device; rebuild and rerun with a module-enabled binary (`modules/gaussian_splatting`) |
| **Tile overflow, underfill or edge artifacts:** missing splats near screen edges; dense areas showing abrupt holes or popping; visible tile boundaries | `python3 tests/ci/run_baseline_qa.py --category pipeline`; inspect `tests/output/` artifacts and runtime stats for tile capacity pressure | Reduce visible splat pressure (quality preset, max splat count); verify tile/raster shader variants match current host parameters; rerun after a clean rebuild if shader-generated headers changed |
| **Shader contract or compile failures:** shader compile failures at startup; compute pipeline creation failures; runtime starts but splats do not render | `python3 modules/gaussian_splatting/shaders/compile_shaders.py --contracts-only`; `python3 tests/ci/run_module_tests.py --guard-only` | Install or update the shader toolchain the validator requires; keep host-side buffer layouts and shader structs in sync; rebuild the editor after shader or interface changes |
| **Module build path mismatch:** module classes missing at runtime; link errors around module symbols; tests failing because a stock Godot binary was used | Confirm the binary was built from this fork's root and comes from `bin/`; confirm the test runner points at the module-built binary (`--godot` / `--godot-binary`) | Rebuild per the [Build / Test / CI Command Reference](../reference/build-test-ci.md); rerun with an explicit binary path: `python3 tests/ci/run_baseline_qa.py --godot <path-to-module-built-editor>` |

When you report one of these, include the exact command, platform, GPU and driver version, the failing log excerpts and the JSON artifacts produced, and whether the binary came from this fork's `bin/` output or a stock Godot build.
