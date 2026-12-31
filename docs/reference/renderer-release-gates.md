# Renderer Release Gates

This page defines the release evidence contract for renderer evidence and the
public-alpha gate. The source of truth is
[`renderer_release_gate_manifest.json`](renderer_release_gate_manifest.json);
the checker is `tests/ci/check_renderer_release_gates.py`.

## Predicate

A public alpha is not satisfied by a nightly, a manual workflow choice, a green
advisory report, or a path-filtered subset of renderer checks. Candidate mode
machine-enforces that a candidate declares `release_channel=public-alpha` or
matches a `v*-alpha*` release tag, then passes the manifest predicate:

- a separate operator-supplied issue snapshot is required through
  `--issues-json`; an
  `issue_snapshot` embedded in the candidate evidence bundle is not accepted as
  the candidate issue rows;
- open `priority:P0`, `priority:P1`, and `release blocker` issues in that
  snapshot must be classified as `blocking`, `accepted_alpha_limitation`, or
  `deferred`;
- if the snapshot is open-only, omitted manifest-tracked `blocking` issues must
  be proven closed through candidate evidence `resolved_manifest_issues`;
- any `accepted_alpha_limitation` must have a user-facing entry in
  `docs/development/known-public-alpha-limitations.md`;
- Linux and Windows artifacts, runtime validation, GPU harness output,
  production evidence, benchmark reports, compatibility sources, docs release
  acceptance, and open-world proof must all be present;
- the runtime report, the production evidence summary, the GPU harness report, the
  benchmark report and the open-world proof must also say that their run passed. A
  required artifact that nothing reads is listed with a reason in
  `artifact_requirements.integrity_only_groups` of the manifest. Contract mode fails
  for one that is neither read nor listed;
- missing GPU runner availability, manual inputs, path filters, or advisory
  open-world proof cannot downgrade a public-alpha candidate to pass.

## Public Alpha Checklist

The manifest owns the machine-readable checklist. Public-alpha signoff requires
all blocking rows below to be closed by code, evidence, or an explicit accepted
limitation before candidate mode can pass.

| Gate | Classification | Evidence Required |
| --- | --- | --- |
| #351 route/fallback/stage contracts | Blocking | #351 closed or split to non-alpha follow-up; resident, streaming, and serial route failure-injection tests; candidate benchmark rows include `route_uid`, `stage_statuses`, and `fallback_counters`. |
| #352 GPU resource lifetime | Blocking | #352 closed or split to non-alpha follow-up; GPU/RID accounting fails on retained owned resources; required GPU batches report `rid_leak_bytes=0`. |
| #360 public-alpha acceptance gates | Blocking | Candidate evidence bundle passes `--mode candidate`; issue snapshot classifies every open P0/P1/release-blocker issue; known limitations page contains each accepted alpha limitation. |

Closed umbrella issues #350 and #353 stay closed only because their remaining
release risk is represented by open child blockers and follow-up issues. They
must not be used as evidence that renderer correctness, GPU lifetime, streaming,
or public-alpha acceptance is complete.

## Issue Classifications

`blocking` means the public-alpha candidate fails while the issue remains open.

`accepted_alpha_limitation` means the candidate may pass only when the evidence
bundle points to the canonical known-limitations page and that page explains
user impact, platform/workflow scope, mitigation, and proof that the limitation
does not hide renderer correctness failures.

`deferred` means the issue is explicitly outside the public-alpha gate or is an
external/non-required signal. A deferred issue still needs a rationale and
evidence requirements in the manifest; an unclassified P0/P1 issue is a gate
failure, not an implicit deferral.

## External Status Checks

The local renderer release gate (`tests/ci/check_renderer_release_gates.py`)
reads no GitHub status-check or check-run result. In the manifest,
`external_status_check_policy.branch_protection_required_status_checks` is a
recorded snapshot of `master` branch protection, checked for consistency only:
`_validate_external_status_check_policy` (`check_renderer_release_gates.py:304-350`)
requires each entry to be a non-empty string and rejects a context that is both
required and listed as non-blocking. The `release_candidate_gate` job passes the
script only the candidate evidence bundle, the issues JSON, the expected commit
and the archive digests (`.github/workflows/release_builds.yml:1483-1520`). A
missing or failed `agentic-pr-gate` or `docs-build` result on the released commit therefore does
not fail this gate; those contexts are enforced only by branch protection when a PR
merges into `master`. `required_for_public_alpha` is empty.

