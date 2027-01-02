# Recorded Relaxations

Every approved change that relaxed a CI gate or the runner trust boundary, with its cost
and its way back. This is a record for maintainers, not a rule page. The rule is in the
[review policy](review-policy.md#rules). Workflow comments, the release gate
manifest and older pages that name the review policy as the place of these records mean this page.

## Production Gates readiness (#1164, maintainer decision 2026-10-13)

Enforcement covers `897_907_ready`, `900_ready` and `815_ready`. `943_ready`, `871_ready`
and `902_ready` are reported, not enforced, until #1241. The report-only set may only shrink.

## Windows archives are not executed by a gating lane (2026-11-01)

User decision, owner: repository owner @klausi3D. The Windows editor zip and the Windows
export template zip are built on GitHub-hosted `windows-latest` and attested, and
`release_candidate_gate` and `publish_release` wait for and require both builds. But the only
lane that runs the Windows exe, `export_smoke_windows`, needs a Windows GPU runner that no
longer exists. It is **skipped unless the repository variable `GODOTGS_WINDOWS_GPU_RUNNER` is
`true`**, and it is in no `needs:` list and no gate `if:`. The gating export smoke is
`export_smoke_linux` (the Linux template, executed on the RTX 3080 runner).

The release text and the `publish_release` job summary say so: the Windows export smoke is
**NOT_RUN** with its reason (no runner configured) or **NOT_AWAITED** (runner configured, but
no gate waits for it), never passed, so no release reads as Windows-tested
(`tests/ci/release_publish.py notes`, pinned by `tests/ci/test_release_publish.py`).

Way back: register a Windows GPU runner labelled `self-hosted, Windows, X64, gpu, d3d12`, set
`GODOTGS_WINDOWS_GPU_RUNNER=true`, then add `export_smoke_windows` to the `needs:` and `if:` of
both gates in the same change and remove this exception. The Windows contract (same script,
`--target windows`, same negative control) is kept intact for that day.

## CI diet (maintainer approval 2026-11-07)

Owner: repository owner @klausi3D. **Per-merge release builds and duplicate gate runs moved to
nightly; up to one-day detection window for regressions on master accepted.**

- No workflow runs self-hosted work on a push to `master`.
- `release_builds.yml` lost its `pull_request` and branch-`push` triggers. It runs nightly on
  master HEAD, on `v*` tags and on dispatch.
- The duplicate Production Gates `guards` job and the guard phase inside the GPU job are gone.
  The guard phase runs once per PR in the required `agentic-pr-gate`, and in full nightly.
- The path-gated guard self-tests (`run_module_tests.py --guard-self-tests auto`) are skipped on
  PRs whose diff cannot affect them.
- The GPU job is skipped on PRs that change no code. The two slow streaming scenarios are
  skipped on PRs that cannot affect streaming, HLOD or the renderer.

Every one of these runs, unfiltered, in the nightly `baseline_qa.yml`, `release_builds.yml` and
`gaussian_shader_validation.yml` runs on master HEAD. No threshold, baseline or gate predicate
changed. Cost: a regression that only appears when two individually green PRs combine, a
release-packaging or export-smoke regression, or a guard self-test failure that a PR's path gate
skipped is reported by the next nightly instead of on the merge.

Way back: turn on `strict` required checks or the merge queue (every workflow already wires
`merge_group`), or put a lane back on `push`, in a change that updates this record. Layout and
the coverage-move table: `.github/workflows/README.md` ("CI layout") and
[build, test and CI](../reference/build-test-ci.md).

## `cpu_batch.yml` runs branch code on the CPU runner (user decision 2026-12-10)

Trust-boundary use; needs explicit maintainer OK on the introducing PR. `cpu_batch.yml` runs the
code of any branch of this repository on the persistent CPU runner (`ci-cpu-1`, label `cpu`) on
`workflow_dispatch`, without a PR or review. The boundary is write access: only a user who can
dispatch starts it, and anyone who can push a branch decides what it runs. Its hosted `resolve`
job narrows the ref to this repository's code (it refuses `refs/pull/*` and commits no branch
reaches, such as fork-only commits) but is not the boundary itself. Fork PRs cannot reach it (no
`pull_request` trigger; the standard fork guard is carried anyway).

Way back: delete the workflow, or restrict `resolve` to protected branches, in a change that
updates this record.

## `gpu_single.yml` runs branch code on the GPU runner (user decision 2027-01-02)

Trust-boundary use; needs explicit maintainer OK on the introducing PR. On `workflow_dispatch`, one test of any
branch of this repository is built on `ci-cpu-1` and run on `gpu-linux-3080`, without a PR or review. The boundary and
the way back are those of `cpu_batch.yml` above. New here: that runner holds the private scans. The job empties the
variables that name them; that prevents accidents, not a branch that opens their path on purpose.

## `gpu-tests` no longer repeats work of the same commit (2026-12-23)

Took effect with the maintainer's merge of the pull request that added this record. The module
doctest lanes run only in the hosted `cpu-tests` jobs. On PRs the evidence collector skips its
second QA scene run and repeats its runtime scripts once instead of three times. `gpu-tests` does
not start for a PR that changes only guards, Python unit tests or `run_module_tests.py`, nor for a
draft PR; marking the PR ready for review starts it. The world lanes that wait for Baseline QA now
also require that run's GPU job to have succeeded. `gpu-tests` builds with `-O2` and `DEV_ENABLED`
instead of `-O0`.

No threshold, baseline or enforced readiness key changed. Cost: a nondeterministic failure that
needs the third or later repeat, or a defect that shows only in a GPU lane at `-O0`, is no longer
sampled on PRs; the nightly keeps the three repeats and the collector's QA run.

Way back: `RUNTIME_LOOPS`, `SKIP_QA`, `isHostedOnly`, the draft check and `optimize=` in
`baseline_qa.yml`.

## GS-COMBINED-1 editor is built off the GPU runner (2026-12-23)

Took effect with the maintainer's merge of the pull request that added this record. Code of a
non-draft pull request from a branch of this repository also builds on `ci-cpu-1`; before, this
gate built it on the GPU runner. The fork guard and the draft exclusion are the same on both jobs.
The binary is accepted only from the same commit and run and with a matching SHA-256. A
pull-request build uses the object cache that pull requests already wrote (`godotgs-scons-cache`),
never the one the world lanes build from (`godotgs-scons-cache-opt`). No check was dropped.

Way back: move the SCons step back into `gs-combined-1-gpu`, in a change that updates this record.

## Not a relaxation: GS-COMBINED-1 is reported, not required

`gs_combined_1.yml` has the shape a future required GPU status needs: a hosted status job that
`needs:` the guarded build and GPU jobs with `if: ${{ always() }}` as its only condition and fails
closed (`gs_combined_requires_trusted_branch` for a fork PR, `gs_combined_not_run_no_binary` when
the build delivered nothing), so a skipped GPU job can never satisfy the check. It stays reported
until every GS-COMBINED-1 assertion is live. Making it required is a maintainer decision; what must
be true first is in [GitHub settings](github-settings.md).
