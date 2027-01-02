# GitHub Actions Workflows

This directory contains 16 active workflow files.

GitHub's Actions tab can also show historical workflow names from past runs, disabled files, or workflow files that are no longer present in this directory. This README tracks the workflow files currently checked into `.github/workflows/`.

## CI layout (CI diet, maintainer approval 2026-11-07)

The maintainer approved this layout on 2026-11-07. Goal: a PR's CI finishes in
about 15-20 minutes and a merge costs about 30 instead of about 110 self-hosted
runner-minutes, without deleting a check that catches product bugs. Every moved job
names where its coverage runs now (PR body of the CI-diet PR, and the table in
`docs/reference/build-test-ci.md`).

| When | What runs | Self-hosted runner |
| --- | --- | --- |
| Every PR / merge-queue entry | `agentic-pr-gate` (required; the **only** run of the guard phase, `run_module_tests.py --guard-only --guard-self-tests auto`), `docs-build` (required), `baseline_qa.yml` (`changes`, hosted `cpu-tests` as four matrix jobs `rest`, `worldio`, `orderpass` and `planreads`, and one self-hosted `gpu-tests` job that builds once from the persistent scons cache), `gaussian_shader_validation.yml` (path-filtered) | `gpu-tests` only, and only when the PR touches code or CI inputs that this job executes (guards, Python unit tests and `run_module_tests.py` alone start no GPU job); draft PRs not until they are marked ready for review; fork PRs never |
| Push to `master` | `docs_pages.yml` deploy; `build_cache.yml` (hosted, code changes only) | none |
| Nightly on `master` HEAD | `gaussian_shader_validation.yml` 00:15, `baseline_qa.yml` 00:30 (every path filter off, full guard phase incl. every guard self-test, all doctest lanes, all GPU lanes, evidence collector, harness baselines in compare mode), `release_builds.yml` 02:30 (Linux + Windows, export templates, finite-math guard, export smoke, publish, prune), 04:45 (retry only if the nightly is missing), `gs_room_1.yml` 05:00, not on Sundays (report-only), `release_ci_runtime.yml` 06:00, `gs_combined_1.yml` 07:30 (report-only) | start times are staggered, but nothing keeps two nightlies apart: a long or late run meets the next one. The GPU runner takes one job at a time, so the later job waits, and jobs of two workflows can alternate |
| Weekly | `gaussian_production_gates.yml` open-world proof (Mon 03:30), `codeql.yml` (Sun 04:00, hosted), `beyond_vram_flythrough.yml` fly-through lane (Sat 22:00, report-only) and its liveness watchdog (Mon 06:00, hosted), which also reports when the schedule of `gs_room_1.yml` started no run in the last 3 days | open-world proof; beyond-VRAM `flythrough` (RTX 3080) |

**Accepted risk (maintainer approval 2026-11-07):** per-merge release builds and
duplicate gate runs moved to nightly; up to one-day detection window for regressions
on master accepted. A regression that only appears when two individually green PRs
combine, a release-packaging or export-smoke regression, and a guard self-test that
a PR's path gate skipped are caught by the next nightly instead of on the merge. The
same record is in `.github/workflows/AGENTS.md` and
`docs/governance/recorded-relaxations.md`.

## Active Workflows