As of 2026-10-08, GitHub branch protection for `master` requires two status
checks, `agentic-pr-gate` and `docs-build` (when this policy was written on
2026-05-21 it required none). No other external check is part of this gate.

The qlty GitHub app was uninstalled on 2026-10-15, so `qlty check` no longer
reports, and its issue #369 is closed and no longer in `public_alpha_issue_ledger`.
`external_status_check_policy.non_blocking_checks` still carries a deferred
`qlty check` entry only because `_validate_external_status_check_policy`
(`check_renderer_release_gates.py:348-349`) requires that policy to classify
`qlty check` as required or non-blocking. Dropping that entry needs a change to
the checker and its tests, not to this page.

## Workflow Policy Scope

The contract checker currently validates that required workflow files exist and
contain the required job markers. It does not yet parse GitHub Actions YAML
deeply enough to prove manual-input bypasses, path-filter bypasses, or
open-world advisory-only behavior. Those no-downgrade rules remain documented
review policy in the manifest until a workflow-behavior parser is added.

## Stable Release Candidate Gate

`release_builds.yml` maps a `v*` tag push (and a manual stable dispatch) to
`channel=stable, publish=true`. That publish path is gated by the
`release_candidate_gate` job, which the manifest tracks as a required job marker
for `release_builds.yml` (historically implemented under closed issue #593):

- **No Linux-only stable release.** For the stable/candidate channel the gate
  fails unless both `build_linux` and `build_windows` succeeded, so a Windows
  runner outage blocks a stable publish instead of silently shipping a
  Linux-only release. Nightly prereleases keep the Linux-only tolerance.
- **Recorded exception: the Windows archives are not executed.** The gating export smoke is
  `export_smoke_linux`. `export_smoke_windows` is skipped unless the repository variable
  `GODOTGS_WINDOWS_GPU_RUNNER` is `true` and gates nothing (user decision 2026-11-01; owner,
  reason and retirement path in [recorded relaxations](../governance/recorded-relaxations.md)).
- **No unmatched release files.** `publish_release` sets
  `fail_on_unmatched_files: true` for the stable channel, so a missing asset
  fails the publish rather than shipping a partial release. Nightly keeps the
  relaxed behavior.
- **Candidate validation is required.** For the stable/tag path the gate runs
  `check_renderer_release_gates.py --mode candidate` against a public-alpha
  evidence bundle and **fails closed** when that bundle is absent, so a tag can
  never publish without passing candidate validation. `publish_release` hard
  depends on the gate's success.

**Remaining scoped gap (issue #360).** No CI lane yet produces the public-alpha
candidate evidence bundle (candidate GPU-harness report, benchmark-lane report,
and artifact SHA/commit-parity) and its separate issue snapshot. Until that
pipeline is wired,
the gate fails closed on every real `v*` tag; a maintainer cutting a candidate
must place both files in the runner workspace and point the
`RELEASE_CANDIDATE_EVIDENCE` and `RELEASE_CANDIDATE_ISSUES` repo/environment
variables at different files. Generating the bundle in-workflow so a green
stable tag is self-proving, including live issue acquisition and freshness and
provenance guarantees, is owned by #360.

### Evidence is bound to the commit and to the shipped bytes

Candidate validation on its own only proves the evidence bundle is *internally*
consistent: `--mode candidate` re-hashes the files the bundle points at and
checks them against the bundle's own recorded `godot_binary_commit`. A bundle
produced for an older, fully validated commit stays internally consistent
forever, so without further binding it would authorize publishing a *different*,
never-validated commit's binaries. Three checks close that hole:

1. **Commit binding.** The gate passes `--expected-commit ${{ github.sha }}`.
   The bundle's `commit` must equal the commit being published, exactly.
2. **Built-bytes binding.** The gate downloads the archives `build_linux` and
   `build_windows` produced *in this run*, hashes them, and passes
   `--artifact-sha linux_release_archive=<sha256>` (and the Windows equivalent).
   The bundle must record exactly those digests, so the validated artifact and
   the built artifact are provably the same bytes. The gate also requires each
   published `.sha256` sidecar to describe its archive, and requires the Linux
   `BUILD-INFO.txt` to record the commit being published — the latter applies on
   the nightly channel too, which has no evidence bundle at all.
3. **Shipped-bytes binding.** `publish_release` runs as a separate job that
   re-downloads the artifacts, so the gate never saw what it uploads. The gate
   therefore writes a `release-attestation.json` (commit + sha256 of every file
   it validated) via `tests/ci/release_attestation.py generate`, and
   `publish_release` re-hashes its downloaded payload and requires an exact
   match with `release_attestation.py verify` before it publishes. A missing
   attestation, a changed digest, a missing asset, an unattested extra file, or a
   commit mismatch all fail the publish.
4. **Atomic publish.** `tests/ci/release_publish.py publish` uploads into a
   **draft** release under a staging tag, requires GitHub's view of the draft to
   be exactly the planned asset set (names, state `uploaded`, sizes, digests where
   GitHub reports them, every `.sha256` paired with its archive and every archive
   with its `.sha256`), and only then publishes it under the real tag. A failure
   before that deletes the draft (and a cancelled job's draft is deleted by an
   `if: failure() || cancelled()` step), so an aborted upload leaves every public
   release as it was. Run 47252830978 had published `nightly-20261204` with a
   Windows `.sha256` and without its `.zip`. Re-publishing an existing tag parks the
   old release (turned back into a draft under a parking tag name, assets and git
   tag kept), publishes and verifies the new one, and only then deletes the old
   one; any failure before that restores it.

Together these make the release chain closed: `github.sha` == evidence commit ==
BUILD-INFO commit; evidence artifact digests == digests of the archives built in
this run == digests in the attestation == digests of the bytes uploaded to the
GitHub release.

The contract checker verifies the `release_candidate_gate` job marker is present
but does not parse the job's runtime both-platform / candidate / binding logic;
those specifics remain YAML-level enforcement recorded under
`workflow_policy.workflow_enforced_rules` in the manifest. The binding logic
itself is unit-tested in `tests/ci/test_renderer_release_gates.py`
(`CandidateSupplyChainBindingTests`) and `tests/ci/test_release_attestation.py`.

## Renderer Evidence

The current foundation profile requires the compositor hazard visual gate and
tracks every `[RequiresGPU]` doctest by a checked snapshot. The snapshot is
deliberately strict: adding, renaming, retagging, deleting or rewriting the body
of a GPU test without updating the snapshot fails contract validation.

The snapshot is one line per case in
`docs/reference/renderer_release_gate_requires_gpu_tests.tsv` (path, name, tags,
sha256 of the body with comments and whitespace runs normalized; tab-separated and
sorted). The manifest names the file in `requires_gpu_test_snapshot.rows_file`. A
failure lists the cases that differ; after a deliberate change, regenerate the file
with `python tests/ci/check_renderer_release_gates.py --write-requires-gpu-rows`
and review its diff. Because each PR changes only the lines of its own cases, two
PRs with GPU tests no longer collide on one shared count and hash; their history
is `git log` of the file.

`[Importer][RequiresGPU]` tests remain deferred by TAG: the offscreen GPU
harness does not bootstrap the ResourceLoader/ResourceSaver paths they need.

`[SceneTree][RequiresGPU]` is **no longer** a deferred tag (#329). That corpus
now executes in the `NodeSceneTree`, `WorldSceneTree`,
`RouteBudgetSceneTree`, `KeptGridSceneTree`, `StreamedPromiseSceneTree`, `RecordStorageSceneTree` and `SceneDirectorSceneTree` batches of `tests/ci/run_gpu_harness.py`. Two harness
bugs had kept all 28 cases out of every lane: the runner never registered the
mock `DisplayServer` driver the `[SceneTree]` listener needs (so
`RenderingServerDefault::init()` ran with no DisplayServer and null-dereffed),
and its teardown destroyed the `RenderingDevice` before module uninitialization
freed renderer GPU resources through it.

Individual cases that are genuinely broken are deferred **by name**
(`deferred_test_names_any`) rather than by tag, so a whole family is never
re-deferred to hide a handful of failures.

All three `WorldSceneTree` waivers are now cleared. Two cleared in #685; both were
blocked by the same product defect: `gs_device_utils::safe_submit` left a local
`RenderingDevice` between `submit()` and `sync()`, a state in which every
subsequent device call on that frame — a second submit, a synchronous
`buffer_get_data()`, or any further command recording — runs against an ended
command buffer and draw graph. That produced the recorded
`_capture_instance_count_sync` crash *and* the `VK_ERROR_DEVICE_LOST` the third
waiver was originally attributed to.

The **third** waiver — the resident-quantization "Explicit resident quantization
rejection falls back to the legacy resident path" case (renamed by #1118 to "Explicit
resident route publishes the resident instance contract for quantized data and renders",
which is what it asserts) — cleared in **#745 (#719)**.
Its premise was disproven by instrumenting the published GPU buffers: `max_chunk_splats=1`
is the honest atlas state, and `element_count=0` was the test fixture placing its
atlas splat OFF-SCREEN (x=20, outside the camera frustum), so `depth_compute`
correctly per-splat-culled it — not a renderer/quantization defect. The prior #690
analysis (sort stage never runs on the resident route) was correct *pre-#716*: the
`gpu_culler.cpp` async visible-chunk latch had no synchronous bootstrap and was
clobbered by a stale pre-submit 0 every frame. #716 (#702) fixed that latch, so
post-#716 the sort runs on the resident route and in-frustum content renders. The
one-line fixture fix (in-frustum) yields the module's first `has_rendered_content()==true`
proof under `--gs-gpu-test` (mutation-proven: off-screen → the two render-output
assertions re-fail). It proves the resident quantized path *executes and publishes
rendered content*; pixel-level visual correctness remains the visual-acceptance lane's job. `gs_device_utils` now completes local-device
submissions and settles before blocking readbacks, and
`tests/ci/check_device_submission_contract.py` (headless, in the `--guard-only`
lane) fails on any raw `submit`/`sync`/`buffer_get_data`/`texture_get_data` in
module production code. Note that no shipping configuration reached any of this:
`GaussianSplatManager::get_primary_rendering_device()` returns the MAIN device,
for which the helpers are no-ops — the guard exists because that protection lives
in one function's return value, not in the render path itself. Public-alpha signoff and closure of
#350/#360 require either zero deferred tests or explicit waivers in the manifest
with owner, date, issue URL, product risk, mitigation, and a known-limitations
docs path.

### Every GPU Test Is Accounted For

`tests/ci/test_gpu_harness_deferred_contract.py` (wired into the headless
`run_module_tests.py --guard-only` lane, so it runs on every PR without a GPU)
enforces a total partition of the `[RequiresGPU]` corpus:

| Bucket | Meaning | Where declared |
| --- | --- | --- |
| running | matches a `BatchSpec` filter and is not excluded | `tests/ci/run_gpu_harness.py` |
| deferred | proven broken; has owner, risk, expiry, issue | `deferred_requires_gpu_waivers` |
| backlog | never executed, never triaged | `unbatched_requires_gpu_backlog` |

A waiver is also only as live as its tracking issue (#1165): every
`deferred_requires_gpu_waivers` entry must cite an issue in the guard's pinned
`WAIVER_ISSUES_VERIFIED_OPEN` allowlist (re-verified within
`WAIVER_ISSUE_VERIFICATION_MAX_AGE_DAYS`) and carry an unexpired, offset-bearing
`expires_utc`. A closed tracking issue fails the guard; that is how the #643
waiver outlived its fix by ten weeks.

`running + deferred + backlog` must equal the corpus exactly, and the recorded
`coverage_snapshot` (the waived and backlog counts; the corpus size and the running
count are derived) must match reality. A test in none of the three buckets
fails the guard — that is the #329 defect (a test that executes nowhere and is
written down nowhere) made mechanically impossible to reintroduce.

The backlog is a **ratchet**: entries may only be removed. It exists because
#329 measurement showed the gap is much wider than the 28 `[SceneTree]` cases —
**zero** `[RequiresGPU]` tests execute in any headless lane (every
`MODULE_TEST_FILTERS` lane carries the `*][RequiresGPU]*` exclude), so the GPU
harness is the only place they can run, and most are still in no batch.

> **Match with doctest semantics, never `fnmatch`.** doctest treats only `*` and
> `?` as special; `[tags]` are literal. `fnmatch` reads `[...]` as a character
> class, and since every case name here is bracket-heavy the two disagree badly
> — under `fnmatch` the `Integration`, `OutputCompositor` and `TileRenderer`
> batches appeared to match 0 tests while really matching 2, 3 and 3.
> `check_renderer_release_gates.py:_filter_matches` implements doctest's rule.

Current counts are derived, never hardcoded:

```
python tests/ci/test_gpu_harness_deferred_contract.py --print-summary
```

## Visual And Benchmark Rules

Visual and benchmark evidence is machine-checkable before it becomes release
evidence:

- required GPU batches must match at least one test, parse doctest summaries,
  avoid timeouts, avoid runtime skips unless explicitly allowed, and report zero
  RID leak bytes;
- blocking visual lanes need committed reference PNGs, nonzero captures, all
  expected references matched, and non-null SSIM/PSNR fields;
- benchmark rows used for public alpha need hardware, driver, OS, binary,
  route/stage, fallback, queue-pressure, timing, and proof metadata;
- timeout-written reports fail;
- `gpu_time_frame_ms` can be positive evidence only when GPU timing is available
  and provenance proves the source. Otherwise the row must explicitly mark GPU
  timing as unavailable and use CPU-observed labels.

### What `allow_skips: false` Means (#695)

It does **not** refer to doctest's `N skipped` summary column. That column is
`numTestCases - numTestCasesPassingFilters`: the entire registered test corpus
minus the cases the batch's `--test-case=` filter selected. Every batch selects a
handful of cases out of ~2008, so on a perfectly clean RTX 3090 run the three
required batches report **2007 / 2004 / 2004**. It measures filter reach and is
non-zero by construction.

Gating on it — which the release-candidate validator did until #695 — rejected
every real harness report on every required batch, unconditionally. The check
passed only against fixtures that set `"skipped": 0`, a value the harness cannot
emit for a filtered batch, so `--mode candidate` had never met a real report.

The three things doctest's summary conflates are now separated:

| Situation | Detected by |
| --- | --- |
| Case never started — filter did not select it | benign, not a signal |
| Case carries a `doctest::skip()` decorator | lowers the batch's reported `total`, so `minimum_test_cases` rejects it |
| Case **started and evaluated zero assertions** | `zero_assertion_cases`, from the harness listener |

The third is the real runtime skip: the case early-returned past its checks (a
missing `RenderingServer`, an unmet precondition) and doctest scored it PASSED.
`GsGpuRidLeakListener` in `modules/gaussian_splatting/tests/gs_gpu_test_runner.cpp`
reads `CurrentTestCaseStats::numAssertsCurrentTest` in `test_case_end` and prints
`[GS-GPU][NO-ASSERTS] test=<name>` per offending case, plus one
`[GS-GPU][CASE-ASSERT-AUDIT]` marker per batch. `run_gpu_harness.py` records both
per batch and escalates them for required batches as `hollow_required_cases` /
`case_audit_missing_batches` / `case_audit_mismatch_batches`.

Advisory batches that matched at least one case get the same audit (#906/#907),
with one difference. A zero-assertion case fails the run as
`vacuous_advisory_cases` unless it printed an explicit environment skip
(`GS_ENV_SKIP:` or legacy `Skipping …`, the same detector the headless lanes
use) inside its own doctest output block. Such a case is reported as
`env_skipped_advisory_cases` instead. In a required batch a skipped case still
fails. An advisory batch whose cases evaluated 0 assertions in total fails as
`zero_assertion_advisory_batches`, even when every case skipped explicitly. The
shrink-only, issue-linked `VACUOUS_CASE_ALLOWLIST` is empty.

The audit marker is required to be **present**: the hollow-case signal is carried
by the absence of `NO-ASSERTS` lines, and absence is equally what a binary built
without the listener produces. A required batch that finished and printed a
doctest summary but carries no marker fails closed.

Presence alone is not enough — the marker's **content** is reconciled too. The
line reads `[GS-GPU][CASE-ASSERT-AUDIT] started=N zero_assert=M`, and the
listener increments `M` in the same branch that prints each `NO-ASSERTS` line,
so `M == len(zero_assertion_cases)` holds on intact evidence. `run_gpu_harness.py`
streams each batch's stdout through a bounded 64 KiB **tail** ring buffer, so a
batch that prints enough after its hollow cases loses their per-case lines while
keeping the audit line emitted at run end — leaving the marker present, the case
list empty, and the gate green over a batch its own listener counted as hollow.
Any disagreement between `M` and the number of named cases is therefore a
trimmed-or-malformed condition and fails closed, named as
`case_audit_mismatch_batches` (harness) and as a per-batch
`zero_assert_reported` mismatch (release gate). The reconciliation is the guard,
not the buffer size: growing the buffer moves the threshold without closing the
hole, and the supervisor must stay bounded so a test printing in a tight loop
cannot OOM it.

This is strictly finer than the report-level `zero_assertion_required_batches`
(#692), which fires only when a whole batch asserted nothing. A four-case batch
where three cases early-return and one asserts passes that check and fails this
one.

The current public performance dashboard remains a non-authoritative snapshot
until a complete candidate evidence bundle exists.

## Lifetime Accounting Proof

The `lifetime_accounting_proof` manifest section gates the renderer-lifetime
hazards tracked by #352. It consumes structured `[GS-LIFETIME]` JSON lines
written to stdout by the renderer lifetime-proof fixture (PR #386) and the
orphan-`StringName` CI guard (PR #389). Each scenario emits one self-contained
JSON object after the marker prefix declared in the manifest
(`stdout_marker`, currently `"[GS-LIFETIME] "`).

A passing run reports every required scenario exactly once with `passed=true`,
its scenario-specific byte counter below the manifest threshold, and either a
real orphan-`StringName` delta below the count threshold or the
`advisory_sentinel_value` (`-1`, "not measured this run").

### Required scenarios

| Scenario | Source | Metric (`scenario_metric_fields`) | Byte threshold |
| --- | --- | --- | --- |
| `renderer_instance` | PR #386 fixture | `rd_bytes_leaked` | 4194304 |
| `failed_init` | PR #386 fixture | `rd_bytes_leaked` | 4194304 |
| `scene_director_reload` | PR #386 fixture | `rd_bytes_leaked` (growth) | 262144 |
| `asset_attach_detach` | PR #386 fixture | `rd_bytes_leaked` (growth) | 65536 |
| `stringname_orphans` | PR #389 guard | `stringname_orphan_delta` (advisory) | `stringname_orphans_max=5` |

The advisory counter `stringname_orphan_delta` is reported by every PR #386
scenario as the sentinel `-1` ("not measured this run") and only carries a real
number from the PR #389 scenario. The gate skips the count check when the
sentinel is present, then enforces `stringname_orphans_max` when the
`stringname_orphans` scenario supplies the real delta.

The manifest also declares `advisory_fields_strict_for` — a map from scenario
name to the list of advisory fields that scenario MUST report (even if the
value is the sentinel). This closes a hole where a strict scenario could drop
the advisory field entirely and silently bypass its count threshold; the
`stringname_orphans` scenario is the canonical strict consumer of
`stringname_orphan_delta`.

### Example stdout line

```text
[GS-LIFETIME] {"scenario":"renderer_instance","passed":true,"rd_bytes_leaked":131072,
"rdm_owned_leaked":0,"rdm_tracked_leaked":0,"teardown_sync":true,
"threshold_bytes":4194304,"stringname_orphan_delta":-1,"fail_reason":""}
```

### Running the check

`--mode contract` only validates that the manifest section exists and is
well-formed:

```bash
python3 tests/ci/check_renderer_release_gates.py --mode contract
```

`--mode lifetime` consumes a captured stdout artifact and runs the full
scenario-by-scenario check:

```bash
python3 tests/ci/check_renderer_release_gates.py \
  --mode lifetime \
  --lifetime-stdout artifacts/lifetime_stdout.log
```

### Adding a new scenario

1. Add the scenario name to `required_scenarios` in the manifest section.
2. If the scenario reports a byte counter, register the field name in
   `scenario_metric_fields` and the threshold in `thresholds_bytes`.
3. If the scenario reports a new advisory counter, add the field name to
   `advisory_fields` and the corresponding cap in `thresholds_counts`. The
   validator's advisory-mapping currently routes `stringname_orphan_delta` to
   `stringname_orphans_max`; new advisory fields look up their cap by their own
   name in `thresholds_counts`. If the scenario is the canonical producer of
   that advisory counter (so the field MUST always appear in its entry), also
   list the scenario -> [field] pair under `advisory_fields_strict_for`.
4. Have the producing fixture/guard print `[GS-LIFETIME] {...}` lines that
   include `scenario`, `passed`, `fail_reason`, and the metric/advisory fields
   referenced above.

## CI Hook

Run the direct contract check locally:

```bash
python3 tests/ci/check_renderer_release_gates.py --mode contract
```

CI enforces the same contract through the existing module guard entry point:

```bash
python3 tests/ci/run_module_tests.py --guard-only
```

Candidate release validation requires an evidence bundle and a separate issue
snapshot. The issue snapshot must be supplied through `--issues-json`; the
bundle under audit cannot certify its own blocker set by embedding one:

```bash
python3 tests/ci/check_renderer_release_gates.py \
  --mode candidate \
  --candidate-evidence artifacts/public-alpha/evidence_bundle.json \
  --issues-json artifacts/public-alpha/open_issues.json
```

The operator-supplied issue JSON is intended to come from `gh issue list` or the
GitHub API with labels included. The current gate verifies that it is a separate
file from the evidence bundle, but does not machine-enforce its GitHub
provenance, query completeness, capture time, or freshness; live acquisition
and those stronger guarantees are owned by #360. When the supplied snapshot is
open-only, any manifest-tracked `blocking` issue omitted from it needs explicit
closure proof in `resolved_manifest_issues` inside the evidence bundle. Neither
the deterministic contract check nor candidate mode requires live network
access today.

## Decision record: radix workgroup sizing (#539, 2026-10-13)

- Status: proposed; R3 only because adding the regression cases refreshes the
  manifest's derived `requires_gpu_test_snapshot` and coverage counts.
- Design-change issue: #539 (prefix cost scales with workgroup count) and #634
  (shared-memory product).

RadixSort prefers 512-thread workgroups (`DEFAULT_RADIX_WORKGROUP_SIZE`);
Bitonic and OneSweep keep their fixed 256-thread shaders
(`DEFAULT_WORKGROUP_SIZE`). `RadixSort::is_supported()` and
`RadixSort::initialize()` use 512 and fall back to 256 when the device's
X-dimension, invocation or scatter shared-memory limit requires it, so devices
that ran the old 256 default keep an indirect 64-bit radix sorter. The fallback
stops at 256 because `RenderSortingOrchestrator::initialize_sorting()` already
requires 256-wide compute; an explicit 64 or 128 preference is kept as before. Initialization then rejects a declared capacity
whose group count exceeds the device's X dispatch limit with `ERR_UNAVAILABLE`;
it never truncates records or switches algorithms silently.

Two cases in the required `GpuSorting` batch cover this on a real device, using
test-only ceilings that can only lower the reported limits. The manifest
inventory changes additively (173 to 175 cases, 107 to 109 running); no waiver,
threshold, batch or ratchet is relaxed. NVIDIA measurements do not prove AMD or
Intel behaviour. Rollback: revert the preference, the sizing helper, the
capacity check and the two regression registrations together, then recompute
the inventory.
