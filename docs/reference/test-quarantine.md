# Test quarantine

Production-readiness item C3 / exit criterion G5 (program ledger #458). This
page explains how known-failing module tests are tracked in-repo instead of in
memory, and how the CI harness treats them.

> **Not authoritative.** This page is a human-readable mirror. The authoritative
> source is the JSON manifest [`tests/ci/quarantine_manifest.json`](../../tests/ci/quarantine_manifest.json)
> and the harness logic in `tests/ci/run_module_tests.py`. When this page and the
> JSON/harness disagree, the JSON and harness win. The design rationale lives in
> the ADR [`docs/architecture/adr-test-quarantine-manifest.md`](../architecture/adr-test-quarantine-manifest.md).

## Three non-overlapping homes

There are three separate homes for excluded/known-failing tests. They do not
overlap:

| Test kind | Home | Enforced by |
| --- | --- | --- |
| Headless doctest lanes (`MODULE_TEST_FILTERS` in `run_module_tests.py`) that are known-**failing** | `tests/ci/quarantine_manifest.json` -> `entries` | `_run_quarantine_manifest_guard` + the doctest-lane wiring in `run_module_tests.py` |
| Test cases that match **no lane at all** and therefore never run (issue #520) | `tests/ci/quarantine_manifest.json` -> `unlaned_tests` | `tests/ci/check_test_lane_coverage.py` |
| GPU `[SceneTree]` / `[Importer]` tests deferred because no GPU runner is available (issue #329) | `renderer_release_gate_manifest.json:deferred_requires_gpu_waivers` | `tests/ci/check_renderer_release_gates.py` (its `closure_policy`) |

A headless lane that runs and fails goes in `entries`. A test that no lane ever
selects goes in `unlaned_tests`. A GPU-only test that cannot run in the current
CI environment goes in the release-gate waiver array. Never duplicate an entry
across two of them - they answer different questions ("this fails", "this never
runs", "this cannot run here").

## Status of `entries`: ships empty (Slice 1)

The `entries` array currently ships **empty**. An empty `entries` is
behaviorally inert: no lane is treated as quarantined, and the harness behaves
exactly as it did before the mechanism existed (no gate, lane outcome, or exit
code changes). Populating it is Slice 2 and is individually human-gated (see
below).

`unlaned_tests` is **not** empty - see its own section below.

### The retired prose baseline (#650, measured 2026-08)

Until #650 the module's known-failure baseline existed only as prose in PR
descriptions and issue bodies: "3 known failures". That number was never
checked by anything, and it had already drifted. Measured on a headless
`*GaussianSplatting*` run excluding `[RequiresGPU]`:

| claimed | measured | disposition |
| --- | --- | --- |
| 3 known failures | **1** | 2 were fixed before anyone re-read the prose |

- one was fixed by **#652** (retagged `[Thumbnail][Editor]` / `[Thumbnail][SceneTree]`
  into real lanes),
- one was fixed by **#653 / #655** (the test itself was wrong),
- one **survives**: `[GaussianSplatting][Thumbnail] Generator caches deterministic
  asset+settings keys` fails on its `CHECK(misses >= 2)`, which reports
  `CHECK( 0 >= 2 )` (`modules/gaussian_splatting/tests/test_gaussian_importer.h`;
  re-measured failing 20/20 at `eff00db450c` on 2026-10-01). Tracked in **#814**.
  Fixed in the 2026-12 expiry PR-Q1 (see below): the failure depended on a disk
  cache the previous run had left in the working tree, and the case now runs in the
  strict `Thumbnail [generator]` lane.

**The survivor cannot be enrolled in `entries`.** An entry names a lane in
`MODULE_TEST_FILTERS`, and the harness fails a quarantined lane that does not
actually run and fail (`QUARANTINE-STALE` / `coverage_lost`). No `[Thumbnail]`
lane exists, so the failure runs nowhere and there is no lane to quarantine. The
repo has **no mechanism that makes a known-failing test both RUN and be
tolerated while it is unlaned** - until `[Thumbnail]` gets a lane (#819), its
`unlaned_tests` declaration documents *non-execution*, not
*disposition-of-failure*. That gap is stated here rather than papered over.

## Ratchet: the manifest cannot grow silently

The baseline lives in the **guard**, `tests/ci/test_quarantine_manifest.py`,
never in the manifest the guard checks. A manifest that is its own baseline is
not a ratchet: before #650 a PR could append a quarantine entry, or an 11th
`unlaned_tests` declaration, in a single hunk and go green. (This is the same
hole `tests/ci/test_gpu_harness_deferred_contract.py` closed for
`unbatched_requires_gpu_backlog`; its own comment records why the first attempt,
which read the allowed backlog out of the manifest, was not a ratchet either.)

Both arrays are pinned three ways, because each catches something the others
miss:

| pin | catches |
| --- | --- |
| `QUARANTINE_ENTRIES_MAX`, `UNLANED_MAX_DECLARATIONS`, `UNLANED_MAX_TOTAL_COUNT` | growth in size, including raising an existing `count` by one |
| `QUARANTINE_ENTRIES_BASELINE`, `UNLANED_BASELINE` | additions by **set inclusion** - a same-size swap or a fix-one/add-one trade nets zero and still fails |
| `QUARANTINE_ENTRIES_FINGERPRINT`, `UNLANED_FINGERPRINT` | any edit at all, so a re-pin is a deliberate two-file diff instead of a one-liner |

Both fingerprints hash the **complete objects** - every field of every element,
in the order committed - and both arrays get identical treatment. Two properties
follow deliberately:

- **Totality.** Nothing enumerates field names, so a field added by a future
  schema change is hashed the day it appears. A hash over a hand-listed subset
  of fields is the same class of defect as an invariant guarded by a
  hand-written list. (Round 2 of #650 found the `unlaned_tests` hash covering
  only `test_case` and `count`, so a rewritten `owner`, `reason`, `risk` or
  `expires_utc` - and an `issue_url` swapped between two allowlisted open issues
  - were all invisible. That is the closed-issue orphaning failure in reverse,
  in the guard built to catch it.)
- **Order.** `check_test_lane_coverage.py` attributes stranded cases
  **first-match-wins** (#664), so moving a catch-all above a narrow family
  silently re-attributes cases while every count stays put. Declaration order is
  therefore pinned content, not cosmetics.

Three further pins close the ways a declaration can become permanent without ever
growing the count:

- `MAX_EXPIRY_UTC` - an absolute ceiling on `expires_utc`, on top of the
  relative `EXPIRY_HORIZON_DAYS = 180` rule. The relative horizon alone never
  stops **serial** renewal: a PR could push every expiry out by 179 days
  forever. The ceiling makes each renewal a guard edit. **Raising it needs the
  maintainer's written approval**, recorded as a link to that comment in
  `MAX_EXPIRY_APPROVALS`. The guard rejects a ceiling above the last approved
  one, a link that is not a comment anchor in this repo, and a link reused for
  a second raise. The history is **append-only**: the floor
  (`MAX_EXPIRY_UNAPPROVED_CEILING_UTC`) and the sealed rows are hashed into
  `MAX_EXPIRY_APPROVALS_SEAL`. Appending a row needs no seal edit, but raising
  the floor or deleting, re-dating or replacing a sealed row breaks the seal.
  The guard cannot check offline who wrote the comment, so the reviewer opens
  the link.
- `LANE_DUE_NO_RENEWAL` - declarations the maintainer accepted for **one**
  renewal only (#1123). Each pinned declaration's `expires_utc` is capped at
  `LANE_DUE_DEADLINE_UTC` regardless of `MAX_EXPIRY_UTC`. The deadline may not
  be later than the sealed approval row that granted the renewal. The pin set
  and the deadline are sealed in `LANE_DUE_SEAL`. Pins are permanent: a laned
  declaration's pin is simply inert, so no legitimate change removes one.
- `PATH_B_EXTENSION` - the ten path (b) declarations the 2027-01-13 raise
  (PR-Q4) was approved for, by name. Each is capped at
  `PATH_B_EXTENSION_CEILING_UTC` regardless of `MAX_EXPIRY_UTC`, which may not
  be later than the approval row that granted it; every other declaration is
  capped at `OTHER_DECLARATIONS_CEILING_UTC` (2026-12-30). The pattern set and
  both ceilings are sealed in `PATH_B_EXTENSION_SEAL`, so an eleventh pattern
  fails. The approval rows up to and including the extension's are sealed
  (`MAX_EXPIRY_APPROVALS_SEALED = 3`). Only `unlaned_tests` declarations get
  the extension; an `entries` row under one of the ten names does not.
  **PR-11a-3 must remove the ten declarations.** The guard enforces only the
  date bound (2027-01-13). The approval's other bound, "until the merge of
  PR-11a-3", cannot be checked offline, so the PR-11a-3 reviewer checks that
  the ten declarations are gone. PR-11a-3a removed them (the cases run in the required
  `RoutePipelineSceneTree` GPU batch); the pins stay, inert.

These pins catch single-constant edits. A PR that edits the guard together with
its constants (new seals, a deleted rule) cannot be stopped by any in-repo
check, and authorship of an approval comment cannot be verified mechanically,
because every agent posts as the repo owner's account. For that class, the
defence is review of the diff. See the docstring of
`tests/ci/test_quarantine_manifest.py`.
- `MANIFEST_TOP_LEVEL_KEYS` - the manifest's legitimate homes are pinned, so a
  new top-level array cannot be introduced as a fresh unratcheted place to park
  declarations.

**The ratchet turns one way.** Counts may go DOWN, never UP. Raising any
constant is a review red flag: it means a test was newly stranded, or a new
failure was quarantined, instead of being given a lane.

### Re-pin procedure (SHRINK only)

1. Give the case a lane in `tests/ci/run_module_tests.py` (or a batch in
   `run_gpu_harness.py`) so it actually runs.
2. Delete or lower its declaration in `tests/ci/quarantine_manifest.json`.
3. Re-pin the constants with
   `python tests/ci/test_quarantine_manifest.py --print-fingerprint`.

That tool **prints; it never writes**. It refuses to emit anything when the
current manifest contains a declaration that is not in the pinned baseline, or a
count above its pinned value - decided by set inclusion, not by net totals.
There is no path in this repo that regenerates the pinned block from the current
tree, and deleting the manifest does not bootstrap a fresh one: the guard fails
closed on a missing, unreadable or unparseable manifest.

### Renewal procedure (when declarations near `MAX_EXPIRY_UTC`)

A renewal changes no counts, so it is not a re-pin in the shrink sense. It is
still a deliberate two-file diff, and it is earned per declaration rather than
granted in bulk:

1. **Run every stranded case.** Do not reason about the cases from the manifest.
   Use a module-enabled binary built at the base, run each declaration's exact
   case names (not its wildcard, which also selects laned cases) several times
   under both `--headless --test` and `--gs-gpu-test`, and record **per-case
   assertion counts**. A case that "passes" with 0 assertions, or takes a
   `Skipping` return, did not run. **Compare each case's assertion count across
   the two modes**: a lower count in one mode is a partial early return, not a
   pass (for example, the former `[GPU Memory Stream] Initialization` case
   asserted 1 headless and 4 under `--gs-gpu-test`).
2. **Classify each declaration.** If the cause is fixed (a lane now selects the
   cases and they pass), shrink it with the re-pin procedure above, not a
   renewal. If the cause is live and the issue is OPEN, renew it with a fresh
   reason that carries the evidence date. If the issue is CLOSED but the cause is
   live, reopen it or point the declaration at an OPEN issue, and remove the
   closed one from `ISSUES_VERIFIED_OPEN`. If the test is obsolete, propose
   deleting it in a separate change.
   The issue must own **every** case in the declaration, not one of them: an
   issue that tracks a single failing case closes when that case is fixed and
   strands the rest again.
3. **Get the maintainer's written decision before raising the ceiling.** A
   renewal past `MAX_EXPIRY_UTC` is not a checklist step. Propose the new
   ceiling and the evidence in the PR. Raise `MAX_EXPIRY_UTC` only after the
   maintainer has approved that raise in a comment, and append a
   `(ceiling, comment link)` row to `MAX_EXPIRY_APPROVALS` in the same PR. The
   guard fails without that row. Keep the window short: no further out than the
   shortest window any declaration was originally granted. Record the previous
   value for audit, and refresh `ISSUES_VERIFIED_OPEN_UTC` after re-checking
   every cited issue with `gh issue view`.
4. **A declaration that was already renewed once without lane or fix progress
   is not renewed by default.** At its next expiry it needs an explicit
   maintainer decision: lane it, fix it, delete the test, or accept it again with
   a reason. Declarations whose cases already pass are pinned in
   `LANE_DUE_NO_RENEWAL` and cannot be renewed past their deadline at all.
5. Re-pin `UNLANED_FINGERPRINT` with `--print-fingerprint`. The tool refuses to
   print if the renewal grew or added anything.

### Renewal log

**2026-10-01, expiry 2026-10-15 renewed to 2026-11-30.** Measured at
`origin/master` `eff00db450c` with a `dev_build=yes tests=yes` editor binary
built from that tree: 10 runs per mode, all 83 cases. No declaration's cause
had been fixed, because no lane was added for any family since it was declared,
so all 19 were renewed. The window is 60 days, the shortest any declaration was
originally granted: T4 set 2026-08-16 to 2026-10-15, and #658 granted 88
days. One declaration was re-pointed off a closed issue: `[Integration]*`
moved from #641 to **#1122**, which owns all nine cases (#876 remains the
reference for the one failing case).

The maintainer accepted this renewal **once**, in
[a comment on #1119](https://github.com/klausi3D/godotGS/pull/1119#issuecomment-5935556044),
on three conditions: future ceiling raises need a recorded maintainer approval
(`MAX_EXPIRY_APPROVALS`); `[Integration]*` cites an issue that owns all nine
cases (#1122); and the six proven-green declarations in the first row below
get a lane by **2026-11-30**, not a second renewal (**#1123**, pinned in
`LANE_DUE_NO_RENEWAL`).

What the runs showed matters more than the dates. Laning a family is **not**
the whole fix for most of them:

| state when run | declarations |
| --- | --- |
| all cases pass with real assertions (ready for a lane; due by 2026-11-30, #1123) | `[GeneratePLY]` (unlaned by design so far; #1123 says how to lane it or retire the exclusion), `[NodeSurface][World]`, `[VisualCompare]`, `[RendererSceneCull]`, `Memory validator reset`, `[Importer] ... legacy ImageTexture thumbnails` |
| at least one case **fails** | `[Thumbnail]` (#814), `[GPU Memory Stream]` (`Memory Defragmentation`; see #73), `[Integration]` (#876), `OutputCompositor` (`CopyEffects subsystem unavailable` under the harness) |
| at least one case asserts nothing, even under `--gs-gpu-test` | `[Streaming VRAM]`, `[Integration]` (3 cases), `RenderDeviceManager` (7, silently), `GPUBufferManager` (2, silently), `GPU memory leak detection with renderer lifecycle`, `Phase 1 Integration`, `Debug projection ... golden gradient`, 36 of the 38 `test_renderer_pipeline.h` cases |

The last row is the important one: those cases return early when
`RenderingServer::get_singleton()` is null. That is what `--gs-gpu-test` gives a
case without `[SceneTree]`. Retagging them into a GPU batch would produce a green
batch that asserts nothing. They need a bootstrap that runs them, not only a
filter that selects them. Each declaration's `reason` carries its per-case
numbers.

`[World]` is in no row since #1115. Its failing case had a stale expectation, was
corrected, and now runs in the `WorldSceneTree` GPU batch. The declaration
covers the 2 remaining cases, which pass 20/20. They are not part of the
#1123 lane-due set.

**2026-11-30, expiry 2026-11-30 renewed to 2026-12-30.** Measured at
`origin/master` `02bbfef3f62` with a `dev_build=yes tests=yes` editor binary
built from that tree: 10 runs per mode, all 82 cases, exact case names,
per-case doctest XML. The owner allowed a 30-day renewal for declarations that
are not green or cannot be laned cleanly; the maintainer's written approval is
the last `MAX_EXPIRY_APPROVALS` row. 19 cases left the manifest by **running**,
none by deletion (82 -> 63 cases, 19 -> 12 declarations):

| new home | cases |
| --- | --- |
| `GaussianSplatting [World]` (strict) | the two `[World][SceneTree]` cases and `[NodeSurface][World]`. `World node forwards desired overrides through director submission` had failed since one-route PR-6/PR-7; its expectations now state the HLOD route those PRs made the intended behaviour (auto-tree payload, `RESIDENT` hint, HLOD snapshot), each one as exact as the check it replaces |
| `GaussianSplatting [GeneratePLY]` (strict) | the fixture generator, with `SYNTHETIC_PLY_OUTPUT_DIR` pointed at a fresh temp directory. The lane fails when nothing arrives there or when the generator's default directory (`<binary>/../tests/fixtures`) changes (`LANE_OUTPUT_REDIRECTS` in `run_module_tests.py`) |
| `VisualCompare` (strict) | the three `visual_compare.h` self-tests. The round-trip case now writes its PNG to the OS temp directory and removes it; before, every run left `_gs_visual_compare_selftest.png` in the working directory |
| `RendererSceneCull [Gaussian exemption]` (strict) | the engine-tree case, by exact name |
| `Thumbnail [preview images]`, `Integration [host]`, `GPU Memory Stream [pool allocation]` (strict) | 1 + 5 + 1 cases of still-declared families that passed 20/20 with the same non-zero assertion count in both modes, each by exact name |
| GPU batch `Lifetime` (required) | `Memory validator reset clears all tracked state` |
| GPU batch `RendererPipeline` (required) | the two `test_renderer_pipeline.h` cases that assert without a RenderingServer |

`[GaussianSplatting][Importer][RequiresGPU] GaussianSplatAsset loads legacy
ImageTexture thumbnails` crashed 10/10 under `--gs-gpu-test` at `02bbfef3f62`
(SIGSEGV in `ImageTexture::set_image`, reached from `ResourceLoader::load`). The
cause was the test's bootstrap, not the GPU: loading the legacy fixture creates an
`ImageTexture`, which needs a RenderingServer, and a case without `[SceneTree]`
gets none under `--gs-gpu-test`. Its 2026-10-01 "10/10, 5 assertions" counted only
the assertions before the load. It is retagged `[Importer][SceneTree]` (the test
listener then creates a RenderingServer; a missing one FAILs the case) and runs
20/20 with 10 assertions in the strict `[Importer]` and `[SceneTree]` lanes. Its
`deferred_requires_gpu_waivers` entry and the `Importer` deferred tag are retired.

**2026-12, before the 2026-12-30 expiry (PR-Q1), no renewal.** Measured at
`origin/master` `8a2080f7971` with a `dev_build=yes tests=yes` editor binary: 10
runs per mode, all 62 cases, exact case names, per-case doctest XML. 21 cases
left the manifest by **running** with a non-zero assertion count, none by
deletion and none by renewal (62 -> 41 cases, 12 -> 6 declarations). Most needed
a fix, not only a lane:

| new home | cases and what was wrong |
| --- | --- |
| `Thumbnail [generator]` (strict; was `Thumbnail [preview images]`) | `Generator caches deterministic asset+settings keys` (#814). The generator's disk cache lived under `res://.godot/cache/gaussian_thumbnails`, and under doctest `res://` is the working tree: the first run in a tree passed, every later run read the earlier run's PNGs as disk hits and failed `misses >= 2`. Both generator cases now use a private, emptied cache under `user://` (`ScopedIsolatedThumbnailDiskCache`), so neither reads nor writes the tree |
| `Integration [host]` (strict) | `Route reason labels surface through stats and the HUD and the editor summary` (#876, renamed: the old name had commas, which doctest's filter parser splits on). It expected editor-summary labels of a route the fixture does not set; the summary is built from the same stats the case checks, so it now requires the exact stats label and uid |
| GPU batch `Lifetime` (required) | the 7 `RenderDeviceManager` cases, `GPUBufferManager cleanup frees partial allocations ...`, both `GPU memory leak detection` cases (#907). They asked only the RenderingServer for a device, which `--gs-gpu-test` does not have, and returned silently; they now take a local device from the harness `RenderingDevice` and FAIL without one |
| GPU batch `OutputCompositor` (required) | the two `OutputCompositor` cases (#910), retagged so the batch filter (token before `][RequiresGPU]`) selects them; the untracked-cleanup case now requests the depth test so it runs the compute composite it counts, instead of the CopyEffects blit the harness does not have |
| GPU batch `StreamingPipeline` (required) | the former `[Streaming VRAM]` case (#819); its RenderingServer precondition was unused |
| GPU batch `Integration` | `Memory stream buffer cycling` (#1122) and `Phase 1 Integration - Basic Components` (#910; its sorter-capacity check expected 10000 where BitonicSort rounds to 16384) |
| GPU batch `MemoryStream` | four `[GPU Memory Stream]` cases (#819), retagged `[MemoryStream][RequiresGPU]` |

Wall-clock bounds in the moved cases (`Streaming Performance`, the Phase 1 upload
loop) are reported, not asserted: on the shared runner they measure
the machine (#615/#630). Still declared, each for an owner decision rather than a
renewal: `Memory Defragmentation` (asserts disabled behaviour, #73), `[Integration]
Full pipeline execution with 100K splats` and `Shared submission device ...` (given a
device they FAIL: `TileRenderer::render()` hard-fails the raw gaussian-buffer render
they drive, `tile_instance_buffer_missing`), `GPUBufferManager
allocate_gaussian_buffer flag ...` (its contract cites the deleted painterly path),
`GPU Sorting Performance` (a wall-clock benchmark), `Debug projection ... golden
gradient` and the 35 `test_renderer_pipeline.h` cases (#906).

**PR-Q2, same expiry, no renewal.** 14 more cases left by running (41 -> 27 cases, 6 ->
5 declarations):

| new home | cases and what was wrong |
| --- | --- |
| GPU batch `RendererPipeline` (required) | twelve `test_renderer_pipeline.h` host/cull/sort cases (#906), retagged `[RendererPipeline][SceneTree]` like the #694 cases so the listener gives them a RenderingServer; their precondition skips are FAILs. Four failed once they ran: the telemetry case read the per-frame snapshot without closing a frame; the remap case expected `lod[1]` to carry the remap generation, which #1528 repurposed; the camera-stable case pinned a shortcut the sorter deliberately dropped (`render_sorting_orchestrator.cpp:1251-1258`) and now pins the forced re-sort; the strict-refusal case asserted an empty scratch vector instead of an unwritten payload |
| GPU batch `Integration` | `Full pipeline execution with 100K splats` and `Shared submission device ...` (#1122) draw through the one route on the present target (`gs_test_route_render.h`, C2b) instead of the raw-buffer `TileRenderer::render()` path, with the path (b) check after the warm-up |

**PR-Q3, same expiry, no renewal.** The five render-thread dispatch cases (#906) need no GPU but a
RenderingServer with its own render thread and an enabled render loop, which no runner provides
(the listener's server is single-threaded with the render loop off; `--gs-gpu-test` has none).
`gs_test_threaded_rendering_server.h` builds one (mock DisplayServer, `RenderingServerDefault(true)`,
render loop on) for the duration of a case; the cases are `[GaussianSplatting][RenderThread]`, run
in the strict headless `GaussianSplatting [RenderThread]` lane and FAIL instead of skipping (27 -> 22
cases).

**PR-Q4: one deletion, one one-time extension.** `Resident-selected failure does not pivot into
streaming` is deleted: it checked the "no pivot" property (backend policy `resident`, route not
`COMMON_SKIP_RESIDENT_NOT_FEASIBLE`) only through path (b), which PR-11a-3 deletes, and quarantined
it never ran (0 assertions). Ten path (b) cases with
a property still valid on the one route are declared one by one and extended ONCE to the merge of
PR-11a-3, at most 2027-01-13 (owner rules of 2026-12-06, maintainer approval in
`MAX_EXPIRY_APPROVALS`, [#1640 comment](https://github.com/klausi3D/godotGS/pull/1640#issuecomment-7455010267));
they move onto the route in PR-11a-3, which must name, for each of the ten, the test on the one
route that now covers the surviving behaviour, or document why that behaviour was retired. Every
other declaration keeps 2026-12-30 (21 cases, 14 declarations).

**PR-Q5: seven cases run, three are deleted (owner decisions of 2026-12-06).** Six
`[GaussianSplatting][RequiresGPU]` `test_renderer_pipeline.h` cases are retagged
`[RendererPipeline][SceneTree]` and run in the required `RendererPipeline` GPU batch by exact
phrases; their precondition skips are FAILs. Two moved off routes they no longer reach: the world
static-chunks case builds a streamed world without an HLOD tree (case C2a; its warm-up checks that
this route cannot reach are removed), and the stage-results case (renamed, painterly setter removed)
builds an explicit streaming-not-ready renderer. `GPUBufferManager allocate_gaussian_buffer
allocates the gaussian buffers only when true and keeps the sort buffers` (renamed) runs in the
required `Lifetime` batch. Deleted: `Memory Defragmentation` (`defragment()` deliberately moves
nothing, #73), `GPU Sorting Performance` (a CPU clock does not time GPU passes) and `Streaming
indices validate against buffer capacity` (its counter is never incremented; follow-up #1646).
`Static layout fallback publishes typed validator-aligned diagnostics` stays in the catch-all until
PR-Q6 aligns the two layout validators. 11 cases, 11 declarations: the ten one-time extensions and
the catch-all.

**PR-Q6: the catch-all is empty.** The render orchestrator's PRIMARY static-layout validation now
rejects duplicate source indices with the same reason as the streaming system's own validator
(`remap_source_index_duplicate`), so `Static layout fallback publishes typed validator-aligned
diagnostics` passes on a streamed world without an HLOD tree and runs in the required
`RendererPipeline` batch. `[GaussianSplatting][RequiresGPU] *` is removed. 10 cases, 10
declarations: the ten one-time extensions to 2027-01-13.

#### One-route PR-11a-3a: the ten path (b) cases leave by running

The maintainer extended ten declarations once, to the merge of PR-11a-3 and at the
latest 2027-01-13 (approval on #1640), on the condition that each case either gets a
replacement test on the one route or a documented reason why its behaviour goes. All ten
drew a bare renderer through path (b), the resident direct publisher PR-11a-3 deletes, and
never ran ("Rendering server unavailable", 0 assertions). They now draw a resident world
without a tree (case C2b) on a real present target (`tests/gs_test_route_render.h`), carry
`[RoutePipeline][SceneTree]`, run in the required `RoutePipelineSceneTree` GPU batch, and
each checks that path (b) is not entered after the warm-up. Measured at `86548eb02a5`;
re-derived and re-run on the tree merged with origin/master `5dd86d348ec`. The ten
declarations leave the manifest (10 -> 0 cases, 10 -> 0 declarations; `unlaned_tests` is
empty). `PATH_B_EXTENSION`, its seal and its approval row are not touched: the pins are
permanent and now inert, as the guard expects.

| Case | On the route | Changed, and why |
| --- | --- | --- |
| RenderSceneInstance supports forced CPU sorting | same name | The instance pipeline has no CPU sort. The override used to leave the world blank, silently (#1649). It is now refused explicitly and the view keeps drawing: the case checks the drawn frame, `sort_force_cpu_refused_reason`, the refusal count and `sort_effective_mode = gpu`, against a control run without the override. |
| Production metrics contract and perf gate reporting | same name (route), plus `Streaming tier caps reach the chunk-streaming route (C2a)` | The `streaming_*` tier caps are not applied on the one route (#1613), so that half moved to a streamed world on the chunk route (until PR-13). There the upload cap holds; the VRAM-budget half does not hold on either route, because the instance-pipeline streaming bootstrap replaces the tier budget with a runtime override (#1651). It is not asserted. |
| Production metrics validation marks diagnostics-disabled mode | same name | Unchanged predicates. |
| Raster path eligibility follows viewport output format | `Raster output is the storage RGBA8 for LDR and HDR views and both present` | "An HDR target never takes the compute raster" does not hold on the route: its raster stage never sees the view's colour format (the target format comes from the `render_for_view()` override or the RGBA8 default), and `_resolve_compute_friendly_raster_format` (`render_pipeline_stages.cpp`) maps every format to the storage RGBA8. The case checks that an LDR and an HDR view both draw and present through it. The format rule (an sRGB/BGRA output takes the fragment path, #643) is the host case `[TileRenderer] Only a storage-compatible output format can take the compute raster (#643)`. |
| Final output copies between targets | same name | Measured with a known pattern: the return value (pixels written) and `was_last_viewport_copy_successful()` (the whole source copied) describe the same copy, and both of the old statements hold. A target in another format needs `CopyEffects`, which the harness lacks (#1650), so the targets have the final output's format; a refused copy (no `CAN_COPY_TO`) is the negative control. |
| Tile renderer composites into viewport render buffers | same name | The composite happens inside the route frame. `commit_to_render_buffers()` only clears flags nobody reads (#1652), so "the commit grows the blit variants" is not asserted. |
| Scene composite keeps strict depth policy when cached depth is missing | same name | Unchanged predicates. |
| Scene composite depth-test targets the presented viewport texture when scaling is disabled | same name | Unchanged predicates. |
| Scene composite depth-test preserves the pipeline target when viewport scaling is active | same name | The routing is checked in full (the internal target, internal size different from the target size). The completed copy is not: it needs `CopyEffects` for the scratch fill of the internal texture, which the harness lacks (#1650); the case checks the attempted copy at the internal size. |
| Debug projection output matches golden gradient | same name | Unchanged gradient and tolerance, read back from the presented target. The painterly setter is gone (painterly is refused renderer-wide). |

#### #1763: cases removed with the classes they tested

The log entries above are kept as written. Since #1763 removed `GaussianMemoryStream`,
`StreamingPipeline` and `GPUBufferManager` (no product code created them), the cases that
tested those classes are deleted, not laned or excused: every `[GPU Memory Stream]` and
`[MemoryStream]` case, `GPU Memory Streaming` and `GPU Memory Streaming Performance`
(test_gpu_streaming.h), the three `[Streaming Pipeline]` cases that drove the script
`StreamingPipeline` class, both `GPUBufferManager` cases, `Memory stream buffer cycling`
and `Phase 1 Integration - Basic Components`. With them went the strict
`GPU Memory Stream [pool allocation]` lane, the advisory `GPU Memory Stream` lane
(`*Triple Buffering*`, #1337), the `MemoryStream` GPU batch, the `Streaming` batch's
exclude and its `deferred_requires_gpu_waivers` entry (#917). The quarantine manifest
declared none of them, so its counts do not move.

### Tracking-issue liveness, checked offline

Every `issue_url` in either array must reference an issue that a human has
verified **OPEN**, listed in `ISSUES_VERIFIED_OPEN` in the guard. A declaration
whose tracking issue has been closed is a **silent expiry**: the work stops
being tracked while the declaration still looks blessed.

This is not hypothetical. #650 found that **9 of the 10** `unlaned_tests`
declarations pointed at closed issues - eight at **#520** and the 59-case
`[RequiresGPU]` catch-all at **#329** - and nothing had noticed, because nothing
had ever checked. They were re-pointed at live successors (#819, #820, #814).

It happened again, and the allowlist did not catch it. **#641** was closed on
2026-08-27 while the nine-case `[Integration]*` declaration still cited it, and
the guard stayed green for five weeks because `ISSUES_VERIFIED_OPEN` still
listed it. An offline allowlist can only notice a closed issue when a person
re-checks it, and nobody re-checks until the next renewal. The 2026-10-01
renewal removed #641 and re-pointed the declaration at **#1122**, filed to own
all nine of its cases. Pointing it at #876, which tracks only the one failing
case, would have repeated the #641 shape when #876 closes.

The check is deliberately **offline**. A guard that needs the GitHub API is a
guard that fails when the API does, and CI would then block on rate limits or
fail open. The allowlist is fail-closed in the useful direction: an issue nobody
has verified is rejected, so pointing a declaration at a new tracking issue is a
deliberate two-file diff. `ISSUES_VERIFIED_OPEN_UTC` plus
`ISSUE_VERIFICATION_MAX_AGE_DAYS` bound how stale that human verification may
get; the horizon sits later than `MAX_EXPIRY_UTC`, so re-checking issue state
falls due as part of the renewal every declaration already needs.

### Per-declaration content rules

Field *presence* was already checked; presence is not hygiene. Both arrays are
additionally checked for: a `reason` under 40 characters or consisting of a
placeholder token (`TODO` / `TBD` / `FIXME` / `N/A` / `unknown` / `none` / ...);
an `issue_url` outside `https://github.com/klausi3D/godotGS/issues/<number>`; an
`expires_utc` in the past, beyond the 180-day horizon, or beyond
`MAX_EXPIRY_UTC`; a `risk` outside `{R0, R1, R2, R3}`; and, for `entries` only,
a `base_sha_proven_failing` that is not exactly 40 lowercase hex characters.

## Schema

Each object in `entries` describes one quarantined lane.

| Field | Required | Meaning |
| --- | --- | --- |
| `lane` | yes | Must equal a lane name in `MODULE_TEST_FILTERS` (e.g. `GaussianSplatting [Synthetic]`). The guard rejects unknown lanes. A lane may appear in more than one entry (see below). |
| `reason` | yes | Short human explanation of the failure. |
| `issue_url` | yes | Link to the tracking issue for the failure. |
| `base_sha_proven_failing` | yes | The base commit SHA on which the failure was reproduced (charter section 2.7). |
| `owner` | yes | Who owns getting the lane back to green. |
| `risk` | yes | Risk class of the quarantined area (e.g. `R3`). |
| `expires_utc` | yes | ISO-8601 UTC timestamp. The guard fails once this is in the past, forcing re-verification or removal. |
| `test_case` | yes | Doctest-style wildcard (`*` and `?` only; use `*...*` for a substring) matched against the failing doctest case name(s). A lane bundles many cases, so this narrows the quarantine to the specific known failure - only a failure whose case name matches is tolerated; any other case failing in the same lane fails the run. Required. (On a whole-lane crash the match cannot be applied - see below.) |
| `mitigation` | no | Optional note on interim mitigation. |

`schema_version` at the top level must be `1`.

## `unlaned_tests` - tests that match no lane (#520)

`tests/ci/check_test_lane_coverage.py` parses every `TEST_CASE` name out of the
test sources, imports the lane definitions from `run_module_tests.py`
(`MODULE_TEST_FILTERS`) and `run_gpu_harness.py` (`BATCHES`), and fails when a
registered case matches **none** of them.

`REQUIRES_RD_TEST_FILTERS` is deliberately not counted as coverage: the runner
only appends that lane under `--gpu`/`GS_RUN_GPU_TESTS=1`, which the blocking
workflow does not pass, and it is `strict=False` regardless. It is a catalogue,
not a lane, so crediting it would report coverage that does not exist. Such a
case compiles, links and registers, but no lane ever selects it: it can never
run and can never fail CI.

Both sides are derived, never transcribed. #520 catalogued three stranded
families by hand and missed a fourth (`[World]`) that existed at filing time; a
hand-maintained list is the same class of artifact as the bug.

Matching uses **doctest's** wildcard semantics, ported from
`thirdparty/doctest/doctest.h` (`wildcmp`): only `*` and `?` are special, `[` and
`]` are literal, and matching is case-insensitive because doctest's
`case_sensitive` option defaults to false. Python's `fnmatch` treats `[...]` as a
character class and answers a different question - an `fnmatch`-based lane audit
is unreliable.

| Field | Required | Meaning |
| --- | --- | --- |
| `test_case` | yes | Doctest-style wildcard matched against stranded case names. Keep it as narrow as the family allows. |
| `count` | yes | Exactly how many stranded cases this declaration covers. Family wildcards are open-ended, so without a count a brand-new stranded case joining an already-declared family would pass silently — the declaration would amnesty tests written long after anyone agreed to it. |
| `reason` | yes | Why these cases have no lane, and what it would take to give them one. |
| `issue_url` | yes | Tracking issue. |
| `owner` | yes | Who owns getting them laned. |
| `expires_utc` | yes | ISO-8601 UTC. The guard fails once this is in the past. |
| `risk` | no | Risk class, for consistency with `entries`. |

Declarations are verified in **both** directions and on the count: an entry
matching zero stranded cases fails as stale; an entry matching **more** than it
declares fails, naming the newcomer; an entry matching **fewer** fails with an
instruction to lower the count so the slack cannot be reoccupied. The list can
neither rot into a permanent amnesty nor quietly widen.

### Strict-coverage contracts - a promotion cannot quietly unwind (#846)

Reaching *a* lane is not the same as reaching a lane that can fail CI. Promoting
a corpus out of the advisory `[untagged]` safety net takes **two** coupled edits
in `run_module_tests.py` - the tag joins `HEADLESS_GAUSSIAN_SCOPED_TAGS`, and a
`strict=True` lane joins `MODULE_TEST_FILTERS`. Undo **both** and every case
falls back to the advisory net; retag **some** of the cases and those fall back
while the strict lane stays green and non-empty. Neither shape strands anything,
so neither is caught by the check above.

`STRICT_COVERAGE_CONTRACTS` in `check_test_lane_coverage.py` gates the property
directly: for each declared corpus - named by its source file(s) **and** by a tag
pattern - every case must be executed by at least one lane whose `strict` flag is
true. The cases are derived from the sources and the lanes from
`MODULE_TEST_FILTERS`, so no case list or lane list is maintained by hand; the
only thing written down is which corpora are load-bearing, which is exactly the
fact a tree that has already lost the lane can no longer tell you.

Both keys must match at least one case **on their own**. That is deliberate: a
contract whose file was renamed, or whose tag was misspelled, would otherwise
enumerate nothing, find nothing uncovered, and pass. An empty
`STRICT_COVERAGE_CONTRACTS` fails for the same reason. Measured on PR #850, all
four undo shapes are red - deleting both halves (11 uncovered), retagging four
cases (4 uncovered, in either the new-tag or dropped-tag form), and flipping the
lane's `strict` flag to `False` (11 uncovered) - while all four are green without
the contract.

### What the guard does not check

It does not fail on cases outside a strict-coverage contract that reach only a
**non-strict** lane. 381 of 856 registered cases reach no strict module lane and
no GPU batch, most of them legitimately (GPU harness, advisory safety nets).
Gating that globally would demand hundreds of declarations, turning this manifest
into the rubber stamp it exists to prevent. The number is printed on every run so
it stays visible, and the contracts above are how it is ratcheted deliberately,
one corpus at a time.

It also does not detect a case that matches a lane and then early-returns past
every assertion. That is vacuity, not stranding - a different defect that no lane
configuration can see.

### Multiple entries per lane

A single lane bundles many doctest cases, so it may need to quarantine more than
one known failure. **Multiple entries may share the same `lane`, one per approved
`test_case`.** The guard allows repeated lanes and rejects only an exact-duplicate
`(lane, test_case)` pair. At runtime a lane's **approved patterns are the union**
of the `test_case` globs across all of its entries: a runnable failure is
tolerated only if every failing case matches at least one approved pattern, and
any failing case matching none fails the run. (One entry per lane is the common
case and behaves exactly as before.)

## Harness semantics (no gate weakened)

The quarantine mechanism is purely additive. It never makes a passing lane fail
into success, and it never silences a lane that is not in the manifest.

A quarantine entry is honored **only when the lane actually ran and failed a
real test**. The harness tolerates only a genuine failure signal (a
nonzero/crash exit, or a doctest summary with failed tests or assertions);
every other exit-0 result fails, so a stale or misconfigured entry cannot hide.

- **Lane absent from the manifest:** today's exact behavior. Strict lanes still
  block; advisory lanes still advise.
- **Quarantined lane that RAN and reported per-case failures** (a doctest summary
  with failed tests or assertions): the failing doctest case names are extracted
  and matched against the lane's **approved patterns** (the union of `test_case`
  globs across all of the lane's entries). The failure is tolerated **only if
  every failing case matches at least one approved pattern**:
  `[module-tests][QUARANTINE] '<lane>' failed as expected in matched case(s) [...] (matched patterns [...], issue <url>); tolerating.`
  If any **other** case failed in the same lane (matching none of the approved
  patterns), that is a new regression and the run fails:
  `[module-tests][QUARANTINE-UNEXPECTED] '<lane>' quarantines patterns [...] but other case(s) failed: [...]; new regression - failing (issue <url>).`
  If failures are reported but no failing case name can be parsed, the run fails
  closed (the failure cannot be confirmed to be the quarantined one):
  `[module-tests][QUARANTINE-UNVERIFIED] ...`. Tolerated runs increment
  `quarantined_failing` (surfaced in the totals line).
  When a multi-entry lane IS tolerated, any entry whose `test_case` matched **no**
  current failing case is surfaced as a **WARN** (the lane is still tolerated - rc
  unchanged):
  `[module-tests][QUARANTINE-STALE-ENTRY] lane '<lane>' entry for test_case '<pattern>' matched no current failing case (fixed, or did not run this run); review/remove (issue <url>).`
  This prompts a human to re-verify or remove the entry so a fixed quarantine
  cannot silently re-tolerate a future regression of that case. It is a WARN, not
  a hard fail, because the harness cannot distinguish "fixed" from "did not run
  this pass" (env-skipped / filtered) without parsing passed-case names; the
  `expires_utc` field remains the hard backstop that forces re-verification.
  A quarantine tolerates ONLY its exact known failure, never a NEW skipped test:
  if a matched-failure lane ALSO printed a `Skipping test - ...` marker, the same
  strict-CI skipped-marker policy that applies to non-quarantined lanes applies
  here and the run fails:
  `[module-tests][QUARANTINE-UNEXPECTED] '<lane>' is quarantined but introduced newly skipped coverage (N skipped marker(s)) in strict CI - failing (issue <url>).`
  When a lane IS tolerated, its skipped-marker counts are still folded into the
  totals (`lanes_with_skips` / `skipped_markers`) so newly-skipped coverage is
  never hidden behind the quarantine.
- **Quarantined lane that CRASHED** (nonzero exit with no per-case doctest
  summary): a crash takes down the whole lane, so per-case matching is impossible
  and the lane is tolerated as a whole:
  `[module-tests][QUARANTINE] '<lane>' crashed as expected (no per-case doctest summary; tolerating the whole lane ...).`
  **Limitation:** a crash-quarantine can mask a NEW crash in the same lane until
  the entry expires. Mitigate by targeting the **narrowest possible lane filter**
  so the tolerated blast radius is minimal. (BDD `SCENARIO` cases, whose name
  doctest prints without a `TEST CASE:` prefix, are named positionally from the
  test-start header, so a scenario failure is matched against the approved
  `test_case` patterns like any other case instead of inheriting the previously
  named one. A failure that still cannot be named leaves the result unparseable,
  which fails closed rather than being silently tolerated.)
- **Quarantined lane that PASSES with real executed coverage:** the run fails
  (anti-rot), **regardless of the process exit code**. The doctest summary is
  authoritative about what ran, so an all-pass summary means the tracked failure
  is gone:
  `[module-tests][QUARANTINE-STALE] '<lane>' is quarantined but PASSED - delete its manifest entry (issue <url>).`
  If the tests all pass but the process then exits nonzero (a teardown/harness
  crash after the tests), that is a stale quarantine *and* a new crash - both
  reasons to fail:
  `[module-tests][QUARANTINE-STALE] '<lane>' passed all tests (nonzero exit indicates a teardown/harness failure) - delete the entry / investigate the crash (issue <url>).`
  A quarantine entry cannot outlive the failure it tracks.
- **Quarantined lane that exits 0 with zero executed coverage** (its filter no
  longer matches any test after a rename/removal): the run fails - the entry is
  stale/misconfigured and lost its coverage, so it is not mistaken for an
  expected failure:
  `[module-tests][QUARANTINE] '<lane>' is quarantined but exercised no failing test (0 coverage; stale/misconfigured entry) - failing (issue <url>).`
- **Quarantined lane that exits 0 with no doctest summary at all:** treated as a
  harness error, not an expected failure, and the run fails. This prevents a
  silently broken harness from masquerading as a tolerated failure.
- **Schema guard:** runs in the fast `--guard-only` lane. It fails on a missing
  required field, an unknown `lane`, or a past `expires_utc`, and then runs the
  mechanism's own unit test (`tests/ci/test_quarantine_manifest.py`) so the
  tolerate / stale / coverage-lost / harness-error logic is exercised in CI. An
  empty manifest passes trivially.

## Adding an entry (Slice 2 - human-gated)

Every quarantine entry is an individually human-approved decision (charter section 6).
Agents may draft entries but never self-approve. Before an entry is added:

1. Reproduce the failure and record the exact `base_sha_proven_failing`.
2. Open a tracking issue and put its URL in `issue_url`.
3. Fill every required field, set a bounded `expires_utc`, and get explicit
   owner approval.
4. Set `test_case` to the narrowest wildcard that matches the known failing
   case(s) and nothing else, so a new failure elsewhere in the lane still fails
   the run. If the failure is a whole-lane crash (no per-case granularity),
   choose the narrowest `lane` filter available to bound what the entry masks.

Removing an entry is expected as soon as the underlying failure is fixed; the
stale-pass check will fail the build if a fixed lane is left quarantined.