| Workflow | File | Purpose | Notes |
| --- | --- | --- | --- |
| Baseline QA Automation | `baseline_qa.yml` | The per-PR CI and the nightly full run: module doctest lanes, PLY/pipeline/runtime categories and the headless-ci profile (hosted `cpu-tests`); GPU sorting / render-thread characterization, the blocking QA-scene visual gate, the golden-image GPU harness, the blocking `streaming-gpu-ci` runtime gate, three splat scenes with a separate render thread (world change and the two physics interpolation scenes; nightly and dispatch only, advisory: red is a warning) and the production evidence collector with readiness enforcement (self-hosted `gpu-tests`). | Triggers: `pull_request` (`opened`, `synchronize`, `reopened`, `ready_for_review`), `merge_group`, `schedule` (00:30 UTC), `workflow_dispatch`; no push. `changes` (hosted, API only) decides per PR: no code change runs neither `cpu-tests` nor `gpu-tests`; a change to guards, Python unit tests or `run_module_tests.py` only runs `cpu-tests` alone; a draft PR runs `cpu-tests` but not `gpu-tests` (`changes` reads the PR's live draft state, not the event payload, and writes "GPU CI: not run, draft PR" to the step summary), and `ready_for_review` starts the full run; the harness, the evidence collector and the two slow streaming scenarios keep their own path filters; the nightly turns every filter off. `gpu-tests` builds in-job from `/opt/actions-runner/godotgs-scons-cache` (no artifact round trip), `dev_build=yes optimize=speed_trace`. `cpu-tests` is the only job that runs the module doctest lanes, split into the matrix jobs `worldio`, `orderpass`, `planreads` (one slow lane each) and `rest` (`--lane-set`; `rest` is the derived complement, so together they run every lane once). Its build only reads the object cache that `build_cache.yml` fills from master, and writes the hit rate to the step summary. The evidence collector reports them as `NOT_RUN_HERE`. `cpu-tests` runs `run_module_tests.py --skip-guards` on PRs (the guard phase ran in `agentic-pr-gate`; the binary-dependent guards still run) and the full phase nightly. The `qa` scene category runs on the real display with `--qa-require-capture --require-qa-baseline` (#522) — headless cannot create a RenderingDevice, so the scenes would capture nothing and the category would degrade to a skip. That step is compare-only and never rewrites its own baseline. |
| Docs Pages (Versioned) | `docs_pages.yml` | Checks the docs on every PR (`docs-build`) and builds and deploys MkDocs docs with mike versioning to `gh-pages` (`deploy`). | `docs-build` runs on every `pull_request` (no path filter), `merge_group`, push and dispatch on `ubuntu-latest` with `contents: read`, never deploys, and has no job-level `if:`. It regenerates the docs artifacts, fails if a committed generator output is stale (`git diff --exit-code`), stages, checks the media budget and runs `mkdocs build --strict`; `scripts/docs/release_acceptance.py` runs report-only (`continue-on-error`). `docs-build` **is** a required status check on `master` (see [Required Checks](#required-checks)). `deploy` (`contents: write`) runs only on push/dispatch: it publishes `latest` from `master/main` and versioned docs from `v*` tags, and does not depend on `docs-build`. Only `latest` publishes the Doxygen C++ API; for a `v*` tag, `scripts/docs/redirect_cpp_api_to_latest.py` replaces the staged `api/cpp` tree with a redirect page to latest's copy before the build. |
| Gaussian Production Gates | `gaussian_production_gates.yml` | Weekly open-world proof evidence that gates no merge (`openworld-proof-dev`, `openworld-proof-weekly`). | `schedule` (Mon 03:30) and `workflow_dispatch` only since the CI diet: its former per-PR jobs moved (`guards` -> `agentic-pr-gate` + nightly; `module-validation` -> `baseline_qa.yml` `cpu-tests` / `gpu-tests`). Compiles the Linux test editor in `build-linux-editor` (self-hosted, no `gpu` label) and hands it to `openworld-proof-evidence` as a commit-pinned artifact (see [Build and GPU-test split](#build-and-gpu-test-split)). |
| Gaussian Shader Validation | `gaussian_shader_validation.yml` | Validates shader compile matrix and host/shader contract checks. | Focused shader CI gate. Path-filtered `pull_request` and `merge_group`, nightly `schedule` (00:15) without a filter, `workflow_dispatch`; no push. |
| CodeQL | `codeql.yml` | CodeQL code scanning (`c-cpp`, `python`, `actions`, `build-mode: none`). | GitHub-hosted, weekly (Sun 04:00) + `workflow_dispatch`; `security-events: write` on the job only. Replaces GitHub's CodeQL default setup, which must be switched off in the repository settings (advanced-setup uploads are refused while it is on). |
| Release Builds | `release_builds.yml` | Builds Linux and Windows editors for CI artifacts, nightly prereleases, and stable-tag publishes, plus the Linux and Windows `target=template_release` export templates. | Triggers since the CI diet: `schedule` (02:30 primary, 04:45 fallback), `push` of `v*` tags, `workflow_dispatch`; no `pull_request`, branch push or path filters. The fallback uses a fresh default-branch SHA and runs the normal build and publish gates only if the UTC day's nightly release is missing. Publishes Linux tarballs and Windows zips on the nightly schedule and on `v*` tag pushes. Whenever a Windows editor zip ships, the Windows export template zip ships with it: `release_candidate_gate` attests it and `publish_release` re-verifies it with `--require` (#994). `publish_release` publishes atomically through `tests/ci/release_publish.py`: it uploads into a draft release under a staging tag, requires the draft to hold exactly the planned assets (state, size, digest, every `.sha256` paired with its archive), and only then publishes it; any earlier failure deletes the draft (also on cancel), so an aborted upload never leaves a partial public release (run 47252830978 did). The Windows editor is optimized (no `dev_build`) on every channel. The Linux nightly editor stays `dev_build=yes`. The `finite_math_guard` job blocks publication on every channel, and the `release_candidate_gate` job gates the stable/tag publish path (both-platform builds + `--mode candidate` validation, fail-closed); see below. The two export-template jobs (#825) are **not symmetric**, and the difference matters when diagnosing a blocked release. `build_linux_export_template` is **transitively gating**: `export_smoke_linux` lists it under `needs:`, and both `release_candidate_gate` and `publish_release` list *that* job and assert its result. So a failed Linux template build (or Linux editor build) skips the smoke test, and a skipped smoke test blocks **every stable/tag publish and every nightly**. Nothing in either publication `if:` names the template job directly; the block runs entirely through `export_smoke_linux`, which is why a red Linux template build presents as a *skipped* smoke test rather than as a failed one. `build_windows_export_template` (GitHub-hosted `windows-latest`) is **inside the publication closure**: `release_candidate_gate` and `publish_release` list it under `needs:` and require its success whenever `build_windows` succeeded, because they download, attest and `--require` the Windows template zip (#994); without that edge the gate could run before the template build finished and die with "artifact not found", blocking Linux too. It is built and attested but not executed. The Linux template that `export_smoke_linux` executes is not itself a published asset (only the Windows template zip is attached to releases). Kept honest by `tests/ci/test_release_publication_gating.py`, which derives the transitive `needs:` closure of the release-side-effect jobs and fails if this README or `release_builds.yml` still describes a job inside that closure as ungated. See [export templates](../../docs/development/export-templates.md). The blocking export smoke is `export_smoke_linux`: it runs `tests/runtime/run_export_smoke.py --target linux` against the Linux template built by the same run on the self-hosted Linux GPU runner (RTX 3080, real Xorg at `DISPLAY=:0`) — it exports the test project and launches the exported binary, plus a negative control that requires an empty `custom_template/release` to be rejected for the missing-template reason specifically (a timeout, a crash or an unrelated error fails the control), plus the paged-world runs (`--paged-world`, #1632): a synthetic V4 paged world must stream from the PCK (successful page reads after a camera move) with a plain PCK and with PCK encryption that excludes the package, and must be refused (`v4_encrypted_pack_unsupported`) when the package itself is encrypted. It is wired **into the publication dependency graph**, not beside it: `release_candidate_gate` and `publish_release` both list it under `needs:` (which is what makes publication wait for it) and both assert `result == 'success'` (which is what makes a failure block, since under `always()` a `needs:` entry alone gates nothing). It is required on every publishing channel with no outage tolerance: the Linux payload ships on every channel. **The Windows exe is no longer executed by any gating lane.** `export_smoke_windows` (the same script, `--target windows`) is kept, routed to `[self-hosted, Windows, X64, gpu, d3d12]`, and is **skipped unless the repository variable `GODOTGS_WINDOWS_GPU_RUNNER` is `true`** (there is no Windows GPU runner today; without the variable a job targeting those labels would queue for about 24 h and, with `cancel-in-progress: false`, hold every later release run behind it). It is deliberately not wired into `release_candidate_gate` or `publish_release`: it is in no `needs:` list and no `if:`, so it blocks nothing whether it runs or is skipped, and the Windows editor and template zips ship built (on `windows-latest`) but unexecuted. The release text and the `publish_release` job summary say so: Windows export smoke **NOT_RUN** with its reason, or **NOT_AWAITED** when a runner is configured, never passed (`tests/ci/release_publish.py notes`). Kept honest by `tests/ci/test_release_publication_gating.py`, which evaluates both `if:` conditions over a truth table. |
| Agentic PR Gate | `agentic_pr_gate.yml` | Fork-safe, always-on gate: validates every workflow plus the agentic control plane, runs the validator/agentic tests, the agentic/governance link check, and the GPU-free `--guard-only` lane. | GitHub-hosted (`ubuntu-latest`); installs its PyYAML parser from the version-and-hash-pinned `tests/ci/requirements-automation.txt`, runs on every PR and the merge queue. Required status check (job name): `agentic-pr-gate`. |
| Build Cache (master) | `build_cache.yml` | Fills the object cache that the hosted `cpu-tests` jobs read (see [Build cache of the hosted jobs](#build-cache-of-the-hosted-jobs)). | GitHub-hosted. `push` to `master` with code changes, `schedule` (23:15 UTC) and `workflow_dispatch`; the job runs only on `refs/heads/master`. **Not a check**: a failure costs build time only. |
| GS-GAME-1 | `gs_game_1.yml` | ADR dynamics §7 vertical slice on synthetic raw V4 T0. | **Dispatch-only, report-only, not required.** Optimized `tests=yes` binary built on the self-hosted CPU runner and commit-pinned with `stage-binary`/`install-binary`, after the same hosted Baseline QA wait as beyond-VRAM. RTX 3080 GPU runner; ledger cap 8 GB, always labelled an approximation, never a mid-range result or game alpha. The subject, dynamics-off arm, P2's four sampling-only repeat runs (three on and three off in total, interleaved, #1690) and all forcing controls run in one job. Raw JSON, per-row verdict and verdict SHA256 only; no generated worlds or real-scan data in artifacts. One pending run in `gs-game-1-dispatch`, no cancellation. The hosted `report` job always runs and fails on a skipped, failed or absent dependency. `prime_world_cache=true` (default) primes the synthetic semantic raw T0 cache when absent/stale. |
| CPU batch | `cpu_batch.yml` | Long CPU runs of a lane branch without a PR (user decision 2026-12-10), so a lane's PR CI runs once: `build` (optimized `tests=yes` producer, uploaded commit-pinned through `stage-binary` as `cpu-batch-godot-editor-tests-<sha>`, 3 days), `module-tests` (`run_module_tests.py --skip-guards` on a `dev_build=yes tests=yes` editor, as the PR lanes) or `ooc-bake` (`realscan_world.py` with a job file from the ref; sources must be repository files or read-only `/srv/gs-testdaten`). | **Dispatch-only, report-only, not required**; no push or PR trigger. Hosted `resolve` refuses a job outside the allow-list and a ref that no branch of this repository reaches (a fork-only commit, `refs/pull/*`) before anything reaches the runner. `cpu-batch` runs only on `[self-hosted, Linux, X64, cpu]`, never on the GPU runner; the `cpu` label must be on `ci-cpu-1` before the first dispatch, else the job queues and the run ends red. Inputs reach shell steps only through `env`. Concurrency group `cpu-batch-<job>-<ref>`, shared with no other workflow, `cancel-in-progress: false`: one running and one pending run per group, and a third dispatch for the same job and ref replaces the pending one. 360-minute timeout. **It does occupy the CPU runner:** while a batch runs on `ci-cpu-1`, the build of `gs_combined_1.yml` (label `cpu`) waits up to the batch's 6 hours, and the CPU build jobs of `gs_game_1.yml`, `beyond_vram_flythrough.yml`, `release_ci_runtime.yml`, `gaussian_production_gates.yml` and `gaussian_shader_validation.yml` (`[self-hosted, Linux, X64]`) wait as long or land on the GPU runner; dispatch long batches when no producer run is due. Only `tests/ci/cpu_batch.py` comes from the workflow commit; everything else runs from the dispatched ref. Logs, the lane ledger and the bake's `summary.json`/`bake_report.json` only (7 days); no world, scan data or other binary. The hosted `report` job fails on a skipped or failed run. Contract: `tests/ci/test_cpu_batch_workflow.py`. |
| One GPU test | `gpu_single.yml` | One GPU test, runtime scenario or script of a branch, for one commit or two (red and green, before and after). How to: [One GPU test on a branch](#one-gpu-test-on-a-branch). | **Dispatch-only, report-only, not required.** Hosted `resolve` checks the inputs with the rules of `cpu_batch.yml`. `build` compiles every commit on `ci-cpu-1` with a read-only object cache. `gpu-single` then runs on the RTX 3080 runner, 90 minutes at most, and waits in the same queue as the PR checks. Logs, report and pictures: 7 days. Contract: `tests/ci/test_gpu_single_workflow.py`. |
| GS-COMBINED-1 Gate | `gs_combined_1.yml` | The game-scene acceptance gate of `docs/architecture/adr-one-route-many-producers.md` section 9: a streamed world (variant A: a V4 package from the out-of-core builder with the GSQ codec; variant B: baked in memory and stored exactly), 32 movable splat objects, a pick target, an animated mesh character and five shadowed lights in one frame, judged per assertion by `tests/runtime/gs_combined_1_verdict.py`. | Four jobs. `build-linux-editor` compiles the optimized editor with tests on `ci-cpu-1` (label `cpu`), with the same compile arguments as `gs_game_1.yml` and `beyond_vram_flythrough.yml`, and hands it over commit-pinned (`stage-binary`/`install-binary`). `gs-combined-1-gpu` compiles nothing: it verifies that binary and runs `run_runtime_validation.py --profile gs-combined-1` on the self-hosted Linux GPU runner (RTX 3080). Both carry the per-job fork guard; it uploads the records, verdicts and screenshots, and writes the per-assertion table to the job summary, with the state of the machine during each variant (clocks, temperature, power, CPU steal time; `gpu_state.json` in the evidence). `measurement-neighbours` (GitHub-hosted, `actions: read`) names the jobs that ran on `ci-cpu-1` during the measurement; it decides nothing. `gs-combined-1` is the status: GitHub-hosted, `needs:` both jobs, `if: ${{ always() }}` as its only job-level condition, and passes only when both results are `success`; a build that delivered nothing is red `NOT_RUN` with `gs_combined_not_run_no_binary`. Draft PRs skip both self-hosted jobs and the hosted status reports red `NOT_RUN` with `gs_combined_not_run_draft`; `ready_for_review` and later pushes to non-draft PRs run the GPU job. Fork skips retain `gs_combined_requires_trusted_branch`. Runs on `pull_request` (`opened`, `synchronize`, `reopened`, `ready_for_review`), the schedule and dispatch (no push trigger: nothing self-hosted runs on a push to `master`). **Reported, not required**: it is red until every assertion is live; `tests/runtime/gs_combined_1_expectations.json` lists each blocked assertion with its issue, and a blocked assertion is never green. Making it required is a maintainer decision, taken once that file blocks nothing; the check to require is called `GS-COMBINED-1`, not `gs-combined-1` (steps: `docs/governance/github-settings.md`). On `pull_request` the workflow is **path-filtered** (renderer, shaders, lod, core, io, nodes, the gate's own `tests/runtime/gs_combined_1*` and `test_gs_combined_1*` files, `run_runtime_validation.py` and the workflow file); the schedule and dispatch are unfiltered. A workflow-level path filter skips the whole workflow, the status job included, so a filtered PR reports **no** `GS-COMBINED-1` status. That is acceptable only while the check is not required: **before `GS-COMBINED-1` is made required, the path filter must be replaced with in-job change detection** (a job that always runs and reports), or every PR outside those paths blocks on a check that never reports. |
| GS-ROOM-1 | `gs_room_1.yml` | The playable room on a real scan: 14 checks for defects seen before or feared, not a judgement of the whole picture (`tests/runtime/README.md`, section GS-ROOM-1). | **Nightly except Sundays (the weekly flight may still have jobs then) and dispatch, report-only, not required.** `build-linux-editor` (`cpu` label) hands a commit-pinned optimized `tests=yes` editor to `gs-room-1-gpu` (`[gpu, rtx3080]`: only that runner has the scans). It reads `$GS_ROOM_SCAN`, else `$GS_TESTDATA/3dgs-szenen/bicycle-30k.ply`; without the file the run is NOT RUN and red. The hosted `gs-room-1` job always reports, and it is red when a listed known failure has no open issue. Uploads the verdict, the numbers and the pictures of the generated room; pictures of the scan, its name, its path and the output of its bake only when the repository variable `GS_ROOM_UPLOAD_SCAN_PICTURES` is `true`. |
| Runner maintenance | `runner_maintenance.yml` | Lists, or on request deletes, the old test worlds that two of our projects left in the user data folder under `HOME` of the GPU runner ([Runner disk hygiene](#runner-disk-hygiene)). | **Dispatch-only, not a check.** `mode=list` (default) changes nothing; `mode=delete` runs only from `master` and only with the resolved path that the list printed. No build, no GPU use. |
| Release-CI Runtime Evidence | `release_ci_runtime.yml` | Nightly + manual evidence lane for the canonical release-ready runtime profile `release-ci` (non-headless GDScript runtime suite + required renderer proof). | Self-hosted Linux GPU runner (RTX 3080). **Not a required PR gate** — schedule + `workflow_dispatch` only. Runs `run_runtime_validation.py --profile release-ci --gd-mode gpu-vulkan --skip-cpp` (`gpu-vulkan` resolves to the `x11` display driver on Linux, against the runner's real Xorg at `DISPLAY=:0`). |
| Beyond-VRAM Fly-through | `beyond_vram_flythrough.yml` | BV-06b of `docs/architecture/adr-beyond-vram-worlds.md` (sections 9.1, 9.2, D-14): the full beyond-VRAM fly-through lane, grown from BV-06a's minimal dispatch probe. | `schedule` weekly Saturday 22:00 UTC (the HLOD route on Tier A, as `mode=flythrough_hlod`; at night so the single GPU runner is free during the day) and Monday 06:00 UTC (the liveness watchdog), plus `workflow_dispatch`; no PR or push trigger; **not a required check, gates no merge** (the job itself fails on a non-PASS job verdict, see below). GitHub-hosted `baseline-qa-gate` (`actions: read` + `contents: read`) makes non-watchdog dispatches wait for green Baseline QA on the same SHA before either self-hosted build starts; it polls every 60 seconds, fails closed on any non-success conclusion or API error, and on a green run whose GPU job did not succeed (`gpu_not_run`: a draft PR, or no change that job executes; mark the PR ready or dispatch `baseline_qa.yml` on the ref), and has a 175-minute script deadline inside a 180-minute job timeout. If no run appears after a five-minute creation grace, `baseline_qa_gate=absent` permits an ungated run with an explicit notice, job output and summary; absent is scheduling information, never green QA evidence. The weekly schedule runs the hosted job with `baseline_qa_gate=not_applicable (schedule)` and proceeds without waiting for QA. The watchdog never depends on the gate. `build-linux-editor` (self-hosted, no `gpu` label) compiles the optimized producer binary (`target=editor optimize=speed_trace dev_build=no tests=yes`, ADR D-10) into its own object cache `/opt/actions-runner/godotgs-scons-cache-opt` (`cache_limit=15`) and hands it over as a commit-pinned artifact. `prime-world-cache` (dispatch `mode=prime_world_cache`, pinned to `[gpu, rtx3080]` because the cache lives on that disk, 240 min) runs `tests/runtime/flythrough/dispatch_lane.py prime-cache` under the cache's exclusive `flock`: sweep orphan keys, clear `quarantine/`, delete the old key delete-first, refuse `DID NOT RUN: disk` below the world budget + the 25 GiB margin, generate (BV-05), `fdatasync` + `POSIX_FADV_DONTNEED` every world file (D-14 item 1), write `.complete` last. `flythrough` (pinned to `[gpu, rtx3080]`, 150 min) runs the GPU preflights, then `dispatch_lane.py`: `df` preflight (disk probe + margin; the cached worlds already hold their bytes), O_DIRECT `dd` read/re-read with the D-14 `host_cache` label, `vulkaninfo` limits, `build_info`, `cache-check` (`NOT_RUN: cache absent` / `cache_stale` when the generator sources changed since the prime; every digest verified against the world's manifest, a mismatch moves the key to `quarantine/` and is INVALID; then fadvise again), and the probe on the cached Tier A tree, which first requires `mincore` residency <= 1 % (else INVALID `cache_warm`, probe not started) and records what the first repetition read from the disk: the gate verdict's V10h entry judges both. Then `dispatch_lane.py controls` runs the ADR 8.5 forcing controls on the same tree (`tests/runtime/flythrough/flythrough_controls.py`: H-dark, H-starve, H-coarse, H-settings, H-warm), each asserting its exact `(gate, verdict, reason)` tuple through the verdict module; a differing tuple, a forcing that was not active or a harness failure makes the lane INVALID. They run after the cold probe because a control warms the tree's pages. The contention postflight's outcome and every step record become one lane verdict (VOID > FAIL > INVALID > NOT_RUN > PASS, missing record = NOT_RUN), the liveness `verdict` the watchdog reads. The gate verdict (`flythrough_verdict.py`) is folded into it: the summarize step exits with the section 9.1 code of the worse of the two, so a gate verdict of FAIL, INVALID or NOT_RUN fails the job even when every step was OK. The gate's `enforced_verdict` (hard entries only, NOT_RUN until BV-14) is reported unchanged. The uploads still run (`if: always()`); uploads `beyond-vram-flythrough-<tier>-<run_id>-<attempt>` (without the screenshots), `beyond-vram-screenshots-<tier>-<run_id>-<attempt>` (the probe's viewport PNG at every checkpoint, main run and controls) and `bvw-verdict-<run_id>-<attempt>` (`verdict.json`). Cache layout: `/opt/actions-runner/godotgs-world-cache/{CACHE_FORMAT,.lock,<world_id>/<gen_sha12>/,quarantine/}`. `codec-probe` (GPU-labelled RTX 3080 runner for its read-only scan mount, BV-C2, `mode=real_scan` only) runs the same binary's GSQ codec probe (`tests/runtime/flythrough/run_codec_probe.py`) and uploads `gsq-codec-probe-<run_id>-<attempt>`; report-only. `liveness-watchdog` (GitHub-hosted, `actions: read` on this job only; Monday schedule or dispatch with `mode=watchdog`) runs `tests/runtime/flythrough/lane_watchdog.py`: before M2 it fails unless a scheduled run in the last 9 days ended PASS, FAIL or INVALID, or is an HLOD run whose verdict record says `measured: true` (every step OK, route proven); VOID, any other NOT_RUN and a missing verdict do not count and on any run queued > 20 h; mode `m2` (BV-14) adds PASS within 9 days, two consecutive VOIDs and cancelled or replaced runs. Dispatch `mode=auto_tree` runs only the build and `prime-auto-tree` (RTX 3080, 240 min): scratch T0 plain-GSQ to V4 build, measured Tier A RAM/disk admission, two Tier A builds with repeat identity and oracle evidence, then verification of both cache keys. It requires a fresh `A-plain_v3_gsq` key and never re-primes it. Only JSON/log reports are uploaded. Dispatch `mode=real_scan` runs only the build, `real-scan-identity` (60-minute identity step) and codec probe on the GPU runner. It reads `$GS_TESTDATA/3dgs-szenen/bicycle-30k.ply` by default; scratch payloads stay under `$RUNNER_TEMP` and artifacts allow only JSON/MD/log reports. Concurrency group `bvw-<event>-hlod` / `bvw-<event>-prime` / `bvw-<event>-auto-tree` / `bvw-<event>-real-scan` / `bvw-<event>-shared-layers-t0` / `bvw-<event>-watchdog`, never cancelled, so the watchdog can never replace the queued run it reports on. |

Dispatch `mode=shared_layers_t0` adds a **report-only diagnostic** of the HLOD route, with
`shared_layers_control=none|corrupt|saturate|skip_compare` (default `none`, ignored
by other modes). The hosted `baseline-qa-gate`, `build-linux-editor`
and `shared-layers-t0` run in this mode. The single 3080 GPU job verifies the
candidate binary's provenance, build run and measured
digest, then prepares one synthetic 4,194,304-splat, 512 x 512 m T0 plain-GSQ
world and its V4 tree through D2's `auto-tree-t0` path. It runs the HLOD
route against the retained
tree, with settings read back from the process, cold preparation,
traces, route telemetry and synthetic screenshots. Moving-frame screenshots use
a cadence of every 400 frames to reduce GPU runner time; every checkpoint still
captures independently, and the main lane moving-capture default stays 0.
Every checkpoint retains its settle receipt, count source frame, pose first
frame, render frame, and separate `evidence_verdict`/`evidence_reasons`; process
`ok` only records plan completion. Admissible evidence requires `settled=true`
and `0 <= pose_first_frame <= rendered_splat_count_source_frame <= render_frame_counter`.
An invalid checkpoint is `checkpoint_unsettled` and the report is
UNUSABLE (exit 2).
Deadline misses remain visible as `checkpoint_settle_deadline_missed`, with
diagnostic captures retained. The JSON/markdown report exposes these receipts,
and `--require-report` revalidates checkpoint evidence before accepting a report.

The HLOD route bypasses the renderer's `sort/static_cache_enabled` cache and records
`applicable=false`, retaining the observed enabled state even when it is unknown.
Missing required observations
remain not-measured and make evidence UNUSABLE; a missing arm is NOT_RUN.
`compare_shared_layers_t0.py` writes `comparison.json` and `comparison.md`; an
independent `always()` final step binds the report to this run id and requested
control. Ordinary runs require VALID, meaning usable diagnostic evidence, never
a Tier A pass. `corrupt` and `saturate` succeed only when their attributable
`payload_failure` or `queue_saturation` is observed on arm `control`, the report's
`control_verdict` is DETECTED, and all non-control arms are otherwise usable.

`shared_layers_variant=pressure` (#1471, default `unconstrained`) exists because the
unconstrained T0 keeps the whole HLOD tree resident (5,134 of 5,136 pages, no
budget-bound frame), so its eviction, budget-bound and teleport-convergence checks
cannot fail there. The variant changes two existing settings and adds
no renderer knob: `rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb`,
computed from the prepared tree's V4 node directory so the streamed atlas holds
20-25 % of the tree's pages, and the node's `max_splat_count` at 250,000. The
comparison then requires process observations on the HLOD arm, each with its own
reason: native atlas capacity inside the band (`pressure_atlas_cap_unobserved`,
`pressure_atlas_cap_out_of_band`), `hlod_stream_evicted_total > 0`
(`pressure_evictions_unmeasured`, `pressure_no_evictions`),
`hlod_budget_bound_frames > 0` (`pressure_budget_bound_unmeasured`,
`pressure_no_budget_bound_frames`), every teleport settled with frames and time
and at least one teleport settle window that read, decoded or uploaded something
(`pressure_teleport_not_converged`, `pressure_teleport_settle_unmeasured`,
`pressure_teleport_settle_trivial`), and measured bound-violation and read/decode
failure counters. The settings must be requested and read back (`pressure_not_applied`).
All ordinary checks still apply unchanged, so a nonresident drawn node, a stale
publication, a read or decode failure or a bound violation stays fatal. `--variant` binds orchestration, comparison
and the final verdict: an unconstrained VALID report never satisfies a pressure
dispatch (`variant_mismatch`). The artifact is `shared-layers-t0-pressure-none-<run_id>-<attempt>`.
A red pressure run is a finding about the route under pressure, not a harness fault.
NOT_DETECTED, a crashed or missing control arm, and a report for another control
or run fail; a NOT_RUN receipt keeps exit 3. `skip_compare` must stay red: it omits
comparison and exercises the final step's missing-report check. No threshold or
gate changes.
Artifacts allow only JSON/Markdown/log reports and PNGs under the dedicated
synthetic output directory; payloads and binaries stay out. This mode has its own
`bvw-<event>-shared-layers-t0` concurrency group and never runs the real-scan jobs.
The output and contention directories include the run id and attempt. Contention
postflight writes its native JSON before comparison; comparison requires that
record to be CLEAN, so a contended or unobserved run cannot produce VALID.
Candidate content identity compares decoded chunk pages exactly with their GSQ
directory digests and decoded HLOD nodes with the independent prepare/W13 node
reference. Exact cross-route identity is NOT_COMPARABLE: the tree
re-encodes node-relative leaves, so its decoded values can differ from the source
chunk pages.

The comparison used to run a third and a fourth arm: one V4 tree on an immutable
pre-D3 binary and on the candidate. They are retired (#1461). Since #1528 the tree is
written in Gaussian layout 2, which that binary refuses (`v4_gaussian_layout_mismatch`),
so the arm could not pass any more. Three of its checks moved to the remaining arms, with
the same strictness; a missing value is UNUSABLE:

- `checkpoint_coverage` (chunk and HLOD): every planned checkpoint is drawn in the cold and
  in the repeat pass.
- `atlas_capacity` (HLOD): the resident pages are measured and fit the page capacity.
- `world_mismatch` (HLOD): the loaded world has the prepared splat count and SH degree, and
  is served by the paged HLOD stream.

Two things are no longer covered: the comparison against an older engine, and a second
independent HLOD process on the same tree. The two passes in one process still have their
content checked, but not across a process change. Two report-only tables went too: residency per pass and
the drawn-node difference between the passes; their raw data stays in each arm's `arm.json`.

## Required Checks

`agentic-pr-gate` (the job name in `agentic_pr_gate.yml`, shown in the PR checks UI
as `Agentic PR Gate / agentic-pr-gate`) and `docs-build` (the job name in
`docs_pages.yml`, shown as `Docs Pages (Versioned) / docs-build`) are the two
required status checks on `master`. Live protection, read back with
`gh api repos/klausi3D/godotGS/branches/master/protection` on 2026-10-08:
`contexts: ["agentic-pr-gate", "docs-build"]`, `strict: false`, `enforce_admins: true`,
`required_conversation_resolution: true`, `required_approving_review_count: 0`, force
pushes and branch deletion blocked, no rulesets. See
`docs/governance/github-settings.md` for the full table. An earlier revision of this
section described the check as merely *intended* for branch protection; it was
already live (`GS-AUDIT-DOC-003`). `docs-build` is the second required context
(first observed 2026-10-08) and was built for it: no path filter on `pull_request` and no
job-level `if:`, so it always reports a terminal status.

Because `enforce_admins` is `true` and both contexts are required, a broken edit to
`agentic_pr_gate.yml` blocks every merge in the repository, including its own fix,
and a red `docs-build` blocks a merge exactly as a red `agentic-pr-gate` does, admins
included. Every other lane — GPU, runtime, visual, release — is advisory at the merge
boundary.

It runs only on GitHub-hosted runners, so external fork PRs always receive a status
without touching the self-hosted lanes. It runs:

- `python tests/ci/test_validate_automation.py -v` followed by
  `python tests/ci/validate_automation.py --contracts-only` after installing the
  version-and-hash-pinned PyYAML dependency; the validator derives and parses
  every `*.yml` and `*.yaml` workflow, and fails closed if the parser or corpus
  is absent, or if a document lacks a typed, non-empty top-level trigger or
  `jobs` mapping
- `python scripts/agentic/validate_repo_contract.py --strict-hierarchy` (the
  `--strict-hierarchy` flag also requires the AGENTS.md hierarchy and
  `docs/governance/*`; without it those could all be deleted with the gate green)
- the `scripts/agentic` contract validators as a **self-test against the shipped
  templates** — fixtures, not this PR (see the limit below)
- `python scripts/agentic/classify_change.py --base-ref <PR base> --format json
  --github-step-summary` — derives the risk class from the PR's own diff on both
  `pull_request` and `merge_group`, and fails the check when the base cannot be
  resolved
- `python -m unittest discover -s tests/agentic`
- `python scripts/docs/check_links.py docs README.md BUILDING.md CONTRIBUTING.md AGENTS.md CLAUDE.md`
- `python tests/ci/check_doc_snippets.py` — GDScript examples, `Class.member` prose
  references and API-page method tables in `docs/` against the module's ClassDB
  bindings; no path filter, so a binding rename fails the PR that makes it
  (`docs/architecture/` and ADRs only warn)
- `python tests/ci/run_module_tests.py --guard-only --guard-self-tests auto` (GPU-free;
  the StringName guard self-skips when no Godot binary is present). This is the only
  per-PR run of the guard phase. `auto` skips the path-gated guard self-tests
  (`PATH_GATED_GUARD_SELF_TESTS` in `run_module_tests.py`) when the PR's diff touches
  none of `GUARD_SELF_TEST_TRIGGER_PREFIXES` (or a root-level file); every check
  against the tree still runs, every skip is printed, an unresolvable base runs them
  all, and the nightly runs all of them

The link check covers the full docs tree plus the root governance docs (only paths
present in the tree are passed, so it is robust on partial trees and is the full-docs
check on `master`).

**Limit of what this gate enforces.** The risk class is enforced *from the diff*: an
unresolvable base fails the check, and an empty changed-path set falls back to
`classification.default_unclassified` (R3) rather than R0. The class's
`evidence_requirements` and `deterministic_checks` are **published** to the job
summary for the merging human, not verified. Per-PR **scope** (`owned_paths` /
`forbidden_paths`) and evidence contracts are **not consumed by CI at all**, because
the repository has no per-PR contract source — `check_pr_contract.py` only ever sees
`.agentic/templates/task.json`. Wiring a contract source is the Phase-2
contract-source ADR.

## Manual Dispatch Inputs

| Workflow | Input | Options |
| --- | --- | --- |
| `baseline_qa.yml` | `debug_mode` | `true`, `false` |
| `baseline_qa.yml` | `baseline_mode` | `compare`, `update` |
| `beyond_vram_flythrough.yml` | `mode` | `flythrough_hlod` (default; read-only Tier A HLOD run, what the weekly schedule runs), `prime_world_cache` (generate the plain worlds that `auto_tree` reads; job `prime-world-cache`), `auto_tree` (build and prime `A-v4_gsq_auto` only), `real_scan` (build, D2 identity and BV-C2 codec probe only), `shared_layers_t0` (one build and one synthetic HLOD GPU diagnostic), or `watchdog` (only the liveness watchdog) |
| `beyond_vram_flythrough.yml` | `shared_layers_control` | `none` (default), `corrupt`, `saturate`, or `skip_compare`; used only in `mode=shared_layers_t0`. Corrupt/saturate pass only with DETECTED and usable non-control arms; missing evidence fails. `skip_compare` must be red. Saturation holds actual ready HLOD uploads through the tests-only hook and requires native hold/queue evidence. |
| `beyond_vram_flythrough.yml` | `shared_layers_variant` | `unconstrained` (default, the unchanged run) or `pressure` (#1471); used only in `mode=shared_layers_t0`, with `shared_layers_control=none`. Pressure caps the HLOD atlas to 20-25 % of the tree's pages and the drawn budget to 250k on every arm, and is UNUSABLE with a named reason without observed evictions, budget-bound frames and a teleport settle that streamed. |
| `beyond_vram_flythrough.yml` | `tier` | `mode=prime_world_cache` only: `T0` (default, 4.19M splats) or `A` (201M splats; also `T0`) |
| `beyond_vram_flythrough.yml` | `disk_probe_gib` | integer string `1`-`64` (default `8`), size of the O_DIRECT disk-probe file |
| `beyond_vram_flythrough.yml` | `route_vram_budget_mb` | `mode=flythrough_hlod` only: integer string (default `0`, the limit of the card). Another value sets `rendering/gaussian_splatting/hlod/route_vram_budget_mb` for the flight and its controls. The renderer's own limit is read back in every drawn frame: another limit is FAIL, a missing one or one that the card has anyway is INVALID (`hlod.diagnostics.route_budget` in `probe/summary.json`, #2051) |
| `beyond_vram_flythrough.yml` | `scan_dir` | explicit runner scan directory for the codec probe and D2 identity. Empty defaults to `$GS_TESTDATA/3dgs-szenen` for `real_scan` and the codec probe; if `GS_TESTDATA` is unset, the codec probe retains its `$GS_REAL_SCAN_DIR` fallback. Identity reads `bicycle-30k.ply`, keeps every seventh vertex (875,994 splats for the 6,131,954-vertex scan), and records missing data as `NOT_RUN` (exit 3). Codec absence is `MISSING`. |
| `beyond_vram_flythrough.yml` | `watchdog_include_dispatch` | boolean (default `false`), `mode=watchdog` only: also count `workflow_dispatch` runs, not only scheduled ones |
| `gs_game_1.yml` | `route_vram_budget_mb` | the same budget for every arm of GS-GAME-1 (default `0`); the report names the limit that the renderer used |
| `baseline_qa.yml` | `run_gpu_lane` | `true`, `false` (run the production evidence collector on a dispatch) |
| `baseline_qa.yml` | `enforce_gpu_readiness` | `true` (default), `false` (manual diagnostic run only; pull_request, merge_group and schedule always enforce, #1164). Enforced: `897_907_ready`, `900_ready`, `815_ready`; `943_ready`, `871_ready`, `902_ready` are reported, not enforced, until #1241 (maintainer decision 2026-10-13; the report-only set may only shrink) |
| `baseline_qa.yml` | `runtime_loops` | integer string |
| `gaussian_production_gates.yml` | `run_openworld_proof_dev` | `true`, `false` |
| `gaussian_production_gates.yml` | `run_openworld_proof_weekly` | `true`, `false` |
| `release_builds.yml` | `publish_channel` | `none`, `nightly`, `stable` |
| `release_builds.yml` | `release_tag` | string (`vX.Y.Z` when `publish_channel=stable`) |
| `release_builds.yml` | `release_name` | optional string |
| `release_builds.yml` | `keep_nightlies` | integer string |
| `cpu_batch.yml` | `ref` | branch name or full 40-hex SHA that a branch of this repository reaches (refused otherwise, before the self-hosted job) |
| `cpu_batch.yml` | `job` | `build`, `module-tests`, `ooc-bake` (choice; re-checked by `tests/ci/cpu_batch.py`) |
| `cpu_batch.yml` | `job_file` | `ooc-bake` only: repository-relative job JSON for `tests/runtime/realscan/realscan_world.py` |
| `gpu_single.yml` | `ref`, `base`, `kind`, `name`, `minutes` | see [One GPU test on a branch](#one-gpu-test-on-a-branch) |

`mode=flythrough_hlod` reuses the GPU fly-through job at fixed Tier A and the existing
settings/timeouts. It requires complete current plain GSQ and derived auto-tree keys,
verified and bound to this run attempt. It never primes, deletes keys, builds a tree
or runs the codec probe; tier and encoding inputs do not select its workload. Both shared cache locks span
revalidation, cold preflight and rendering. The run is judged by the entries of
`flythrough_thresholds.json` with arm `both` or `hlod`; entries that have no counterpart on
this route are listed in its `retired_entries` with their replacement. All entries are
report-only, but the lane verdict still shows a violated one as FAIL or INVALID, and a missing
signal is never a PASS. The weekly schedule runs this mode. It needs the primed auto tree:
after a change of `TREE_SOURCES` in `world_cache.py` it is NOT_RUN `cache_stale` until
`mode=auto_tree` has run. Five forcing controls follow the cold probe on the
same tree (ADR 8.5): the route draws nothing, detail stays missing, nothing is evicted, a setting changes,
the tree is warm. Each must turn its entry red, or the run is INVALID.

Every `flythrough_hlod` run also writes `open_world_proof.json`, the release gate's `open_world_proof` artifact.

The same flight with the splat budget of an 8 GB card (60 % of 8 GiB):

```bash
gh workflow run beyond_vram_flythrough.yml --ref <branch> -f mode=flythrough_hlod -f route_vram_budget_mb=4915
```

`mode=real_scan` needs no cached worlds. Dispatch it on the branch under review:

```bash
gh workflow run beyond_vram_flythrough.yml --ref optd-1427-real-scan -f mode=real_scan
```

The identity step has a 60-minute bound; its 90-minute job also allows the GPU
contention preflight (up to 15 minutes), binary transfer and report upload. The
codec probe keeps its 30-minute step bound; its job grows from 45 to 60 minutes
to allow the GPU-pool preflights now required by its data-bearing runner labels.
Both jobs upload only `*.json`, `*.md` and `*.log` under their scratch report
roots. Scan data and the generated subset/world payloads are never artifacts.

`mode=auto_tree` requires the existing `A-plain_v3_gsq` key to be complete and
fresh. It ignores `tier` and `encoding`;
it never runs the fly-through, codec probe or watchdog. T0 runs first, stays in
scratch and preserves the existing T0 cache, bounded by its own smaller job
limits. The following Tier A admission records and prints `MemAvailable`,
`MemTotal`, `SwapTotal`, `SwapFree` and `df` capacity; missing memory/swap fields
are null with an explicit absence reason. Admission refuses below 20 GiB
available RAM or `2 × 10.2 GB + 12 GiB` free disk. Missing required memory
information is `NOT_RUN`; swap is diagnostic and does not increase the RAM budget.
A refused preflight makes the job fail and skips Tier A prime and cache-check,
with Tier A `NOT_RUN` reports explaining the refusal. T0 evidence is preserved,
and report upload runs with `if: always()` even after a refusal. Tier A writes
`A-v4_gsq_auto/<gen_sha12>-<tree_sha12>`, checks two builds' file SHA-256 and
`content_generation`, verifies V4 records and runs the eight-pose oracle with its
leaves-only control. The budget remains 1,000,000 with `budget_frozen=false`.
The 240-minute job allows a 30-minute T0 step and a 200-minute Tier A step for
two 90-minute build deadlines plus verification. The artifact includes only
`bvw-auto-tree-out/**/*.json` and `**/*.log`, including contention reports;
world files remain on the runner. A stale or absent plain key requires a
separate plain-cache prime; this mode never silently rebuilds it.
Tier A uses 16 workers (within the design's 12–24 range), with RAM admission
capped at 20 GiB; scratch and output limits are 12 GiB each. T0 uses four workers,
16 GiB RAM, 2 GiB scratch/output limits and a 20-minute build deadline. Producer
scratch stays on the output filesystem. T0 does not require Tier A's capacity
admission. The T0 RAM limit covers the current tiled reservation (10.431 GiB
before variable source/sidecar overhead) with margin. Tier A limits remain
unchanged: preflight/prime records include a diagnostic formula estimate,
not a new gate. Current permanent tiled admission alone is 362.456 GiB;
a full 16-worker batch subtotal is 393.451 GiB before variable overhead.
The later retained SH3 payload alone is 64.406–72.721 GiB for the design's
36M–67M interiors. These are reservation calculations, not measured RSS;
the builder's own refusal remains authoritative. Failure reports preserve
`builder_raw` (including reservation, page/tile counters and reason text),
`producer_reason`, and builder wall time when supplied.
Reports include both build identities, wall time, measured RSS,
per-level eps, W13 node counts, V4 verification, oracle cuts and the leaves-only
control. Unmeasured scratch peaks carry an explicit absence reason. Real-scan
identity runs a tests-only doctest by exact name on the same binary, comparing
the tiled build with an in-core bake of the same decoded subset. The report
records per-node stored and canonical decoded digests, the first divergent node
and field, and an input-perturbation negative control. Missing data is `NOT_RUN`
(exit 3); missing reports or a doctest that ran no case or assertions cannot pass.

D3-6 synthetic T0 and its three negative controls (dispatch once each):

```bash
gh workflow run beyond_vram_flythrough.yml --ref <branch> -f mode=shared_layers_t0 -f shared_layers_control=none
gh workflow run beyond_vram_flythrough.yml --ref <branch> -f mode=shared_layers_t0 -f shared_layers_control=corrupt
gh workflow run beyond_vram_flythrough.yml --ref <branch> -f mode=shared_layers_t0 -f shared_layers_control=saturate
gh workflow run beyond_vram_flythrough.yml --ref <branch> -f mode=shared_layers_t0 -f shared_layers_control=skip_compare
```

This mode always prepares the fixed 4,194,304-splat, 512 × 512 m GSQ T0;
`tier`, Tier A `encoding`, scan inputs and existing gate controls do not select
its content or policy. One GPU job runs the cold-prepared HLOD process, then the selected
control. Corruption flips stored bytes in a copy of every V4 node payload.
Contention postflight precedes comparison; finalization independently requires
the current run/control's report and rechecks its bound experiment/artifacts.

Route-labelled native exports include actual queue occupancy, high-water marks,
existing bounds, stale-generation publications and digest-verification failures.
An owner without an independent byte/job bound declares that fact with an explicit
reason; no bound is invented from worker concurrency. HLOD settings are sampled
from the process every trace row.
The measured arm uses the shipped capacity settings. Admission waits, busy
refusals and queue occupancy are backpressure observations, not by themselves a
failure. Existing cold/stop/teleport settle windows record native read, decode and
upload progress; outstanding demand with no forward progress across a full
existing deadline is unusable evidence. No new time threshold is introduced.
`saturate` runs an additional HLOD probe, holds real ready uploads through the
tests-only hook, waits for native upload-hold/ready-byte evidence, and releases
the hold. That observation makes comparison **UNUSABLE**. Failure to observe it
before the deadline also fails the control. `skip_compare` omits comparison and
the final verdict fails on the missing report. No diagnostic result is a Tier A
pass. Physical proof still requires the runner dispatches and their artifacts.

Metrics retain native CPU-stage scopes and cold/repeat labels. Unknown values
have explicit not-measured reasons. #1441 is not closed: frame intervals and
coherent GPU timings are captured when present, and a positive observed device
ledger is retained, but the renderer's zero VRAM placeholder is never measured
VRAM. External VRAM, unique uploads, staging allowance and route-common decoded
bytes remain not measured. Artifacts contain only dedicated synthetic
JSON/Markdown/log reports and viewport PNGs; payloads stay in scratch.

### One GPU test on a branch

```bash
# A C++ test, red before and green after the fix:
gh workflow run gpu_single.yml -f ref=my-branch -f base=<full SHA> -f kind=gpu-test -f name='*[HazardRepro]*'
# Pictures before and after, with a script that only my-branch has:
gh workflow run gpu_single.yml -f ref=my-branch -f base=master -f kind=script -f name=tests/runtime/my_pictures.gd -f minutes=5
```

`kind=runtime-scenario` takes the name of a scenario of `runtime_scenarios.json`. `minutes` (1 to 30, default 10) is the
limit for each commit. For a scenario or a script both binaries run the files of `ref`; C++ tests are in the binary,
so `base` must already contain them. A script runs in the empty project `hlod_main_view_project` with 60 fixed frames per
second, writes its pictures and JSON to the folder in `GODOTGS_OUTPUT_DIR` and ends with `quit(0)`. The window of that
project has 64 x 64 pixels: draw a few frames first and then set `root.size`, or take the picture from a `SubViewport`.
A size that is set in `_initialize()` before the first frame has no effect.

Each commit is PASS, FAIL, TIMEOUT or NOT_RUN (nothing matched, asserted or written). The run is green if `ref` is PASS and
`base` is PASS or FAIL; the summary says "base red, ref green" or "no red proof". It is also red, and void, if other load
was on the GPU (postflight). A PASS of a script says only that it ended without an error and wrote files:
look at the pictures. The binary has no `DEV_ENABLED`. The variables that name the private scans are empty; a script
must not open `/srv/gs-testdaten` by path either.

## Renderer Release Gate Contract

The renderer/public-alpha evidence policy is maintained in
`docs/reference/renderer_release_gate_manifest.json` and validated with:

```bash
python tests/ci/check_renderer_release_gates.py --mode contract
```

The same contract check is part of `tests/ci/run_module_tests.py --guard-only`,
which is what the required `agentic-pr-gate` runs on every PR (and `baseline_qa.yml`
`cpu-tests` runs nightly). The contract check
is deterministic and GPU-free. Public-alpha candidate mode
requires the evidence bundle, a public-alpha channel/tag selector, and a
separate operator-supplied issue-label snapshot through `--issues-json` so P0,
P1, and release-blocker rows cannot be replaced by a snapshot embedded in the
bundle. The gate proves separate filesystem identity only; it does not
machine-enforce the snapshot's GitHub provenance, completeness, capture time, or
freshness. Live acquisition and those stronger guarantees remain owned by
issue #360. The workflow-policy portion of the checker validates required
workflow files and job markers only;
the stronger no-downgrade workflow rules remain documented review policy until
the checker grows a real GitHub Actions behavior parser.

External checks are not automatically renderer release blockers. The only
required contexts are `agentic-pr-gate` and `docs-build` (live state observed
2026-10-08, see [Required Checks](#required-checks) above). The external
status-check policy lives in `external_status_check_policy` in
`docs/reference/renderer_release_gate_manifest.json` and is explained in
`docs/reference/renderer-release-gates.md`; update the manifest before treating
any other external result as part of public-alpha signoff.

### Fast-math finiteness guard (`finite_math_guard`)

`release_builds.yml` carries a `finite_math_guard` job (issue #590). The shipping
configuration (`target=template_release`, which resolves `optimize=auto ->
speed`) compiles the module with GCC/Clang `-ffast-math`, under which the
compiler is free to fold away NaN/Inf checks. No other lane builds
`optimize=speed`, so a regression that re-disables the import and GPU-payload
finiteness guards would otherwise ship silently.

The job builds the module with `optimize=speed` on GCC and runs the
`GaussianData` finiteness doctest against that binary, asserting both that the
doctest passed **and** that the filter actually matched a case (doctest exits 0
on zero matches).

`publish_release` lists the job under `needs:` **and** asserts
`needs.finite_math_guard.result == 'success'` in its `if:`. The explicit result
assertion is required: `publish_release` uses `always()`, so a `needs:` entry
alone would not block anything and a failing guard could sit next to a published
release. The gate applies to every publishing channel, nightly included, because
every channel ships the same module code.

`release_candidate_gate` (below) also lists `finite_math_guard` under `needs:`
and asserts `needs.finite_math_guard.result == 'success'` in its own `if:`. That
puts the finiteness guard *inside* the publication dependency graph rather than
beside it: a failed guard skips the candidate gate, which in turn fails
`publish_release`'s `needs.release_candidate_gate.result == 'success'` check.
`release_candidate_gate` runs under `always()` too, so the same rule applies —
the `needs:` entry alone would block nothing without the explicit assertion.

### Stable-tag publish gate (`release_candidate_gate`)

A `v*` tag push (and a manual stable dispatch) resolves to `channel=stable,
publish=true` in `release_builds.yml`. The `release_candidate_gate` job gates
that publish path (issue #593):

- it fails the stable/candidate path unless **both** `build_linux` and
  `build_windows` succeeded (no Linux-only stable release);
- it runs `check_renderer_release_gates.py --mode candidate` against a
  public-alpha evidence bundle and a separate issue snapshot, and **fails closed**
  when either file is absent, so a tag cannot publish without passing candidate
  validation;
- `publish_release` hard-depends on the gate and sets
  `fail_on_unmatched_files: true` for the stable channel;
- it binds the evidence to reality: `--expected-commit ${{ github.sha }}` (the
  bundle must be for the commit being published) and `--artifact-sha
  <group>=<sha256>` for each archive built in this run (the bundle must record
  the digests of the bytes actually being shipped);
- it writes a `release-attestation.json` over the payload it validated, and
  `publish_release` re-hashes what it downloaded and refuses to publish unless
  every file and the commit match (`tests/ci/release_attestation.py`). A stale
  bundle, a rebuilt artifact, an injected file, or a missing attestation all
  fail the publish closed.

Nightly prereleases are a pass-through (the gate does not run candidate
validation for them) and keep the Linux-only / relaxed-unmatched behavior so a
Windows runner outage cannot stall the nightly cadence.

**Scoped gap:** no CI lane yet produces the candidate evidence bundle (issue
#360), so the gate currently fails closed on every real `v*` tag. A maintainer
cutting a candidate must place both files in the runner workspace and point the
`RELEASE_CANDIDATE_EVIDENCE` and `RELEASE_CANDIDATE_ISSUES` repo/environment
variables at different files. See `docs/reference/renderer-release-gates.md` for
details.

## Runner Trust Boundary (fork PRs)

The self-hosted runners are persistent and must never execute
untrusted code from a **fork pull request**. The self-hosted jobs carry a fork guard
so fork PRs are skipped on those runners, while same-repo (maintainer) PRs, `push`,
and `workflow_dispatch` still run:

```yaml
if: ${{ github.event_name != 'pull_request' || github.event.pull_request.head.repo.full_name == github.repository }}
```

- `baseline_qa.yml` — `gpu-tests` (form above, ANDed with "`changes` found a change this job executes, and the PR is not a draft"). `changes` and `cpu-tests` are GitHub-hosted and run for fork PRs too.
- `gaussian_production_gates.yml` — `build-linux-editor` (form above, ANDed with "schedule, or a dispatch asking for an openworld surface"), and `openworld-proof-evidence`, which carries a *narrower* guard: `if: github.event_name == 'schedule' || (github.event_name == 'workflow_dispatch' && ...)`, so it never runs on a pull request at all, fork or same-repo. The workflow has no `pull_request` trigger since the CI diet; the guard is kept fail-closed.
- `beyond_vram_flythrough.yml` — `build-linux-editor`, `shared-layers-t0`, `prime-world-cache`, `prime-auto-tree`, `flythrough`, `real-scan-identity`, `codec-probe` (form above). `schedule` and `workflow_dispatch` only, so the guard is trivially satisfied; it is carried explicitly to keep the self-hosted jobs fail-closed if a `pull_request` trigger is ever added. `shared-layers-t0` additionally requires dispatch `mode=shared_layers_t0` and has explicit `contents: read` job permissions. The build requires a successful GitHub-hosted `baseline-qa-gate`; every self-hosted job depends on that build. Dispatches wait for green Baseline QA on their SHA, or run ungated with an explicit absent notice after five minutes without a run. The weekly schedule proceeds with a not-applicable summary. GitHub-hosted `liveness-watchdog` has no dependency on this gate.
- `cpu_batch.yml` — `cpu-batch` (form above). `workflow_dispatch` only, so the guard is trivially satisfied. The trust boundary is write access to this repository: only a user who can dispatch can start it, and anyone who can push a branch can make that branch's code run on the persistent CPU runner. The hosted `resolve` job only narrows this to code of this repository (it refuses `refs/pull/*` and any commit no branch reaches, such as a fork-only commit); it is not itself the boundary. Recorded in `docs/governance/recorded-relaxations.md`.
- `gpu_single.yml` — `build` and `gpu-single` (form above). `workflow_dispatch` only. As with `cpu_batch.yml`, the boundary is write access: whoever can push a branch and dispatch decides what runs, here also on the GPU runner. Recorded in `docs/governance/recorded-relaxations.md`.
- `gaussian_shader_validation.yml` — `shader-validation` (form above).
- `runner_maintenance.yml` — `old-test-worlds` (form above). `workflow_dispatch` only, so the guard is trivially satisfied.
- `release_ci_runtime.yml` — `build-linux-editor`, `runtime-release-ci` (form above). This workflow has no `pull_request` trigger (schedule + `workflow_dispatch` only), so the guard is trivially satisfied; it is carried explicitly to keep the self-hosted job fail-closed if a `pull_request` trigger is ever added.
- `gs_game_1.yml` — `build-linux-editor` and `gs-game-1-gpu` carry the standard fork guard. Dispatch only; every skipped dependency makes the always-running hosted `report` job fail. The GPU job has the layer opt-outs, environment/contention preflight and contention postflight. The optimized `tests=yes` producer uses the same pinned binary handoff as beyond-VRAM.
- `gs_room_1.yml` — `build-linux-editor` and `gs-room-1-gpu` (form above). `schedule` and `workflow_dispatch` only, so the guard is trivially satisfied; it is kept so that the jobs stay fail-closed if a `pull_request` trigger is ever added. The hosted `gs-room-1` job has `issues: read` to look up the issues of the known failures.
- `gs_combined_1.yml` — `build-linux-editor` and `gs-combined-1-gpu` (form above), on `pull_request`, schedule and `workflow_dispatch` (no push trigger); fork PRs and draft PRs skip it; `ready_for_review` and later pushes to non-draft PRs run it. Its status job `gs-combined-1` runs on GitHub-hosted `ubuntu-latest`, `needs:` both and has `if: ${{ always() }}` as its only job-level condition, so it always reports: a skipped GPU job fails the status with `gs_combined_not_run_draft` (`NOT_RUN`, draft PR), `gs_combined_not_run_no_binary` (`NOT_RUN`, the build did not deliver) or `gs_combined_requires_trusted_branch` (fork PR), and a cancelled or failed one fails it too. `tests/ci/test_release_builds_runner_trust.py` (`GsCombinedGateShapeTests`) enforces the guard, the status job's runner, its `needs:`, its condition and its fail-closed step, with a mutation per property.
- `release_builds.yml` — self-hosted jobs `export_smoke_linux` (strict), `export_smoke_windows` (strict). The tag after each job is the guard form it actually carries, and `tests/ci/test_release_builds_runner_trust.py` compares it against the workflow **per job**, so this line cannot go on claiming a form a job has stopped using. **strict** = `if: github.event_name != 'pull_request'`, which skips **all** pull requests (fork *and* same-repo); **standard** = the repository-standard fork guard in the code block above, under which trusted same-repo PRs still run. `export_smoke_linux` is the blocking export smoke of the release gates: it exports the test project against the Linux release template built by the same run and then *launches* the exported binary on the RTX 3080 (real Xorg at `DISPLAY=:0`), and `export_smoke_probe.gd` requires a live RenderingDevice and a real window read-back. `export_smoke_windows` is the Windows counterpart and needs Windows *and* a GPU, which neither a GitHub-hosted Windows runner (no GPU) nor the Linux runner (cannot run a Windows exe) provides; it routes to `[self-hosted, Windows, X64, gpu, d3d12]` and is **skipped unless the repository variable `GODOTGS_WINDOWS_GPU_RUNNER` is `true`** (set it once such a runner is registered; without it the job would queue for about 24 h and hold later release runs behind it). It is deliberately outside every `needs:` list and every publication `if:`, so it blocks nothing either way. Its contract (same script, `--target windows`, same negative control) is kept intact rather than deleted. `build_windows` and `build_windows_export_template` run on GitHub-hosted `windows-latest`, so they are outside this trust boundary (they still skip every pull request, as a cost decision). **The consequence is stated plainly:** the Windows editor zip and the Windows export template zip still ship, but no lane executes the Windows exe; only the Linux template is executed before publication. The `export_smoke_windows` guard is the strict form with the repository variable ANDed in front (`vars.GODOTGS_WINDOWS_GPU_RUNNER == 'true' && github.event_name != 'pull_request'`); a conjunction can only narrow what the strict form admits. The deviation from the standard guard is *narrower*, never wider — it cannot admit fork code — but it does cost pull-request coverage, which is accepted deliberately: the Windows-specific *naming* logic that actually broke (#825, the `.console.exe` wrapper name) lives in `tests/ci/resolve_export_template.py` and is unit-covered on every PR by `tests/ci/test_resolve_export_template.py`, and `build_linux_export_template` is GitHub-hosted, runs every night (it no longer runs on pull requests since the CI diet), and drives the same resolver and package/checksum/upload shape. Kept in sync with the workflow by `tests/ci/test_release_builds_runner_trust.py`, which derives the self-hosted job set from `release_builds.yml` — by label routing, so a job that reaches the persistent runner through its custom labels alone (no `self-hosted` label) is caught too — and fails if a job here is undocumented, documented but nonexistent, carrying neither accepted guard form, or carrying a different form than the tag above claims.

### Runner label policy

Which jobs sit inside the trust boundary is decided by **label routing**: GitHub
sends a job to any runner carrying *all* of its `runs-on:` labels, and the
`self-hosted` label is conventional, not required. So the guard needs to know
which labels reach the persistent runner and which do not — and that is a fact
about the runner inventory, not something that can be read out of the workflow
text. It is therefore **declared here** and reviewed by a maintainer:

- Persistent self-hosted runner labels: `self-hosted`, `Linux`, `Windows`, `X64`, `gpu`, `rtx3080`, `d3d12`, `cpu`
- GitHub-hosted runner labels: `ubuntu-latest`, `ubuntu-24.04`, `windows-latest`

Those two bullets are parsed, so their **form is load-bearing**. Each must open
with its clause (`- <clause>:`) and then contain a comma-separated list of
backticked labels and nothing else — an optional closing period is the only
extra allowed. Do not append an example, a counter-example or an explanation to
either bullet, and do not restate either clause in a second bullet: every
backticked token in the declaration is read as current policy, so a
counter-example such as `windows-2022` written inside the second bullet would
*become* a declared GitHub-hosted label and quietly move a job out of the trust
boundary. Explanations belong in paragraphs like this one. A bullet that only
mentions a clause mid-sentence (“we no longer declare …”) is not a declaration
and is rejected, rather than being read backwards.

`tests/ci/test_release_builds_runner_trust.py` parses both bullets and
cross-checks them: every label that appears next to `self-hosted` in any
`.github/workflows/*.yml` must be listed above (so a label newly added to the
runner fails the guard until it is declared), and the two lists must be
**disjoint**. That scan is case-insensitive, exactly as GitHub's own label
matching is, so `runs-on: [Self-Hosted, …]` contributes its labels just like the
lowercase spelling. A `runs-on:` whose labels are neither a subset of the
persistent list nor a *single* label from the GitHub-hosted list is a hard
failure, not an assumption of safety.

Two label shapes are deliberately **not** treated as GitHub-hosted, because
earlier versions of the guard inferred hosting from the shape of the label text
and were wrong:

- an image-*looking* label that is not declared above (`windows-2022`,
  `macos-14`, …). Nothing stops a self-hosted runner from carrying such a label
  as a custom label — `windows-2022` is the natural one for a self-hosted Windows
  Server 2022 machine — so the string tells you nothing about where the job lands;
- **any** multi-label set of image-looking labels, e.g.
  `runs-on: [ubuntu-latest, windows-2022]`. No GitHub-hosted runner carries two
  image labels, so the only machine that can match all of them is a self-hosted
  one. A job in that shape used to be classified GitHub-hosted and therefore
  received neither the fork-guard check nor the documentation checks below.

Adding a label to this list is the point at which a human asserts it is absent
from the self-hosted runner inventory. Do not add one to make a check pass.

`pull_request_target` is not used by any workflow, so fork PRs never get a privileged
checkout. A fork PR's GPU/Windows validation happens only after a maintainer reviews
the change and moves it onto a same-repo branch.

**Merge queue (`merge_group`).** These workflows also trigger on `merge_group`, where
the self-hosted jobs run. Only users with write access can add a PR to the merge
queue, so queued content is **maintainer-gated**: a queued fork PR's code would run on
the self-hosted runner, which is an accepted maintainer-gated property (the same trust
as merging). Restricting `merge_group` to same-repo-only queued PRs via a head-repo
preflight is a possible future hardening; it is out of scope here, which keeps this
change focused on the fork-`pull_request` boundary.

Any change that relaxes this boundary must be documented here and approved by a
maintainer (see the project governance docs under `docs/governance/`).

## Self-hosted GPU runner environment

The only self-hosted runner is `gpu-linux-3080`, a dedicated Linux machine with
an RTX 3080 (the earlier Windows runner was the maintainer's workstation, which
is where the findings below were measured, on Windows and an RTX 3090). The
mechanisms in this section were written for that Windows machine and still
hold: the environment is **controlled per job and verified at runtime** rather
than assumed. Linux differences:

- Godot renders on the real Xorg of the NVIDIA GPU (`DISPLAY=:0`,
  `--display-driver x11`); the runner `.env` pins `VK_ICD_FILENAMES` to the NVIDIA
  ICD, and Xvfb is not used (no NVIDIA Vulkan).
- The Linux Vulkan loader (1.3.x) prints `INFO | LAYER: Insert instance layer ...`
  without the `[Vulkan Loader]` marker; the preflight parses both formats. The
  NVIDIA Linux driver inserts no implicit layers by default, so the effective
  chain must be **empty**, and the one implicit layer the distro registers
  (`VK_LAYER_MESA_device_select`) is stripped by its own opt-out
  `NODEVICE_SELECT=1`. The control run must still show a layer, which is what
  keeps an empty effective chain from being a parser that matches nothing.
- There is no page heap / IFEO on Linux; gate 2 reports N/A.
- Contention is measured from `nvidia-smi pmon` (per-pid SM share) joined
  against `/proc` for the image path. The headless Xorg that presents the job's
  windows is counted as the job's own load.
- Builds use `-j16`, not `nproc`: the machine has 24 GB of RAM.

The Windows text that follows is kept because the `d3d12` Windows workstation
(`export_smoke_windows`) runs the same preflights.

The settings below have already produced misleading results (#874, #875).

### Third-party Vulkan implicit layers

Seven third-party implicit layers are registered machine-wide under
`HKLM\SOFTWARE\Khronos\Vulkan\ImplicitLayers` (and the `WOW6432Node` view):
RenderDoc, the Steam overlay, Steam Fossilize, the Epic Online Services overlay,
the OBS studio hook, and Overwolf's overlay and graphics hooks. A layer in the
chain changes allocation behaviour, command-buffer handling, pipeline creation
and timing even when it is not capturing, and one of them is already in our
logs: PR #852's run 31487454038 shows the loader failing to resolve
`vkGetInstanceProcAddr` in Overwolf's `ow-graphics-vulkan.dll` while building a
device chain, in the same job that then could not create a `RenderingDevice`.

The registry is not CI's to edit and the software is not CI's to uninstall, so
every GPU-pool job exports, at job level:

```yaml
env:
  # Loader-side filter. Works only in a non-elevated process — see below.
  VK_LOADER_LAYERS_DISABLE: '~implicit~'
  VK_LOADER_LAYERS_ENABLE: 'VK_LAYER_NV_optimus,VK_LAYER_NV_present'
  # Each layer's own opt-out. This is what actually works on this runner.
  DISABLE_VULKAN_OBS_CAPTURE: '1'          # VK_LAYER_OBS_HOOK
  DISABLE_VULKAN_OW_OBS_CAPTURE: '1'       # VK_LAYER_OW_OBS_HOOK
  DISABLE_VULKAN_OW_OVERLAY_LAYER: '1'     # VK_LAYER_OW_OVERLAY
```

#### Why two mechanisms, and why the obvious one is not enough

Measured as the interactive user, `VK_LOADER_LAYERS_DISABLE=~implicit~` works
exactly as documented: the loader inserts no implicit layers at all, and adding
`VK_LOADER_LAYERS_ENABLE` brings back the two named NVIDIA layers, enable taking
precedence over disable on loader `1.4.341.0`.

**In the GPU jobs it does nothing.** The runner service
(`actions.runner.klausi3D-godotGS.DESKTOP-NLG4NKL-godotgs`) is registered with
`StartName: LocalSystem`, so every job step runs as `NT AUTHORITY\SYSTEM` at
System integrity (`S-1-16-16384`). The Vulkan loader reads its own filter
variables through `loader_secure_getenv`, which discards them in an elevated
process — and says so, at `VK_LOADER_DEBUG=info`:

```
[Vulkan Loader] INFO: Loader is running with elevated permissions.
                      Environment variable VK_LOADER_LAYERS_DISABLE will be ignored
```

Run 31603970211 on this runner probed the loader under five environments in the
job context. `~implicit~`, `~implicit~` + enable, `~all~`, and no variables at
all produced the **identical** chain; `VK_LAYER_PATH`, `VK_ICD_FILENAMES`,
`VK_LOADER_DRIVERS_DISABLE` and eleven other variables are discarded the same
way. `VK_LOADER_DEBUG` itself is read unprivileged, which is the only reason any
of this is observable.

What does work in that context is the per-layer opt-out each layer declares in
its **own** manifest under `disable_environment` — the loader reads those with
the ordinary getenv. In the same run, setting those three and nothing else
reduced the System-integrity chain to the driver's own two layers. So both
mechanisms are exported: the per-layer variables are what strips the layers
here, and the loader filter remains for the layers nobody has enumerated and for
any runner whose service is not elevated. Neither is trusted — the preflight
below measures the result.

Only three of the seven were ever actually in the chain. RenderDoc, both Steam
layers and the EOS overlay declare an `enable_environment` key in their layer
JSON, so the loader skips them unless their opt-in variable is set; the OBS hook
and Overwolf's two layers declare only a `disable_environment` and inject
unconditionally. The registry therefore over-reports the problem, which is
precisely why the check below reads the loader rather than the registry.

### The preflight

**Setting an environment variable is not evidence.** A value the loader does not
understand — or a correct value in a process the loader declines to read it in,
which is exactly what happened above — is ignored in silence, and the job stays
green with every layer still in place. That is not hypothetical: the first
version of this change set the loader-filter variables, was verified
interactively, and was caught by this preflight because it changed nothing in
the job (#878). So each GPU-pool job runs, before its build and before any GPU
step:

```yaml
- name: Preflight - runner GPU environment (#875)
  run: python tests/ci/preflight_runner_gpu_environment.py
```

`tests/ci/preflight_runner_gpu_environment.py` never reads the environment variable
and never reads the registry. It runs a probe process under
`VK_LOADER_DEBUG=layer,info` and parses the loader's own `Insert instance layer` /
`Inserted device layer` messages, twice: once with every disable variable
stripped (the *control*), once with the job's environment as-is (the
*effective*). It fails if the effective chain holds any layer that is not the
GPU driver's own, naming the layer and the module the loader loaded for it; it
fails if any of the driver's own layers present in the control run went
*missing* from the effective one, because an empty chain contains nothing
unexpected while meaning the GPU jobs moved to a driver stack nothing else uses.
That survival check is **per chain**, not per layer name: the loader builds an
instance chain and a device chain and reports them separately, so a layer that
survives on one and vanishes from the other keeps its name in the effective set
while the device stack the GPU jobs measure on has changed — a name comparison
cannot tell that output apart from a healthy run.
And it fails if the **control** run reports no layers at all, because a parser
that has stopped matching and a machine with no layers would otherwise look
identical. It also reports any filter variable the loader says it discarded for
elevation, so a control and effective run coming back identical arrives with its
explanation attached. The same script asserts that the page-heap / Application
Verifier IFEO flags found on this runner (#874) stay removed — failing closed on
a registry read that does not succeed, rather than reading "could not look" as
"not set" — and records GPU occupancy at job start.

A layer this preflight reports is a finding to act on, not one to add to its
allowlist. Widening `EXPECTED_LAYERS` asserts that a layer is part of the GPU
driver and cannot be removed — a claim about the machine that a maintainer makes.

### GPU contention

The runner is the maintainer's workstation and there is only one of it. That is
an **accepted constraint**, not something CI can fix — so the handling is
attribution, never tolerance.

Unrelated GPU work lands on the box while jobs run. On the day #875 was written
it happened three times: 4× `Godot_v4.7-stable` gdUnit4 at 11:13, the same again
around 13:00, 2× `Godot_v4.5.2-stable` at 22:28. None were ours; all contend for
the GPU the runner uses. The cost is not slow jobs, it is **false failures that
read like real ones**: PR #881's streaming gate failed on wall-clock budgets
alone (`first_visible_ms=3500`, `frame_p95_to_avg_ratio=1.935`) while residency
hit 1.0, fallback rate 0.0 and readiness `READY` — nothing failed functionally.
#867's `NodeSceneTree` 300 s timeout was the same thing and cost a full
diagnosis cycle.

Every GPU-pool job therefore runs, before its build:

```yaml
- name: Preflight - GPU contention, wait for a free runner (#875)
  run: python tests/ci/runner_gpu_contention.py preflight
```

and, as its last step, **with `if: always()`**:

```yaml
- name: Postflight - GPU contention verdict (#875)
  if: always()
  run: python tests/ci/runner_gpu_contention.py postflight
```

**It waits; it does not fail on sight.** On a machine that is also somebody's
workstation, failing the moment the GPU is busy would let the owner's own work
block CI outright. The preflight polls for the GPU to be free of *foreign* load
(our own build and tests are supposed to use it) for up to **15 minutes**, which
is longer than any comparable workload of ours — the GPU harness runs 3–8
minutes per batch — and is 12.5 % of the 120-minute `gpu-tests` timeout, so a job
that waits the whole bound still keeps over 105 minutes and cannot fail *as a
timeout* because of the wait. Beyond a quarter of an hour the contending work is
not a transient; it is someone using their machine, and the right answer is a
loud "retry when it is free" rather than CI sitting on a serialised queue.

**When it does give up, it is unmistakable.** Exit code **75**, not 1 — a job
that ends there did not fail a test, it produced no measurement — behind a
banner reading `RUNNER BUSY — THIS RESULT IS VOID`, naming every process holding
the GPU with pid, image path and measured share, plus a GitHub error annotation
and a step-summary entry.

**Start *and* end, and everything between.** #881's interference began *after*
the job started, so a check that only looked at job start would have called that
run clean. The preflight leaves a detached sampler running for the life of the
job; the postflight stops it, takes a closing measurement, and reads back the
whole series. A run that was clean at start and contended while running is
`CONTENDED_MID_RUN` — void, with the window and the offending image printed. A
run whose series has a hole larger than five minutes is `UNMEASURED` — also
void, because "the monitor saw nothing" and "the monitor was not running" must
never read the same.

**"It was monitored" is a positive fact, not the absence of a complaint.** The
postflight appends its own closing sample to the same series, so a series
containing *only* that sample would otherwise score as perfect continuous
coverage over a zero-length window — a measurement of the last instant standing
in for a measurement of the job. Every sample therefore records who wrote it, and
only samples written by *this job's* sampler (matched by the pid the preflight
got back from the spawn) count as coverage; the preflight in turn declares
monitoring active only once that sampler has actually written its first sample,
not merely when it was started. Contention, by contrast, is read from every
sample whoever wrote it: filtering evidence on provenance could only turn a void
run green.

**An orphaned sampler is stopped, never inherited.** A job killed by its own
timeout never runs its postflight, so its detached sampler keeps going for up to
three hours. Before reusing the shared record directory, the next preflight
terminates that sampler — but only after confirming from the process's command
line that the pid really is this guard's sampler for this directory. Pids are
recycled and this runner is also the maintainer's workstation, so an
unidentifiable or reassigned pid is left alone and recorded rather than killed.

**Nothing is relaxed.** No budget, timeout or threshold moves. A contended run is
*void*, never *passed*. Every verdict also prints the discriminator this repo
already measured — clean `frame_p95_to_avg_ratio ≈ 1.15` on the streaming lane
(#630/#624) — so a reader who arrives at a bare `first_visible_exceeded` sees
"ratio 1.94, this is contention" instead of starting a diagnosis from scratch.
Whether wall-clock budgets belong in correctness lanes at all is #523/#778 and a
much larger change.

On Linux the per-process source is `nvidia-smi pmon -c 1 -s u` (per-pid SM
share) joined against `/proc` for the image path; the rest of this paragraph
describes the Windows backend. Busy is decided from two independent sources: the Windows
`\GPU Engine(*)\Utilization Percentage` counters, whose instance names carry the
owning pid, joined against `Win32_Process` for the image path (this is what makes
a failure *actionable* — it names the process); and `nvidia-smi` as the driver's
aggregate view, recorded always. `nvidia-smi --query-compute-apps` is
deliberately not the attribution source: under WDDM it lists 60 rows of shell,
browser and tray processes with `[N/A]` memory — volume without attribution. The
15 % threshold sits above the measured idle desktop floor on this machine (0.5–5.5 %
per process, aggregate 3–7 %) and well below what a single Godot workload pulls
(19–34 %, measured).

### Which jobs

The GPU pool is derived, never listed here:
`tests/ci/test_preflight_runner_gpu_environment.py` takes every self-hosted job
in `.github/workflows/` — **both** the `*.yml` and `*.yaml` suffixes GitHub
reads, because a job in an `x.yaml` workflow runs exactly like one in `x.yml`
and a guard that scans only one of them reports "no such job" over a real
self-hosted GPU job — carrying the `gpu` label, reusing the suffix set *and* the
label-routing classification from
`tests/ci/test_release_builds_runner_trust.py` — and requires
each to export both the loader-filter pair *and* every per-layer opt-out at job
level, to run the preflight, and to run it
before the build. `tests/ci/test_runner_gpu_contention.py` reuses that same
derivation — importing it rather than restating it, so the two guards cannot come
to disagree about which jobs are the GPU pool — and requires each derived job to
run the contention preflight before its build, to run the postflight after it,
and to carry `always()` on the postflight (a verdict that is skipped when a step
above failed is missing from the only runs anyone reads it in). An empty derived
set fails both guards rather than passing. At
the time of writing that set is `gpu-tests`
(`baseline_qa.yml`), `openworld-proof-evidence`
(`gaussian_production_gates.yml`), and `runtime-release-ci`
(`release_ci_runtime.yml`), and `prime-world-cache`, `prime-auto-tree`, `shared-layers-t0`, `flythrough`, `real-scan-identity` and `codec-probe` (`beyond_vram_flythrough.yml`), and `gs-room-1-gpu` (`gs_room_1.yml`), and `gpu-single` (`gpu_single.yml`), all on the Linux RTX 3080 runner, plus
`export_smoke_linux` (`release_builds.yml`), also on the Linux runner, plus
`export_smoke_windows` (`release_builds.yml`), which is skipped unless
`GODOTGS_WINDOWS_GPU_RUNNER` is `true` and a Windows GPU workstation labelled `d3d12` exists.

The self-hosted jobs *without* the `gpu` label — `shader-validation`
(`gaussian_shader_validation.yml`), the `build-linux-editor` jobs
(`gaussian_production_gates.yml`, `release_ci_runtime.yml`,
`beyond_vram_flythrough.yml`, `gs_game_1.yml`, `gs_room_1.yml`), and `old-test-worlds` (`runner_maintenance.yml`) —
may run on the Linux GPU runner (they match its `self-hosted, Linux, X64` labels)
but do not create a Vulkan device, so they are deliberately out of scope. The
GPU jobs those build jobs feed have no SCons step, so their ordering anchor is
declared in `GPU_WORK_ANCHORS` (the first step that launches the binary).
`baseline_qa.yml` `gpu-tests` builds in-job, so its SCons step is its anchor. (`build_windows` and `build_windows_export_template`
are GitHub-hosted now.) If one of them grows a GPU step it must also gain the `gpu` label,
which brings it into the derived set automatically.

## Runner disk hygiene

On 2026-12-07 the GPU runner VM ran out of disk (`No space left on device` in
`ranlib` and while writing `_diag`): 63 GB of `godot*`/`gs*` leftovers in `/tmp`,
25 GB of world cache with no bound. Godot's `OS_Unix::get_temp_path()` is
hard-coded to `/tmp`, so a doctest that does not remove its temp file on every
path leaves it for good; the leaking doctests now remove theirs through RAII.
Every self-hosted Linux job also runs `tests/ci/runner_disk_hygiene.py`:

- **`start`**, right after the checkout and before anything is built or launched:
  points `TMPDIR` (through `$GITHUB_ENV`) at `$RUNNER_TEMP/gs-job-tmp`, so every
  process that honours it (Python `tempfile`, SCons, the compiler) writes where the
  runner empties between jobs; points `XDG_DATA_HOME` below it, so `user://` of every
  Godot project (worlds, pictures, logs, shader caches) is new in each job; deletes top-level `/tmp` entries matching `godot*`,
  `gs_*` or `gs-*` that this user owns and whose newest modification is older
  than 8 hours (plus `bvw-shared-layers-t0-*` scratch beside the world cache);
  prunes the world cache under its own `flock`, taken without waiting (a held lock
  skips the pruning and says so); cuts the object cache of the developer builds
  (`/opt/actions-runner/godotgs-scons-cache`) back to its `cache_limit` of 35 GiB, least
  recently used objects first, unless a running process names that cache; then the
  **disk preflight**: fewer than 40 GiB
  free on the workspace, the job TMPDIR, `/tmp` or `/opt/actions-runner` fails the
  step red with the measured numbers. 40 GiB = 11 GiB object tree of a full
  `tests=yes` build + 11 GiB SCons cache overshoot before its `atexit` pruning +
  4 GiB binaries and artifacts + 4 GiB test outputs + 10 GiB reserve. Lanes that
  write worlds keep their own larger `df` refusals on top. With fewer than 60 GiB free it
  also lists the size of each folder in `/opt/actions-runner` and of two levels of `_work`
  (names of folders only; what is not measured after 60 s is reported as not measured).
  Every job lists what `~/.local/share/godot/app_userdata` under `HOME` still holds, for at most
  30 s: the log is public, so only projects of this repository are named, all others are one sum.
- **`finish`**, the last step, `if: always()` on the step (never on the job):
  removes the job TMPDIR with the user data in it, and sweeps `/tmp` again.

The 8-hour bound is what makes deleting safe on a VM several runners share: a job
is killed at its `timeout-minutes` (350 at most today), so no live job owns an
entry that old. World-cache pruning never touches the newest complete key of a
world id or `quarantine/`; it deletes older complete keys after 14 days (today
only the per-fingerprint `gs-game-1-T0-v4-raw` keys accumulate) and interrupted
writes (no `.complete`) older than 8 hours. `tests/ci/test_runner_disk_hygiene.py`
(guard phase) derives the self-hosted Linux jobs, requires both steps in that
shape and every job timeout below the bound, and tests the deletion rules on real
directories. SCons itself cuts its cache only when it ends (`clean_cache` in `methods.py`), so a job that
the preflight stops before the build can never make room there; that is why `start` does it.
The limit is stated in the script and in each workflow, and the test compares them. No job
deletes what is already in `~/.local/share/godot/app_userdata`. Only `runner_maintenance.yml`, started by hand, can: in the
folders of two projects, and only files older than the run whose names our scenes give to test worlds. It deletes nothing if
there is an unexpected file, a link or another file system in one of them (`tests/ci/runner_old_worlds.py`). It also runs
after a failed disk preflight, because these worlds can be the reason for it; the job stays red then. `beyond_vram_flythrough.yml`
still writes there: it keeps its warm shader caches until the flight of 2027-01-02 has run
(`HOME_USER_DATA_WORKFLOWS` in the script). Export templates and editor data would also belong in
that folder; no job needs any, the export smoke test names its template in the preset.

## Build cache of the hosted jobs

`build_cache.yml` compiles the hosted editor on `master` (every merge of code, and daily)
and saves the SCons objects as an Actions cache. The `cpu-tests` jobs of `baseline_qa.yml`
restore the newest entry and compile only what differs. They never save one, and no
workflow that a pull request can start writes an Actions cache at all: all entries share
10 GB, and pull-request entries used to push the one of `master` out. Four of ten runs then
compiled all 3047 files (2026-12-23: 23-36 min against 3-9).

- **Not a check.** Without an entry the jobs compile everything and pass or fail as usual.
  Every build writes "Build cache: hit rate" to its summary and warns below 50 %.
- **What protects against a stale object.** SCons looks objects up by a signature over the
  sources, the repository's own headers, the command line and the compiler binary. Headers
  under `thirdparty/` are not in it (`CPPEXTPATH` in `SConstruct`), so every cached build
  passes their state as a define (see [Object caches](#build-and-gpu-test-split)). The key
  of the hosted cache names the runner image, the g++ and SCons versions, the build
  arguments and the tree of `thirdparty/`; that only avoids downloading an entry that cannot
  fit. Not covered: a system header that changes within one image and g++ version.
- **After a change of the image, the compiler or `thirdparty/`** there is no entry for the
  new key until the next `build_cache.yml` run; pull requests compile everything until then.
- **A cache that was not restored completely** is deleted before the build.
- **Same build, same arguments.** Both workflows carry `HOSTED_SCONS_ARGS`;
  `tests/agentic/test_hosted_build_cache.py` fails if they or the installed packages differ.

## Artifact transfers on the self-hosted runners

Every `upload-artifact` step of a self-hosted job has a `timeout-minutes`: 3 on the GPU
runner, 10 elsewhere. On 2026-12-23 a hanging upload held the GPU runner for 17 minutes.
Every `download-artifact` step of a self-hosted Linux job has one too: 5 minutes for the
optimized binary, 10 for the larger developer binary and the release archives. Steps after
an upload carry `always()` or `!cancelled()` and never read an upload's outcome, so a
failed upload never skips a check. The failed upload step keeps the job red: an artifact that is
missing is missing evidence. In the two pull-request GPU jobs the step "Name failed
artifact uploads" says which upload failed and, separately, what each check did.
`tests/ci/test_runner_disk_hygiene.py` (`ArtifactContract`) enforces this for every
self-hosted Linux job.

## Build and GPU-test split

**Per PR: one build, in the GPU job (CI diet, 2026-11-07).** `baseline_qa.yml`
`gpu-tests` compiles the `tests=yes` editor itself from the runner's persistent
object cache (`/opt/actions-runner/godotgs-scons-cache`) and tests that binary in
the same job. Before, every PR built the same configuration twice (Baseline QA and
Production Gates `build-linux-editor`) and moved it through two artifact uploads
and two or three downloads to the same machine: measured about 8.5-10 of 26-33
runner-minutes per PR. A cache-hit build takes about 2 minutes; a download alone
took 2.2-3.5. Splitting build and test across a CPU and a GPU runner on the same VM
would still pay the upload and the download, so it is not cheaper per PR; the split
below stays for the weekly and nightly lanes. No binary crosses a job boundary in
`gpu-tests`, so there is no provenance hand-off to verify; its checkout is
`github.sha`. The CPU-only lanes build their own editor on a GitHub-hosted runner
(`cpu-tests`), so they never occupy the GPU runner.

`gpu-tests` builds `dev_build=yes optimize=speed_trace`: `-O2` with `DEV_ENABLED`, so
every developer assertion stays active. `cpu-tests` keeps the plain `-O0` developer
build. `tests/SCsub` leaves `tests/test_main.cpp` at `-O0` in this configuration,
because that one file takes GCC 13 about 9 minutes at `-O2` (93 s at `-O0`).
`gs_combined_1.yml` cannot take over the `gpu-tests` binary: it measures performance and
is therefore built without `dev_build`. Its own `build-linux-editor` job compiles it off
the GPU runner. `gs_combined_1.yml`, `gs_game_1.yml`, `gs_room_1.yml` and `beyond_vram_flythrough.yml`
use identical compile arguments. They do not share one artifact: a PR run tests the
merge commit and a dispatch tests the branch head, and `install-binary` accepts only a
binary from its own commit and run. The GS-COMBINED-1 and GS-ROOM-1 builds demand the `cpu` label of
`ci-cpu-1`, so they never land on the GPU runner; while `ci-cpu-1` is offline they wait. The
other build jobs take either machine. `ci-cpu-1` also runs `cpu_batch.yml`, so a batch can
hold this build up for as long as it runs (at most 6 hours). GitHub Actions knows no
priority between jobs and cannot interrupt a running one, so a pull request cannot overtake
a batch: dispatch long batches when no renderer pull request is due. No batch had run by
2026-12-24.

**Object caches.** Every SCons build with a `cache_path`, hosted, self-hosted or release,
passes `cppdefines="GS_THIRDPARTY_TREE=$tree"`, the git tree of `thirdparty/`. Nothing reads
the define. It puts the state of `thirdparty/` into the signature by which SCons finds
objects, because SCons does not notice a changed header there by itself. No new cache folder
is needed: objects of an old state fall to `cache_limit`.
`tests/agentic/test_scons_cache_signature.py` demands it in every workflow.

The three optimized producers read and write
`/opt/actions-runner/godotgs-scons-cache-opt` on `schedule` and `workflow_dispatch`, so a
state one of them has built costs the others about a minute on that machine.
`gs_room_1.yml` writes that cache only on `master`. A dispatch of another ref reads it with
`--cache-readonly` and without `cache_limit`, so it neither adds nor deletes an object. A
`pull_request` run of `gs_combined_1.yml` uses `/opt/actions-runner/godotgs-scons-cache`
instead, which `gpu-tests` pull-request builds already write. Pull-request code therefore
never writes the cache the world lanes build from: a wrong object there would end up in a
world cache that stays. `GsCombinedGateShapeTests` enforces this for every workflow with a
`pull_request` trigger. Since 2026-12-23 pull-request code of this repository also runs on
`ci-cpu-1` through this build job (shader validation already did); the fork guard is
unchanged.

`gaussian_production_gates.yml` and `release_ci_runtime.yml` each compile their
`tests=yes` Linux editor in a `build-linux-editor` job that runs on
`[self-hosted, Linux, X64]`, **without** the `gpu` label, so a CPU-only runner can
take the job once one is registered.

- **Pinned to the commit.** `tests/ci/linux_gpu_runner.sh stage-binary` refuses
  unless the checkout it built is `github.sha`, and writes `build-provenance.txt`
  (commit, run id, binary name, sha256) beside the binary. The artifact is named
  `godot-linuxbsd-editor-tests-<github.sha>`.
- **Verified before use.** Each GPU job `needs:` the build job, downloads that
  artifact, and runs `linux_gpu_runner.sh install-binary`, which fails closed
  unless the provenance names the job's own `github.sha` and run id, the job's
  checkout is that commit, the artifact holds nothing else and the sha256
  matches. Only then is the binary placed at `bin/<name>` for the unchanged
  "Resolve Godot binary" step. The GPU jobs compile nothing.
- **Same build, same gates.** The SCons arguments are the ones each GPU job used
  to run, moved verbatim, so build flags, the binary and the object cache in
  `/opt/actions-runner/godotgs-scons-cache` (SCons `cache_path`, the compile
  cache these lanes already have) are unchanged. GPU-job names, timeouts,
  preflights, postflights and gates are unchanged; the job names that still say
  "Build" are status-check contexts.
- **The beyond-VRAM fly-through lane uses the same handoff with a different
  build.** `beyond_vram_flythrough.yml`'s `build-linux-editor` builds the
  optimized producer binary (`dev_build=no optimize=speed_trace`, ADR D-10) into
  its own cache `/opt/actions-runner/godotgs-scons-cache-opt` (`cache_limit=15`,
  the ADR section 5.3 budget line), so it never evicts the dev lanes' cache. Its
  binary is `godot.linuxbsd.editor.x86_64`, the non-`.dev` name both handoff
  halves already accept; `prime-world-cache`, `prime-auto-tree` and `flythrough` resolve only that name and their
  `build_info` step fails if the SCons arguments it records are not the D-10
  producer flags.
- **A failed build is red, not hidden.** The GPU jobs are skipped behind a red
  `build-linux-editor`; none of them is a required check. On the
  `openworld-proof-evidence` events the build job does not inherit that job's
  `continue-on-error`, so a compile failure there is a red run instead of an
  absorbed one. In `baseline_qa.yml` `gpu-tests` a failed build fails the job at
  its build step.

## Scheduled Triggers

| Workflow | Schedule (UTC) | Behavior |
| --- | --- | --- |
| `gaussian_shader_validation.yml` | `15 0 * * *` | Re-validates the shader matrix on master HEAD without a path filter (replaces the former push trigger). |
| `build_cache.yml` | `15 23 * * *` | Refills the hosted build cache from master HEAD, so that a new runner image or an expired entry heals without a merge. GitHub-hosted, not a check. |
| `baseline_qa.yml` | `30 0 * * *` | The nightly full run: every path filter off, the full guard phase including every guard self-test (`cpu-tests`), every doctest lane, every GPU lane including both slow streaming scenarios and the production evidence collector. The GPU harness runs in compare mode, so a harness PNG that differs from its committed reference fails the nightly (#1553). Recapture is a separate manual step: `workflow_dispatch` with `baseline_mode=update` publishes the `gpu-harness-recaptured-baselines` artifact (recaptured PNGs + provenance) and opens a recapture PR when `BASELINE_UPDATE_PAT` is provisioned. Never cancelled by a later run. |
| `gaussian_production_gates.yml` | `30 3 * * 1` | Runs two benchmark evidence surfaces in the `openworld-proof-evidence` job: `openworld-proof-dev` (`city_flyover`, performance profile) and `openworld-proof-weekly` (`long_soak`). They gate no merge, but a surface that fails or does not run turns the run red (#1045). A `workflow_dispatch` run executes each surface only when its own input (`run_openworld_proof_dev` / `run_openworld_proof_weekly`) is set. |
| `release_builds.yml` | `30 2 * * *` | Builds and publishes the nightly prerelease, then prunes older nightly releases and tags. |
| `release_ci_runtime.yml` | `0 6 * * *` | Runs the non-blocking `release-ci` runtime evidence lane on the self-hosted Linux GPU runner and uploads the runtime validation report. |
| `gs_room_1.yml` | `0 5 * * 1-6` | Not on Sundays, because the flight that starts on Saturday at 22:00 may still have jobs then. Walks through the GS-ROOM-1 room with a real scan on the self-hosted Linux GPU runner; reported, not required. |
| `gs_combined_1.yml` | `30 7 * * *` | Runs the GS-COMBINED-1 gate (both variants) on the self-hosted Linux GPU runner; reported, not required. |
| `codeql.yml` | `0 4 * * 0` | Weekly CodeQL analysis on GitHub-hosted runners (no self-hosted time). |

## Dependencies

- Python 3.11
- PyYAML 6.0.2 for workflow parsing in `agentic-pr-gate` and in the nightly
  full guard phase of `baseline_qa.yml` (`cpu-tests`), installed in both from the
  CI-only version-and-hash pin in `tests/ci/requirements-automation.txt`
- SCons/build toolchain for compiled lanes. Every `pip install` in CI uses
  `--require-hashes` against a version-and-hash-locked file (GAP-403). Each
  lock records its pip-tools regeneration command in its header.
  - `tests/ci/requirements-scons.txt` (SCons 4.10.1, compiled from
    `requirements-scons.in`) is for the build steps in `baseline_qa.yml` (`gpu-tests`), `gaussian_production_gates.yml`,
    `release_builds.yml` (the GitHub-hosted Windows builds) and
    `release_ci_runtime.yml`. On the self-hosted Linux runner those jobs never
    install into its global Python: `tests/ci/linux_gpu_runner.sh venv` creates a
    venv under `$RUNNER_TEMP`, installs the lock there, and prepends the venv's
    `bin` directory to `GITHUB_PATH`, so every later `python`, `python -m SCons`
    included, runs in the venv. The self-hosted jobs with no install step
    (`export_smoke_windows` and the job in `gaussian_shader_validation.yml`)
    use the global interpreter but install nothing into it.
  - `tests/ci/requirements-test-data.txt` (numpy, compiled from
    `requirements-test-data.in`) is for the hosted `cpu-tests` job in
    `baseline_qa.yml`, which takes its SCons from apt (and runs the full guard
    phase nightly), for the hosted `agentic-pr-gate`, whose guard-only lane runs
    the S1b harness unit tests, and for `cpu_batch.yml`, where
    `tests/ci/linux_gpu_runner.sh venv --with-test-data` installs it into the
    same per-job venv as SCons.
  - `docs/requirements-lock.txt` is for `docs_pages.yml`. It holds the full
    transitive docs stack, compiled from `docs/requirements.txt` and
    `docs/requirements-site.txt`.
  - The hosted Linux jobs in `release_builds.yml` take their SCons from apt and
    install nothing from PyPI.
- Self-hosted Linux GPU runner `gpu-linux-3080` (labels `self-hosted`, `Linux`, `X64`, `gpu`, `rtx3080`): Ubuntu 24.04, NVIDIA driver with Vulkan, a real Xorg at `DISPLAY=:0`, no sudo. Jobs never install system packages; `tests/ci/linux_gpu_runner.sh check-tools` fails closed and names what is missing
- Optional Windows GPU workstation with labels `self-hosted`, `Windows`, `X64`, `gpu`, `d3d12`, for `export_smoke_windows` only
- Vulkan-capable environment for render-path lanes
- `xvfb` is used by the hosted Linux CPU lane only; the self-hosted GPU jobs render on the real Xorg (Xvfb has no NVIDIA Vulkan)

## Archived Workflows

Disabled workflows are stored in `../archived-workflows/`.

- `benchmark.yml.disabled`
- `build-engine.yml.disabled`
- `gaussian_pipeline_validation.yml.disabled`
- `test_gaussian_splatting.yml.disabled`
- `test_phase4.yml.disabled`

GS-GAME-1 dispatch (the branch must contain the workflow):

```bash
gh workflow run gs_game_1.yml --ref dyn-format-pr2 -f prime_world_cache=true
```

Every GS-GAME-1 report identifies **APPROXIMATION: RTX 3080 with an 8 GB ledger cap; not the mid-range result**.
That label limits nothing: the lane checks that the limit of the card is not above 8 GB. To limit the splat route, add
`-f route_vram_budget_mb=<MiB>` (#2051). The lane never establishes game alpha. P1 always reports the 16.7 ms target beside the 25 / 33.3 ms hard gate.
