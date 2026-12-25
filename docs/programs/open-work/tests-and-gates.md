# Tests, measurements and gates

Checks that miss defects, tests that never run, and numbers that are missing or wrong.

Read [the list of open work](README.md) first. `gs/` stands for `modules/gaussian_splatting/`. Paths and lines are from master `b1b97fc8ce`; search for the symbol if a line has moved.

## TST-01 Test groups that cannot turn CI red

P1, size M. Needs: real GPU. Issues: #1166.

### The TileRenderer GPU tests can fail without failing CI

- **You notice:** Nobody sees it directly; a broken splat rasterizer or sorter fallback can be merged while CI is green.
- **Where:** `tests/ci/run_gpu_harness.py:110`, `tests/ci/run_gpu_harness.py:554`, `gs/tests/tile_renderer_regression_test.cpp:4128`, `gs/shaders/tile_rasterizer_compute.glsl:269`
- **Today:** The GPU batch TileRenderer is not in REQUIRED_BATCHES, and it holds the four sorter tests of #586. In the nightly of 2026-12-25 (RTX 3080) it passed with 21 of 21 cases, but its error output still reported leaked objects (21 compute, 26 storage buffer, 21 shader); this was before #1882 and was not measured again. No test covers the order of the early-exit flag reset and the barriers in the shader.
- **Do:** Read a few more nightly reports; if the batch stays green, add it to REQUIRED_BATCHES. Fix or quarantine cases that fail, do not loosen the check. Add one small check that the flag reset stays between the two barriers.
- **Done when:** Making one of the #586 tests fail on purpose turns the GPU job red, and moving the flag reset above the first barrier makes a check fail; today neither happens.
- **Mind:** PR #1879 merges two GPU harness guards into one script and edits a comment in run_gpu_harness.py; start after it.

### Four headless test lanes can fail without turning CI red (222 test cases)

- **You notice:** A break in rules such as 'a composite that ignores scene depth counts as failed' can be merged with a green check.
- **Where:** `tests/ci/run_module_tests.py:210`, `tests/ci/run_module_tests.py:386`, `tests/ci/run_module_tests.py:391`, `tests/ci/run_module_tests.py:408`, `gs/tests/test_renderer_pipeline.h:420`
- **Today:** The lanes [Synthetic], [untagged], [Renderer] and TileRenderer are declared with strict False. check_test_lane_coverage.py reports 222 of 2401 cases that reach no strict lane and no GPU batch. In the nightly of 2026-12-25 all four lanes had 0 failures, but [untagged] had 4 skips.
- **Do:** Set [Synthetic], [Renderer] and TileRenderer to strict first. For [untagged], first move or tag the cases that skip, because a strict lane fails on a skip (docs/architecture/adr-advisory-lane-ledger.md). Correct the comment above the lane and the text in that ADR.
- **Done when:** When one case of each lane fails on purpose, run_module_tests.py exits non-zero for each lane; today it prints an advisory line and exits 0.
- **Mind:** PR #1879 edits other parts of run_module_tests.py. Do the task about GPU tests that never run first or together, because three of the skipping cases ask for a GPU.

## TST-02 GPU tests that never run

P1, size M. Needs: real GPU. Issues: #1166, #1847.

### Ten GPU tests of the tile rasterizer, and three other GPU tests, run in no lane

- **You notice:** Nobody sees it directly; a wrong blend of splats or a leak when the renderer is rebuilt would not be caught by these tests.
- **Where:** `gs/tests/tile_renderer_regression_test.cpp:3920`, `gs/tests/tile_renderer_regression_test.cpp:383`, `gs/tests/test_gaussian_splatting.cpp:36`, `gs/tests/test_phase1_integration.cpp:131`, `gs/tests/test_phase1_integration.cpp:198`
- **Today:** The only caller of run_all_tests() has no [RequiresGPU] tag, so the GPU batch filter does not select it. In the headless lane there is no RenderingServer, so the case returns without a check and counts as passed. The three other cases ask for a GPU device without the tag and only skip.
- **Do:** Split the wrapper into one [GaussianSplatting][TileRenderer][RequiresGPU] case per test with REQUIRE_LOCAL_GPU_DEVICE(), as the case at line 3965 does, and tag or delete the three other cases. Update docs/reference/renderer_release_gate_requires_gpu_tests.tsv. Extend check_test_lane_coverage.py so that a case that asks for a device without the tag fails; some of the ten may fail at first, fix or file those.
- **Done when:** The GPU harness report lists the ten cases with more than 0 assertions each, and the extended guard fails when the tag is removed from one of them.
- **Mind:** PR #1879 merges two GPU harness guards into check_gpu_harness_proofs.py and edits a comment in run_gpu_harness.py; start after it.

### Eight sorting tests are compiled but never run

- **You notice:** If a graphics card needs another sorter, the reason and the counter that a developer sees for it are not tested.
- **Where:** `tests/ci/check_test_linkage.py:102`, `gs/tests/test_gpu_sorting.cpp:377`, `gs/tests/test_gpu_sorting.cpp:444`, `docs/reference/renderer_release_gate_requires_gpu_tests.tsv:54`
- **Today:** test_gpu_sorting.cpp has 8 cases, but the linker leaves the file out; it is on the KNOWN_UNLINKED list with a link to #622, which is closed. #1847 lists what other tests cover: the sort order is covered, the choice of a fallback sorter is covered only in part, and its counters are not.
- **Do:** As #1847 proposes: move the cases at lines 377 and 444 into a linked file without [RequiresGPU] and see whether they pass. Then delete the rest of the file, its KNOWN_UNLINKED entry, its 8 rows in the tsv file and its count in renderer_release_gate_manifest.json.
- **Done when:** --list-test-cases shows 'AUTO policy decision matrix' and 'Fallback reason telemetry', both pass in a strict lane, and KNOWN_UNLINKED is empty.

### Two tests are started by nothing; one of them guards that games load the imported world

- **You notice:** If loading a world by its source path stops using the imported version, a game loses its level of detail tree and possibly no test says so.
- **Where:** `tests/runtime/test_hlod_import_remap.gd:1`, `docs/architecture/adr-hlod-streaming.md:1102`, `tests/ci/test_collect_production_qa_imports.py:32`, `gs/io/gaussian_splat_world_io.cpp:2296`
- **Today:** The first script is named only as a manual command in the ADR. The second test says in its own header that it is not registered, and it is skipped outside Windows, while the script it tests runs on Linux. It was not checked whether the export or world upgrade tests would notice a broken import path by accident.
- **Do:** Add the import remap test to a headless runtime profile after an editor import of a small world; test_world_import_retry.gd already runs such an import. For the collector test: port the fake tools from .cmd to shell scripts and register it, or delete it.
- **Done when:** A test branch where gaussian_splat_world_io.cpp:2296 always accepts the path fails in a CI lane, and the collector test runs on Linux with 0 skips or is gone.
- **Mind:** PR #1885 edits the collector script and run_runtime_validation.py; PRs #1887 and #1888 edit run_runtime_validation.py and runtime_scenarios.json.

## TST-03 A silent test counts as fine

P1, size M. Needs: real GPU. Issues: #891.

**A runtime test that prints nothing is still not counted as a failure.**

- **You notice:** Nobody sees it directly; a splat test that silently stops testing leaves the CI job green.
- **Where:** `tests/runtime/run_runtime_validation.py:43`, `tests/runtime/run_runtime_validation.py:129`, `tests/runtime/run_runtime_validation.py:774`, `tests/runtime/run_runtime_validation.py:1859`, `tests/runtime/run_runtime_validation.py:2676`
- **Today:** Step 1 is done (PR #915): tests must print [RUNTIME_PASS] with a number of checks. A test that exits with 0 and prints no marker gets the status no_completion_marker, which does not count as failed. The C++ runs still use fail_on_skip=False.
- **Do:** Do step 2 as the docstring at line 43 describes: check that five nightly reports in a row of each profile have a marker for every selected test, then make a missing marker a failure. A missing report does not count as a clean night. All 33 registered GDScript tests are in at least one profile.
- **Done when:** A registered test that prints nothing and exits with 0 makes run_runtime_validation.py exit with a non-zero code.
- **Mind:** PRs #1885, #1887 and #1888 edit run_runtime_validation.py.

## TST-04 GS-COMBINED-1: tell new failures from known ones

P1, size M. Needs: decision of the owner, real GPU. Issues: #1565, #1424, #1703, #788.

**The combined game scene check has always been red, so a new break in it does not stand out.**

- **You notice:** A change that breaks lights, picking or shadows in the combined scene shows the same red mark as every day, so the break can ship.
- **Where:** `.github/workflows/gs_combined_1.yml:27`, `tests/runtime/gs_combined_1_verdict.py:1178`, `tests/runtime/gs_combined_1_verdict.py:1378`, `tests/runtime/gs_combined_1_expectations.json:17`, `docs/governance/review-policy.md:75`
- **Today:** GitHub lists 683 runs of this workflow and none was successful (2026-12-25). The nightly of that day has A6, S1 and S3 failing in both variants. The script lists every live failure as a regression and exits with 1, whether it is old or new.
- **Do:** Start after PR #1879. Keep the check red, but print a separate line 'new failures compared with the known state' from a small pinned list per variant (assertion, failure code, issue). Do not add 'blocked' entries only to hide a failure; #1565 forbids that.
- **Done when:** A unit test in tests/runtime/test_gs_combined_1_verdict.py shows that a record with only the known failures reports no new failure, and the same record with C1 failing reports C1 as new.
- **Mind:** PR #1879 fixes the test errors behind C2 and S3, removes old blocks and leaves A6, S1 and V1 red. It does not separate new failures from known ones here; its new test room GS-ROOM-1 does that for its own checks.

## TST-05 GS-COMBINED-1: rules for S1, A6 and V1

P1, size M. Needs: decision of the owner, real GPU. Issues: #1424, #1703, #788, #1565.

### Rule for S1: a lamp shadow that Godot kept

- **You notice:** Nobody sees it directly; the combined scene check cannot go green.
- **Where:** `tests/runtime/gs_combined_1_verdict.py:645`, `tests/runtime/gs_combined_1_harness.gd:1272`, `docs/architecture/adr-one-route-many-producers.md:415`
- **Today:** S1 asks for shadow casters of every light in every frame, but Godot redraws a lamp shadow only when something near the lamp changes. In a nightly run on an RTX 3080 only 2 of 600 frames had a lamp shadow pass. The splats do reach lamp shadows: with a software renderer all four lamps cast.
- **Do:** Ask the owner. Proposal: judge a lamp with a kept shadow by its latest shadow drawing since start, not by the first one, which has no casters yet; a lamp that never drew a shadow stays red. The harness has to record this drawing.
- **Done when:** The rule is in section 9.3 of the ADR, S1 passes on the unchanged renderer, and a run with splat casting switched off turns S1 red for the lamps.
- **Mind:** Start after PR #1879, which removes the outdated S1 block and writes down the open rule. Do not change a limit.

### Rule for A6: a pixel that shows two surfaces

- **You notice:** Nobody sees it directly; the combined scene check cannot go green.
- **Where:** `tests/runtime/gs_combined_1_verdict.py:576`, `tests/runtime/gs_combined_1_verdict.py:557`, `tests/runtime/gs_combined_1_verdict.py:96`, `docs/architecture/adr-one-route-many-producers.md:412`
- **Today:** A6 fails at frames 234 and 366, although the pick itself is right. The judged pixel there shows part of the ball and part of the bright fence, so its colour is nearer to the fence. The world half of A6 judges only pixels that show one surface; the target half does not.
- **Do:** Ask the owner. Proposal: compare the colour only where at least 0.9 of the pixel is the ball, as the world half does for the fence. Keep the comparison of the pick with the reference for all frames.
- **Done when:** The rule is written down, frames 234 and 366 pass, a wrong pick still turns A6 red, and too few judged frames make A6 fail.
- **Mind:** Start after PR #1879, which describes the cause in the expectations file.

### V1: the split-screen job is missing

- **You notice:** A break of splats in split screen is not noticed.
- **Where:** `tests/runtime/gs_combined_1_verdict.py:971`, `tests/runtime/gs_combined_1_verdict.py:155`, `tests/runtime/gs_combined_1_expectations.json:28`, `docs/architecture/adr-one-route-many-producers.md:419`
- **Today:** V1 is blocked in both variants: the harness draws one view and the verdict has no evaluator for two. With a software renderer a probe drew both halves, but one half was not always the same as when drawn alone. The reason is not known.
- **Do:** Ask the owner whether V1 belongs to the first required version. If yes: explain the difference between the halves first, then draw two viewports with two cameras and run the checks A1 to A4 for each half. A missing half is a failure.
- **Done when:** V1 is judged from a record with two halves, and a half that is not drawn, or drawn with the camera of the other half, turns it red.
- **Mind:** Start after PR #1879, which updates the V1 entries.

### The path filter of the combined check misses files and would block harmless PRs

- **You notice:** A change to the code that puts splats into the frame can skip the check.
- **Where:** `.github/workflows/gs_combined_1.yml:44`, `.github/workflows/gs_combined_1.yml:27`
- **Today:** The filter lists renderer, shaders, lod, core, io and nodes of the module. It misses interfaces/, compute/ and the shadow code in servers/rendering/. A PR outside the list gets no status at all, so a required check would wait forever.
- **Do:** Remove the filter. Let a hosted job in the same workflow hold a short list of paths that cannot change the picture, such as docs/; if every changed file is on it, the status passes with 'not applicable'. Any other file, or an error in that decision, runs the check.
- **Done when:** A docs PR gets a green 'not applicable' without a self-hosted job, and a PR that changes only modules/gaussian_splatting/interfaces/tile_rasterizer.cpp runs the check.
- **Mind:** PR #1879 writes these conditions into docs/governance/github-settings.md but keeps the filter. Do this before the check becomes required; more PRs will then use the GPU runner.

## TST-06 Picture tests run with other settings than a new game

P1, size M. Needs: real GPU. Issues: #903, #1139.

**The picture tests run with settings that differ from what a new project gets.**

- **You notice:** A break in depth, shadows or view-dependent colour at default settings can pass most picture tests.
- **Where:** `tests/examples/godot/test_project/project.godot:36`, `tests/examples/godot/test_project/project.godot:41`, `tests/examples/godot/test_project/project.godot:60`, `tests/examples/godot/test_project/project.godot:61`, `gs/core/gaussian_splat_manager.cpp:1013`
- **Today:** The project sets depth_test=false, a cap of 65536 splats per tile, indirect_sh_scale=0.0, shadow_strength=0.0 and direct_light_scale=1.0. The module defaults are depth_test on, 1.0 for the first two scales and 0.5 for direct_light_scale. Some QA scenes set depth or colour scale back at run time, but none sets shadow_strength.
- **Do:** Run the QA scenes once with the five lines removed and look at the pictures. Then remove every line that is not needed, and let a scene that needs a special value set it itself. Keep a short reason next to each line that stays, checked by an existing guard.
- **Done when:** At least one QA scene each for depth, shadow and view-dependent colour passes with none of these five settings changed, and breaking shadows on splats in the shader turns the shadow scene red.
- **Mind:** PR #1886 changes the QA scoring and the test world in the same project; start after it. New baseline scores are needed.

## TST-07 Slowdowns are not noticed

P1, size M. Needs: real GPU, decision of the owner. Issues: #523, #778, #763, #883.

**Benchmark results are not stored and compared, so a slowdown is not noticed.**

- **You notice:** A player could get a game that runs 20 percent slower after an update, and no test would say so.
- **Where:** `tests/runtime/run_benchmark.py:85`, `docs/assets/data/benchmark_latest.json:1`, `.github/workflows/gaussian_production_gates.yml:105`, `.github/workflows/gaussian_production_gates.yml:281`, `tests/runtime/flythrough/flythrough_thresholds.json:1`
- **Today:** No code was found in run_benchmark.py that reads or compares an earlier run. The weekly job runs only the lanes city_flyover and long_soak, with an unoptimised build, and only uploads the results. The weekly HLOD flight has fixed limits, which covers large worlds in part.
- **Do:** Start small: run one fixed scene weekly with an optimised build, store fps and p95 with commit, GPU, driver and build type, and compare with the median of the last runs on the same machine. Report first; let it fail only after the normal spread is known.
- **Done when:** A run with an artificial delay of 30 percent per frame is marked as slower than the stored results, and three repeated normal runs are not.

## TST-08 Look at a real scan before a release

P1, size M. Needs: decision of the owner, real GPU, real scan, Windows. Issues: #1012, #1085, #1152.

**The check of a real scan by human eyes before the alpha is written down but was never done.**

- **You notice:** A player gets a release that nobody has looked at with a real captured scene.
- **Where:** `docs/governance/real-scan-visual-pass.md:11`, `docs/governance/real-scan-visual-pass.md:162`, `docs/governance/real-scan-visual-pass.md:280`
- **Today:** The page describes the procedure, the evidence folder and the signer field, and says that the pass was not yet executed. No evidence/ folder exists. Row C7 asks for loading and evicting chunks of the corridor world, but since #1875 the chunk route draws nothing.
- **Do:** First a docs PR: rewrite row C7 and its proof rules for the HLOD route (a paged world that is larger than its page pool). The pass itself must be done by the owner with the named scans; an agent can only prepare the scene, the camera path and the capture script.
- **Done when:** Row C7 can be carried out on current master, and a folder evidence/visual/<date>-<commit> with pictures and a named signer exists.
- **Mind:** #1085 (publish as draft) and #1152 (chunk identity for C7) are linked; #1152 may no longer be needed.

## TST-09 Separate render thread in CI

P1, size S. Needs: decision of the owner, real GPU. Issues: #1148.

**The starter template uses a separate render thread, but failures in that mode only give a warning.**

- **You notice:** A developer who starts from the template runs in a mode where wrong or missing splats do not stop a change.
- **Where:** `.github/workflows/baseline_qa.yml:1097`, `templates/gaussian_splat_template/project.godot:58`, `docs/development/known-public-alpha-limitations.md:483`, `tests/examples/godot/test_project/project.godot:57`
- **Today:** The nightly step that runs three scenes in this mode has continue-on-error and does not run on pull requests. The template sets thread_model=2, the test project uses 1, and no CI lane runs the template. Since #1880 a second nightly step does fail when GPU memory is not given back in this mode.
- **Do:** The owner decides: remove continue-on-error from the step (no failure was seen in the nightlies of 2026-12-24 and 2026-12-25), or ship the template with the default thread model. Then add the exit check that #1148 describes.
- **Done when:** A nightly with a broken scene in this mode ends red, or the template no longer sets thread_model=2 and the docs say so; today such a nightly ends green with a warning.
- **Mind:** PR #1879 adds a test room that uses this mode, report only.

## TST-10 Rest of the visual QA work

P2, size M. Needs: decision of the owner, real GPU. Issues: #1864.

### The picture tests have no absolute reference picture

- **You notice:** An error that hits both compared pictures the same way is not seen.
- **Where:** `tests/ci/run_baseline_qa.py:1116`, `tests/examples/godot/test_project/scripts/qa_test_base.gd:325`, `tests/examples/godot/test_project/scripts/qa_route_capture_base.gd:260`
- **Today:** The QA scenes compare two pictures of the same run. PR #1886 makes this score see colour, depth order and brightness, but it adds no fixed reference picture. No check compares the brightness of the pictures with an earlier run either.
- **Do:** Render one public asset with an independent reference renderer, commit that picture with its source and settings, and compare against it. The owner accepts the picture and the tolerance.
- **Done when:** A change that makes every scene 20 percent darker turns the lane red; today it passes.
- **Mind:** Start after PR #1886, which needs its scores recaptured on the GPU runner first.

### The benchmark similarity score looks at brightness only

- **You notice:** A benchmark can report a good similarity although colours are swapped.
- **Where:** `tests/examples/godot/test_project/scripts/benchmark_visual_metrics.gd:39`
- **Today:** This script has its own copy of the brightness-only score, on a picture shrunk to 256 pixels. PR #1886 replaces that score in the QA scenes and says that it does not change this script.
- **Do:** Use the score of PR #1886 here, too. Compare only with numbers from the same score. Do the same in the copy in test_project_deck.
- **Done when:** A picture with red and blue swapped fails in this script; today it can pass.
- **Mind:** Start after PR #1886.

## TST-11 Release candidate check

P2, size M. Needs: decision of the owner, real GPU. Issues: #1863, #1016, #960.

### The release check accepts any picture similarity value

- **You notice:** A release could pass its picture check with a report that says the pictures do not match at all.
- **Where:** `tests/ci/check_renderer_release_gates.py:2302`, `tests/ci/check_renderer_release_gates.py:2320`, `docs/reference/renderer_release_gate_manifest.json:352`, `tests/runtime/run_benchmark.py:2054`
- **Today:** The check only asks that capture_ssim_min and capture_psnr_min are not null. capture_threshold_pass_count and visual_reference_match are looked at only when they are present. run_benchmark.py normally writes both, so this needs a changed or edited report.
- **Do:** Require both fields, and compare similarity and PSNR with minimum values written in candidate_rules of the manifest.
- **Done when:** Two new cases in tests/ci/test_renderer_release_gates.py show that a report with similarity 0.0 and PSNR 0.0, and a report without the two fields, are refused; today both are accepted.
- **Mind:** PR #1885 changes the same script and manifest, but not this function; start after it.

### The release list of required GPU tests misses one batch, and nothing compares the lists

- **You notice:** A release could be approved with a report in which the streaming GPU tests never ran.
- **Where:** `tests/ci/run_gpu_harness.py:554`, `tests/ci/run_gpu_harness.py:566`, `docs/reference/renderer_release_gate_manifest.json:157`, `tests/ci/check_renderer_release_gates.py:633`
- **Today:** REQUIRED_BATCHES has 14 names, the manifest has 13; StreamingPipeline is missing. The check loops only over the names in the manifest. A normal full harness run fails by itself when the batch is empty, so only an older or edited report gets through.
- **Do:** Add StreamingPipeline with its real minimum number of cases to the manifest. Let _validate_gpu_harness_policy fail when the two sets of names differ in either direction.
- **Done when:** Removing any one name from the manifest makes check_renderer_release_gates.py fail in contract mode, and a GPU report without StreamingPipeline is refused.
- **Mind:** PR #1885 edits the same manifest and script; start after it.

### The GPU test report does not say which commit it belongs to

- **You notice:** A release could be approved with GPU results of another commit.
- **Where:** `tests/ci/run_gpu_harness.py:1764`, `tests/ci/check_renderer_release_gates.py:2653`
- **Today:** The GPU harness report names the path and time of the binary, but no commit. PR #1885 lets the release check read the commit of the runtime report and of the evidence summary, and says that the GPU report is not covered. The check only asks that the limitations page exists in the repository; it does not compare the page in the bundle with it.
- **Do:** Write the commit and the version of the binary into the harness report, as PR #1885 does for the runtime report, and check both. Compare the limitations page in the bundle with the page in the repository.
- **Done when:** A bundle with a GPU report of another commit is refused.
- **Mind:** Start after PR #1885.

### Alpha release gate: the scope question is decided, one rule in it can never match

- **You notice:** Nobody sees it today; the rule looks like a filter for P1 issues but does nothing.
- **Where:** `docs/reference/renderer_release_gate_manifest.json:35`, `tests/ci/check_renderer_release_gates.py:2471`, `tests/ci/test_renderer_release_gates.py:96`, `docs/architecture/adr-alpha-envelope-widened-to-streaming.md:410`
- **Today:** The accepted ADR includes streamed worlds in the alpha. What is left is the label alpha-relevant: the manifest uses it, but the repository has no such label. The code reads the rule only when classification_labels_any is empty, so today it has no effect.
- **Do:** Delete the field alpha_relevant_p1_labels_all, the code that reads it and its test data, or create the label and use it; ask the owner which. Then the owner can close the issue. That the gate has never run is tracked in #960.
- **Done when:** The manifest names no label that is missing in the repository, and python tests/ci/test_renderer_release_gates.py passes.
- **Mind:** PR #1885 edits the same manifest, script and test in other places.

### The check that must approve the first stable release has never run on real data

- **You notice:** The first attempt at a stable release will probably stop on errors in the check itself.
- **Where:** `tests/ci/check_renderer_release_gates.py:2635`, `.github/workflows/release_builds.yml:1688`, `.github/workflows/release_builds.yml:1745`
- **Today:** The step runs only when the channel is stable, and the last ten GitHub releases are all nightly prereleases. #960 asks for a way to run it without publishing and is open. PR #1885 states that no candidate can pass its new evidence check while two readiness flags are false on master (#1241).
- **Do:** Add a manual workflow option that collects the evidence of one commit and runs --mode candidate without publishing. Do it after PR #1885 and the other entries of this task. The owner has to decide about #1241.
- **Done when:** A manual run on a master commit prints the full list of candidate results without creating a release; no such way exists today.
- **Mind:** PR #1885 adds content checks to the same script.

## TST-12 Many objects and small assets in benchmarks

P2, size M. Needs: real GPU. Issues: #842, #790.

### The changelog's timing for 1000 splat objects has no measurement behind it, and no test would notice if it got slow again

- **You notice:** A game built from hundreds of splat props could become several times slower without any check turning red.
- **Where:** `CHANGELOG.md:75`, `tests/runtime/run_benchmark.py:85`, `docs/performance/index.md:187`
- **Today:** The changelog gives 19 to 29 ms and 159 to 188 ms before and about 4 and 6 ms after, on an RTX 3090, without splat count, resolution, build flags or commit. The numbers appear nowhere else in the repository. #842 (open) says that no benchmark lane varies the number of nodes; not every runtime scene was checked for this.
- **Do:** Best: add one benchmark or report-only scene with 1, 100 and 1000 GaussianSplatNode3D, at rest and moving, that records CPU frame time, and link its result. Small version: add the missing conditions to the changelog, or remove the numbers.
- **Done when:** The changelog line links a committed result or a lane that anyone can run to get it, or the numbers are gone.

### Benchmark scenes outside the main suite still accept test files that are too small

- **You notice:** A developer who runs one of these scenes by hand can get a frame rate for far fewer splats than its name suggests.
- **Where:** `tests/examples/godot/test_project/scenes/benchmark_suite/benchmark_suite_lane.gd:896`, `tests/examples/godot/test_project/scenes/synthetic_showcase.gd:137`, `tests/examples/godot/test_project/scenes/benchmark_unified.gd:184`, `tests/examples/godot/test_project/scenes/benchmark_small_baseline.gd:125`, `tests/examples/godot/test_project_deck/tests/fixtures/benchmark_asset_manifest.json:1`
- **Today:** Mostly fixed: imports use full quality, and the weekly job demands the large files. Only benchmark_suite_lane.gd compares the loaded splat count with the minimum; the three other scenes do not. The minimum of several synthetic files is the small fallback size, and the manifest of the deck project has no minimum at all.
- **Do:** Move the count check of benchmark_suite_lane.gd into benchmark_scene_contract.gd and call it from the other scenes in both projects. Print which asset was chosen. Then the owner can close the issue.
- **Done when:** Opening synthetic_showcase or benchmark_unified with a splat file below its minimum ends with an error instead of a result, and the deck manifest has minimum counts.

## TST-13 How frame times are measured

P2, size M. Needs: real GPU. Issues: none.

### The combined scene check compares splat passes alone with the target for a whole frame

- **You notice:** The report says that the frame time target is met at 3.6 ms, but this is not the frame time a player gets.
- **Where:** `tests/runtime/gs_combined_1_verdict.py:121`, `tests/runtime/gs_combined_1_verdict.py:933`, `gs/renderer/tile_renderer.cpp:3129`, `docs/architecture/adr-one-route-many-producers.md:343`, `tests/runtime/gs_game_1_harness.gd:1819`
- **Today:** P1 and P2 use gpu_frame_ms, which is the time of the splat tile passes only; meshes, shadows and post effects are not in it. The nightly record of 2026-12-25 has 92524 splats and shows P1 as passed with 3.63 ms against 25 ms. The targets are report-only.
- **Do:** Small fix: rename P1 and P2 to 'splat pass time', drop the comparison with the whole-frame targets, and print splat count and resolution next to the value. If the rows should keep the target, measure the interval between two frame_post_draw signals, as gs_game_1_harness.gd does.
- **Done when:** A unit test with gpu_frame_ms 3 ms and a frame interval of 40 ms does not give a pass against 25 ms; today it does.
- **Mind:** PR #1879 edits the harness and the expectations of the same check, not this rule.

### Benchmark P99 frame times come from a smoothed value and hide stutter

- **You notice:** The published worst-case frame times can look better than what a player feels when the game hitches.
- **Where:** `tests/examples/godot/test_project/scenes/benchmark_suite/benchmark_suite_lane.gd:1069`, `tests/examples/godot/test_project/scenes/benchmark_small_baseline.gd:176`, `tests/examples/godot/test_project/scenes/benchmark_unified.gd:321`, `main/main_timer_sync.cpp:415`, `docs/performance/index.md:88`
- **Today:** The scenes record delta * 1000 from _process, and Godot clamps that delta to the physics step. The performance page calls the number wall-clock time. Three published P99 values (8.33, 15.15 and 31.82 ms) are exact fractions or multiples of the 60 Hz physics step.
- **Do:** Measure the time between two RenderingServer.frame_post_draw signals with Time.get_ticks_usec(), as tests/runtime/gs_game_1_harness.gd does, here and in qa_performance_budget.gd. Add a note to the P99 column of the performance page that the old values are not reliable. Averages are not affected.
- **Done when:** A test scene that blocks the main thread for 14 ms in 3 of 100 frames of about 7 ms gives a P99 near 14 ms; a calculation from the engine code gives about 9 ms with today's value, not measured in a run.

## TST-14 Published numbers for the default route

P2, size M. Needs: real GPU, real scan, AMD card, decision of the owner. Issues: #1441, #1191, #523, #697, #790.

### There is no published frame time for the route that games actually use

- **You notice:** A developer cannot find out how fast GodotGS is today; every published number is from July 2026 and from code that has been replaced.
- **Where:** `docs/performance/index.md:3`, `docs/performance/index.md:48`, `README.md:64`
- **Today:** docs/performance/index.md says that all numbers were captured on 2026-07-19 and that no capture on the current route has been published. The five rows use generated test splats on the old resident route. The pages say so openly; the numbers are missing.
- **Do:** First publish the result of a GS-GAME-1 run (world, objects, lights and shadows, 1080p, RTX 3080) as a separate table with commit, build flags, hardware, budget and the note 'synthetic world'; the run of 2026-12-25 on master succeeded. Later add a real scan and an AMD card.
- **Done when:** docs/performance/index.md has at least one row for the HLOD route with meshes and shadows, with commit, GPU, resolution, splat budget, p95 and p99, and a committed data file behind it.

### The game scene performance test starts only by hand

- **You notice:** A change can make the game slower and nobody learns it until someone remembers to start the test.
- **Where:** `.github/workflows/gs_game_1.yml:7`, `tests/runtime/gs_game_1_lane.py:1`
- **Today:** The GS-GAME-1 workflow has only workflow_dispatch. Its last runs on master were on 2026-12-25 and succeeded, the newest at 149a3949d0, before #1875 and #1873 were merged. The world is generated, not a scan, and the card is an RTX 3080.
- **Do:** Ask the owner whether a weekly schedule on the GPU runner is acceptable (.github/workflows/AGENTS.md limits its use). If yes, add a schedule trigger. If no, write into the release checklist that this workflow must pass on the release commit and that its numbers are kept.
- **Done when:** There is a schedule in the workflow or a release step that names it, and the last result can be found without searching the run list.

### The published benchmark called '2m' draws 4.9 million splats, and its memory column cannot be checked

- **You notice:** A reader compares the numbers with the wrong amount of content.
- **Where:** `docs/performance/index.md:48`, `docs/performance/index.md:90`, `tests/runtime/run_benchmark.py:85`
- **Today:** The row dense_resident_2m reports 4,900,000 visible splats in 196 instances. The memory column comes from nvidia-smi with an error of about 200 MiB, and #697 (open) says that the committed data files do not contain it. The page itself states the real splat count and the origin of the memory value.
- **Do:** Remove the memory column, or let run_benchmark.py write peak GPU memory into its result and publish that at the next capture. Give the lane a name that matches its content when it is captured again; renaming it now would break the link to the old data.
- **Done when:** Every column of the table can be recomputed from a committed data file.

## TST-15 Performance numbers that are not real

P2, size M. Needs: real GPU. Issues: #1441, #530, #899.

### The performance display always shows 0 MB of GPU memory, and other reported numbers are never written

- **You notice:** A developer who switches on the performance display reads 'GPU Memory: 0.00 MB' in every scene.
- **Where:** `gs/interfaces/debug_overlay_system.cpp:621`, `gs/renderer/render_diagnostics_orchestrator.cpp:503`, `gs/renderer/render_types/render_performance_types.h:53`, `gs/renderer/render_data_orchestrator.cpp:97`, `tests/ci/check_metric_reset_parity.py:126`
- **Today:** Outside tests, no line assigns gpu_memory_usage_mb or buffer_upload_time_ms, uploaded_splat_count is only ever set to 0, and three sort fallback counters are never increased. All six are exported as statistics. The guard excuses them with reasons such as 'set by resource accounting each frame', which is not true.
- **Do:** Fill the memory value from the device ledger that render_diagnostics_orchestrator.cpp already reads at line 1627. Remove the five others from the statistics, or write them where the work happens. Let the guard require at least one real assignment for each excused field.
- **Done when:** With a loaded splat scene the display shows more than 0 MB and the value matches the ledger, and the guard fails when the only assignment of an excused field is removed.
- **Mind:** PR #1774 edits render_diagnostics_orchestrator.cpp in another place. compare_shared_layers_t0.py and probe_summary.py under tests/runtime/flythrough treat the value 0 as 'not measured'; check them.

### The value named GPU utilization is not GPU load, and the stall time adds the same waiting again on every check

- **You notice:** A developer who reads these numbers draws wrong conclusions about how busy the graphics card is.
- **Where:** `gs/renderer/gpu_performance_monitor.cpp:88`, `gs/renderer/gpu_performance_monitor.cpp:156`, `gs/renderer/render_resource_orchestrator.cpp:422`, `gs/renderer/render_diagnostics_orchestrator.cpp:541`, `gs/renderer/render_diagnostics_orchestrator.cpp:2728`
- **Today:** get_cached_completion_rate() divides finished frame records by all frame records, and the result is published as gpu_utilization_percent. detect_pipeline_stalls() adds the whole time since submission, less 16 ms, on every poll, so one long frame is counted many times. run_benchmark.py prints the stall count.
- **Do:** Rename the first value to what it is (share of frames finished) or drop it, at both places in render_diagnostics_orchestrator.cpp. Add only the time since the last poll to the stall total, or store the longest wait per frame. Update the key lists in the benchmark scripts of the test project.
- **Done when:** A module test that polls one unfinished frame ten times, up to 100 ms after submission, gets a stall total of at most 100 ms; today it gets several times that.
- **Mind:** PR #1774 edits render_diagnostics_orchestrator.cpp in another place.

### The monitor for total GPU frame time leaves out splat shadows and can show an old value

- **You notice:** A developer turns on splat shadows, sees no change in the GPU time monitor, and thinks they are free.
- **Where:** `gs/core/performance_monitors.cpp:554`, `gs/renderer/gs_shadow_caster.cpp:506`, `gs/renderer/tile_renderer.cpp:3132`, `docs/timing_metrics_reference.md:20`
- **Today:** The shadow caster draw records no GPU timestamp. _get_gpu_frame_time_ms() returns the last total without asking whether it is still valid, while the renderer keeps the old total and marks it invalid. The reference page calls the value 'total GPU frame duration for the tile renderer path'.
- **Do:** Put a timestamp pair around the shadow caster passes and publish it as its own monitor, and publish a validity monitor for the frame total. If that is too much for one PR, first state in the reference that shadows are not included and that the value can be old.
- **Done when:** With cast_shadow on and a shadowed light, a monitor shows a time above zero for the splat shadow passes on a real GPU, and a held frame total can be told from a new one through the monitors.

### Two monitors with 'gpu_time' in their name can show CPU time

- **You notice:** A developer adds up the GPU times on the dashboard and gets a wrong sum.
- **Where:** `gs/core/performance_monitors.cpp:563`, `gs/core/performance_monitors.cpp:578`, `gs/renderer/render_pipeline_stages.cpp:1598`, `docs/timing_metrics_reference.md:11`
- **Today:** gpu_time_cull_ms returns the cull stage time, which on the HLOD route is a CPU time. gpu_time_sort_ms falls back to the CPU submit time when there is no GPU sample. The reference page says so for sort, but not that cull is CPU time.
- **Do:** Publish the cull value under a CPU name and keep the old name only as a deprecated alias, or let it read zero. Let the sort monitor read zero when it has no GPU sample, or publish a source flag. Follow #899.
- **Done when:** A test with GPU timestamps disabled reads no nonzero value from any monitor whose name starts with gpu_time_, or a second monitor states that the source is the CPU.
- **Mind:** The benchmark scenes in the test project read gpu_time_cull_ms; update them in the same PR.

## TST-16 Blocks shared by C++ and shaders

P2, size M. Needs: nothing special. Issues: #527.

**Some data blocks shared by C++ and shaders are not checked against each other.**

- **You notice:** Nobody sees it directly; if one side is changed alone, splats can turn up wrong or not at all without a build error.
- **Where:** `tests/ci/check_gaussian_layout_sync.py:47`, `tests/ci/check_gaussian_layout_sync.py:1463`, `gs/interfaces/output_compositor.cpp:1330`, `gs/renderer/gaussian_splat_renderer.cpp:1771`, `gs/renderer/gs_shadow_caster.cpp:21`
- **Today:** The guard's own comments name what is missing: AssetMetaGPU and the blocks of viewport_blit.glsl and gs_shadow_blit.glsl. The shadow caster block has only a size check on the C++ side. The push block of the radix block sort is also written by hand on both sides (gpu_radix_block_sort.h and .cpp).
- **Do:** Move ViewportBlitPushConstant and ShadowBlitPushConstant to file level with a size check, teach the guard to accept float[N] against vecN, and add them and ShadowCasterPushConstant to its lists. Add the push block of the radix block sort (modules/gaussian_splatting/renderer/gpu_radix_block_sort.h:84) as well. AssetMetaGPU needs support for an array of structs.
- **Done when:** Swapping two fields in viewport_blit.glsl, gs_shadow_blit.glsl, gs_shadow_caster.glsl, in the push block of the radix block sort or in AssetMetaGPU in gs_instance_layout.glsl makes check_gaussian_layout_sync.py fail; today it passes.

## TST-17 Shadow bias test

P2, size S. Needs: nothing special. Issues: none.

**The shadow bias test checks a copy of the formula, not the shader.**

- **You notice:** A wrong edit of this shader function gives dark speckles or light leaks on splats in shadow while its test stays green.
- **Where:** `gs/tests/test_lighting_bias.h:4`, `gs/tests/lighting_bias_cpu_mirror.h:33`, `gs/shaders/includes/gs_lighting_common.glsl:34`, `tests/ci/test_shader_host_numerics.py:44`
- **Today:** The cases call a C++ copy of gs_compute_receiver_bias. No test reads the shader file for this function. The two bodies are the same today; the shader version is used in tile_binning.glsl and tile_resolve.glsl.
- **Do:** Add a case to tests/ci/test_shader_host_numerics.py that runs the real GLSL function with a few radii and with the upper limit on and off. After that the C++ copy and its test can be deleted.
- **Done when:** Changing max to min in the shader function makes the new case fail; today every test stays green.
- **Mind:** PR #1887 adds a class to the same Python file that reads gs_lighting_common.glsl for another function. Start after it and reuse its setup.

## TST-18 Crashes inside the test groups

P2, size M. Needs: nothing special. Issues: #844.

**46 places in the module tests read past a list that is too short and can end the whole test run.**

- **You notice:** Nobody sees it directly; one short result removes all results of a test group, so the real failure is hard to find.
- **Where:** `tests/ci/size_then_index_baseline.json:1`, `tests/ci/check_require_null_deref.py:623`, `gs/tests/test_resident_atlas_budget.h:111`, `gs/tests/test_gaussian_importance.h:65`
- **Today:** The detector exists and runs; today it prints 46 baselined sites across 18 files and 0 new ones. The largest groups are test_resident_atlas_budget.h (7), test_renderer_pipeline.h (6) and test_gaussian_importance.h (6).
- **Do:** Convert file by file: test the size, and on a mismatch call FAIL and return, or use an else branch when later checks are independent. Do not use search and replace; the issue names two places where an early return is wrong. Remove each converted place from the baseline file.
- **Done when:** python tests/ci/check_require_null_deref.py reports 0 baselined size-then-index sites, or a lower number for each partial PR.

## TST-19 Risk class of interfaces/

P2, size S. Needs: decision of the owner. Issues: #1017.

**Changes in interfaces/ (sorter, culler, compositor) get a lower risk class and skip some GPU evidence.**

- **You notice:** Nobody sees it directly; a change to the splat sorter gets a weaker review than the same change one folder away.
- **Where:** `.agentic/policy.json:161`, `.github/workflows/baseline_qa.yml:202`, `.github/workflows/baseline_qa.yml:210`, `scripts/agentic/classify_change.py:1`
- **Today:** classify_change.py prints R1 for interfaces/gpu_culler.cpp and R2 for a renderer/ file. The folder is missing from the R2 paths and from the two lists in baseline_qa.yml that start the production evidence and the slow streaming tests. The GPU harness does run for the whole module.
- **Do:** Add modules/gaussian_splatting/interfaces/** to the R2 paths and the folder to both lists in baseline_qa.yml. Add a test that compares the lists with the folders, so that the next moved file is not missed. The PR edits the policy itself, so it is graded in the top class.
- **Done when:** classify_change.py --paths modules/gaussian_splatting/interfaces/gpu_culler.cpp prints R2, and a test fails when the folder is removed from any of the three lists.
- **Mind:** PR #1879 edits .agentic/policy.json: it asks for pictures and a GPU review for interfaces/ in an R1 text, but does not add the folder to the R2 paths.

## TST-20 Required build check

P2, size S. Needs: decision of the owner. Issues: none.

**A change that does not compile can be merged to master.**

- **You notice:** A developer who pulls master can get a build that does not compile or fails its tests.
- **Where:** `docs/reference/build-test-ci.md:303`, `.github/workflows/baseline_qa.yml:366`, `.github/workflows/baseline_qa.yml:656`
- **Today:** Branch protection read from GitHub on 2026-12-25 lists two required checks, agentic-pr-gate and docs-build. Build, module tests and GPU jobs run on pull requests and show red, but do not block. This is documented and a person decides each merge, so it is a gap in the process, not a wrong claim.
- **Do:** Add one hosted status job to baseline_qa.yml that always runs, passes when the PR changed no code, and fails when cpu-tests or gpu-tests failed or was skipped. Then the owner adds it as a required check. Decide what happens when the GPU runner is offline; the smaller step is to require only the hosted build and module tests.
- **Done when:** A test pull request with a compile error shows the merge button blocked; today it is not blocked.
- **Mind:** PR #1879 describes in docs/governance/github-settings.md how to require the combined scene check, not the build.

## TST-21 Sanitizers and validation layers

P2, size L. Needs: decision of the owner, real GPU. Issues: #1557.

**No CI lane uses memory sanitizers or the Vulkan validation layers.**

- **You notice:** A crash or flicker that appears only sometimes, or only on another graphics card, is not found before a player has it.
- **Where:** `.github/workflows/baseline_qa.yml:656`, `main/main.cpp:1300`, `platform/linuxbsd/detect.py:37`
- **Today:** A search in .github, tests/ci, tests/runtime, scripts, .agentic and the reference, governance and testing docs finds no use of a memory sanitizer or of the validation layers. The engine has both switches: --gpu-validation and the use_asan, use_ubsan and use_tsan build options.
- **Do:** Start small: one weekly hosted job that builds with use_asan=yes use_ubsan=yes and runs the strict headless module lanes. As a second PR, run the GPU harness with --gpu-validation, record today's messages and fail on new ones. The validation layer must be installed on the GPU runner by hand, because jobs there have no sudo.
- **Done when:** A scheduled run turns red when a test branch adds a read after free in a module test, and a second one turns red when a test branch removes a needed barrier.

## TST-22 Failures seen only with software rendering

P3, size M. Needs: real GPU. Issues: none.

**Some tests fail with software rendering although they pass in CI.**

- **You notice:** A developer without a graphics card sees red tests and cannot tell their own error from an old one.
- **Where:** `tests/runtime/test_hlod_streamed_resize_views.gd:1`, `gs/tests/tile_renderer_regression_test.cpp:4182`, `gs/tests/tile_renderer_regression_test.cpp:4209`, `gs/tests/tile_renderer_regression_test.cpp:4237`, `gs/tests/test_spz_importer.h:733`
- **Today:** With a software renderer and a build of ff2278f3, the resize test and three sorter tests of the TileRenderer group failed; one SPZ test (antialiased flag of files from the official tools) failed in a local Linux build without a GPU. The CI nightly of the same commit passed all of them, the first four on an RTX 3080. #1873 has changed the resize test since; it was not run again with a software renderer.
- **Do:** Find the reason for each of the five. Where a test needs a real card, let it say 'not judged on a software device' with the reason. The SPZ case needs no GPU, so compare the local build with the CI build.
- **Done when:** Each of the five has a known reason, and a local run with a software renderer ends green or names what it did not judge.
- **Mind:** Do not loosen a limit to get a green run.
