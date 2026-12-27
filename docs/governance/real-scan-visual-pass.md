# Real-Scan Visual Pass

The procedure, evidence-bundle format, location and signer field for the **editor
component** of the human visual pass required by the
[release acceptance bar](release-acceptance-bar.md) for the public alpha and for
v1.0 (§6, §9, §10). This component alone does not discharge the release-wide gate. Tracked as
[#1012](https://github.com/klausi3D/godotGS/issues/1012).

> **Status: not yet executed.** The policy decisions this page needed were made on
> 2026-09-27 by the coordinator, on the maintainer's delegation. They are recorded in
> [Decisions](#decisions) at the end. The corridor-builder blocker
> [#1075](https://github.com/klausi3D/godotGS/issues/1075) was fixed by
> [#1080](https://github.com/klausi3D/godotGS/pull/1080). **C7 (streaming) still
> requires its corridor capture and load/eviction proofs, and an observable chunk
> lifecycle signal that the current release-editor API does not provide.** C7's
> identity proof is pending separate instrumentation in
> [#1152](https://github.com/klausi3D/godotGS/issues/1152); its full procedure is not
> executable against the current signed editor. An incomplete pass
> cannot reach `ACCEPT_EDITOR` and is evidence, not a component sign-off.
> **Scope decided by the maintainer, 2026-10-04: editor component only.**
> Export visual acceptance remains **OPEN**, not waived. Archive provenance alone
> does not prove real-scan rendering in an exported game. This procedure cannot
> yield release-wide `ACCEPT` or discharge the export part of the visual gate.

## What the pass is, and what it is not

Synthetic CI fixtures (2k to 30k splats) keep their regression role, but they do not
support the claim that the product looks right. GPU-001 was absent under production
defaults while every counter reported success, and a QA pin masked it (#903, #921). The
pass puts **the maintainer's eyes on real-scan content, rendered by release-built bytes of
the candidate commit**, across the alpha envelope (bar §10.1). There are two stated
exceptions: streaming (C7) runs on synthetic content, and until #1085 the signed bytes are
a pre-tag build of the commit, not the published bytes.

- It is a **human judgement**. Bar §9 lists it under "human-signed", not machine-checked.
  No green lane, script exit code or agent assertion can stand in for the signature.
- It does **not** replace automated pixel coverage. An FSR2 row in
  `qa_composite_production_defaults.gd` is separate work. Neither substitutes for the
  other.
- Its successful disposition is `ACCEPT_EDITOR`, not release `ACCEPT`.
  The maintainer explicitly left export acceptance open; separate required export
  coverage and its evidence must be established before release-wide sign-off.
- It does **not** feed the candidate gate today. The gate's ten artifact groups
  (bar §9.1) do not include this bundle, so a missing or failed pass does not stop a
  tag mechanically. Holding the release for it is a human obligation.

## Prerequisites (recorded, not assumed)

Every item below is **written into the bundle**. A value that is not written down counts
as not controlled.

1. **The candidate comes from the release, not a local build.** Download the Windows
   editor archive, the export-template archive and their `.sha256` sidecars from the
   candidate release, and check each archive against its sidecar. Record:
   - the `sha256` of each archive;
   - the `commit=` line of the editor archive's own `BUILD-INFO.txt`, which is packed
     into the zip (`.github/workflows/release_builds.yml:775-792`);
   - the commit the release tag points to (`git rev-list -n 1 <tag>`).

   The editor commit and the candidate commit must match. Until #1085, the candidate
   commit is the pre-tag run's commit (see below); after tagging, the tag must point to
   that same commit.

   **The export template carries no commit record of its own.** The template zip holds
   only the two executables (`release_builds.yml:979`), and its
   `EXPORT-TEMPLATE-INFO.txt` is not a release asset (`:962-979`, and the publish list
   at `:1718-1725`). For a **published** release, the publish step binds the commit: it
   refuses a template whose info commit differs from the commit being published
   (`:1449-1457`). That step runs only when the run publishes (`:1288-1291`), so it does
   **not** cover a non-publishing pre-tag `workflow_dispatch` run. For the pre-tag
   candidate, take `EXPORT-TEMPLATE-INFO.txt` from that run's export-template workflow
   artifact, which does contain it (`:994-1001`). Record its `commit=` value, which must
   equal `candidate_commit`, together with the template's `sha256` checked against its
   sidecar. Do not look for a template `BUILD-INFO.txt`, because none exists.

   A pass run on a local build says nothing about the bytes a user downloads.

   **Archive verification is not execution evidence.** Each capture records its
   `execution_target`: `editor` or `exported_game`. Running the scenes in the candidate
   editor covers editor bytes only; downloading and hashing the export template does
   not cover its rendering. The workflow's exported synthetic-cube smoke does not
   supply real-scan appearance proof. The maintainer chose the narrower editor
   component sign-off on 2026-10-04. Required export configurations and their
   separate acceptance remain open; there is no implicit template visual `PASS`
   or release-gate waiver.

   **The current release workflow publishes before any pass can run.** Every `v*` tag
   maps to a stable, non-prerelease publish (`release_builds.yml:183-188`), and the
   release is created with `draft: false` (`:1700`). There is no hold point between the
   build and the publish. So until a draft or candidate promotion step exists (#1085),
   the pass runs **before tagging**, on the workflow artifacts of a `workflow_dispatch`
   or nightly run of the **exact candidate commit**. The tag build is then a rebuild of
   the same commit, not the same bytes. The signed bundle records the pre-tag run in
   `candidate.pre_tag_run` (run id, commit and artifact hashes) and leaves `release_tag`
   and `tag_commit` `null`. After tagging, one follow-up commit fills both in, and
   `tag_commit` must equal the pre-tag commit; if it does not, the sign-off does not
   apply. The proof boundary says that the signed bytes and the published bytes are two
   builds of one commit.
2. **Real-scan assets, referenced by hash and never committed.** For each source `.ply`,
   record its file name, `sha256`, splat count, and where a reviewer can obtain it:

   | Role | File | Splats | SHA-256 |
   | --- | --- | --- | --- |
   | Primary: at least 1M splats, so that the dialog route's import cap and the node cap bind | `baum-mit-wiese2.ply` (1,984,001,532 bytes) | 8,000,000 | `75eb67b5fa25bc957cb3ecafecf365de3acd8de4b3dc84f3993fa3ea8c197908` |
   | Small-scene control | `holzbank-clean.ply` (62,578,379 bytes) | 252,326 | `86416da54b70832b0e474ff61175d1df30f8726267da25d58762179eb35b40e8` |

   Both come from the maintainer's GrandmasHouse capture library (`assets/ply/`).
   The coordinator named `holzbank-clean.ply` as an own capture, on the maintainer's
   behalf. `baum-mit-wiese2.ply` is the largest standard 3DGS scan in that library (62
   properties per splat, SH degree 3). It is a **maintainer-confirmed own scan,
   2026-09-27**, cleared to be referenced as the release asset. The splat counts are the
   PLY headers'
   `element vertex` values. The hashes were taken on 2026-09-27.

   The bundle gives the obtain-from location. The assets themselves stay outside the
   repository.
3. **Both import routes, stated.** Every node-route configuration runs **once per import
   route**, and the bundle labels each run, for example `C1-auto` and `C1-dialog`. The
   defaults depend on the route:
   - **Automatic import** (Godot's import on file drop) uses preset index 0, which is
     `ultra` (`modules/gaussian_splatting/io/gaussian_import_preset.cpp:8-19`):
     `max_splats = 0`, `density_multiplier = 1.0`, so no import cap applies.
   - **The import dialog** preselects the `desktop` preset
     (`modules/gaussian_splatting/editor/gaussian_import_dialog.cpp:973-976`):
     `max_splats = 750000`, `density_multiplier = 0.7`.
   - A `GaussianSplatNode3D` at its Balanced quality preset caps `max_splat_count` at
     500,000 (`modules/gaussian_splatting/nodes/gaussian_splat_node_helpers.cpp:1680-1682`).

   **On the automatic route, the node cap does not bind.** An asset imported with
   `max_splats = 0` and `density_multiplier` of 1.0 or more is treated as requesting
   full fidelity (`renderer/gaussian_splat_renderer.cpp:127-134`), and
   `build_runtime_fidelity_policy()` then budgets the asset's whole count instead of the
   node's `max_splat_count` (`:1617-1622`). So every `*-auto` run of the primary asset
   is budgeted at all 8,000,000 splats, not 500,000. The signer should read memory and
   overflow behaviour on those runs with that in mind.

   For each run, record the preset id, `max_splats`, `density_multiplier`, the imported
   splat count, the node quality preset, the **effective runtime budget**, and the
   **visible splat count the renderer reported**.
4. **Machine.** Record the OS and build, the GPU model, the driver version, the rendering
   driver and API version, and the output resolution, which is 1920×1080. **One Windows
   machine with one NVIDIA GPU is enough for the alpha.** That is a single-vendor blind
   spot, and the bundle's proof boundary has to say so (see below).
5. **Shipped composite defaults.** Every configuration runs at
   `rendering/gaussian_splatting/composite/depth_test = true`, the registered default
   (`modules/gaussian_splatting/core/gaussian_splat_manager.cpp:998`). Record any project
   setting that differs from its registered default. A difference that is not recorded
   invalidates the run.

## Configurations

All configurations use Forward+ and a single view (bar §10.1).

| # | Route | Configuration | What it checks |
| --- | --- | --- | --- |
| C1 | Node | Scale 1.0, no upscaler, no TAA | The baseline appearance claim. |
| C2 | Node | Bilinear, scale 0.75 | The GPU-001 defect configuration (#921). |
| C3 | Node | FSR2, scale 1.0, a 28-frame burst with the camera moving | The bar's required FSR2 motion-ghosting check (§6). |
| C4 | Node | TAA on, scale 1.0, a 28-frame burst with the camera moving | The second temporal consumer. |
| C5 | Node | An opaque mesh standing inside the splat cloud | Depth interleaving and the composite occlusion claim. |
| C6 | World | `GaussianSplatWorld3D` with a resident payload, scale 1.0, and one live swap from payload A to a different payload B during the run | The world route, which is in the alpha envelope (§10.1). |
| C7 | Streaming | `GaussianSplatWorld3D` streaming the open-world corridor world (`open_world_corridor_20m`), with a camera path that crosses chunk boundaries so chunks load **and evict**, then returns to an identified evicted region and captures it after reload | Streaming open worlds, which stay in the alpha envelope. Required for the alpha pass. |
| C8 | Node | C1's camera with the exhibition recipe | The bar's required exhibition-recipe check (§6). |
| C9 | Multi-node | **v1.0 only.** Several `GaussianSplatNode3D` instances of the primary and control assets in one scene, with overlapping screen coverage and one opaque mesh between them | The multi-node scope that the v1.0 envelope adds (bar §5). It is not run for an alpha pass. |

Notes on individual rows:

- **C1-C5 and C8 use the primary scan on both import routes.** Each required run
  uses `baum-mit-wiese2.ply`, identified by the primary SHA-256 above, not merely
  listed elsewhere in the bundle. The small-scene control may supply additional
  labelled diagnostic runs, but does not replace any of these primary runs.
- **C6 and C7 use the same node but require different backends.**
  `rendering/gaussian_splatting/streaming/route_policy`
  defaults to `1` (streaming) and applies to world submissions only
  (`gaussian_splat_manager.cpp:1005-1008`). A direct `GaussianSplatNode3D` always
  registers as resident. Only uncompressed worlds without the resident-payload flag
  are file-backed streamable payloads; explicit resident-uncompressed and compressed
  worlds remain resident (see [streaming](../features/streaming.md#source-residency-model)).
  CPU payload residency alone does not prove which GPU backend was selected.
  Record numeric `route_policy` from its project setting; record
  `selected_route_backend`, `payload_mode` and `payload_streamable` from
  `GaussianSplatRenderer.get_render_stats()` (whose `requested_route_policy` is a
  string token, not the numeric setting).
  C6 requires `route_policy = 0` (recorded as its intentional project-setting
  deviation), `selected_route_backend = "resident"`, `payload_mode = "resident_only"`
  and `payload_streamable = false` on the judged captures **before and after** the
  swap. Missing or mismatched values fail C6; recapture rather than award World-route
  `PASS`. C7 uses `route_policy = 1` and must report
  `selected_route_backend = "streaming"` and `payload_mode = "streamable_uncompressed"`
  in addition to its load/eviction proof. Runtime `payload_mode` values describe the
  active source (`resident_only`, `streamable_uncompressed`, `empty`), not serialization
  save-mode names.
  Both C6 and C7 retain the candidate's default World3D `max_splat_count` (currently
  1,000,000), record the configured value, and separately record the effective runtime
  budget. Lower-cap diagnostic runs do not replace these required configurations.
- **C6 has to prove the swap happened.** Payloads A and B must have different hashes,
  and both are recorded. Both are derived from the hashed real-scan assets above, for
  example A from the primary asset and B from the small-scene control. Only C7 is allowed
  synthetic content. Capture at least one frame **before** and one **after** the
  swap, each with its pose-matched control. **The before and after captures share one
  camera pose**: the camera stays still across the swap, and the bundle records the pose
  once for both. Choose a splat ROI, pixel-difference metric and colour space, and
  replay the same sequence **twice with visible payload A throughout**, reapplying
  A instead of B at the swap frame. Retain the pre- and post-swap-position captures
  from both A-to-A replays. Keep the same camera pose, active temporal settings,
  frame timing, warmup and payload-application sequence as the judged A-to-B run.
  The **swap noise floor** is the largest difference between any pair of these four
  A-only captures in the chosen ROI, using the same metric on full-resolution images.
  The judged before/after difference must be **strictly greater than** that floor;
  a difference at or below it, or missing controls, fails the swap proof.
  This floor includes same-payload changes across the scheduled swap interval, so
  TAA noise or history changes while A remains on screen cannot alone prove B.
  It is separate from each frame's splats-hidden `presence_proof`. Retain the
  control images and hashes, measurements and replay conditions in C6's
  `engagement_proof`. A bundle with no post-swap capture, or with A and B identical,
  fails the run.
- **C7 has to prove that it streamed and evicted.** The run fails, as a run, unless all
  of these hold:
  - `payload_streamable` is true;
  - `gaussian_splatting/streaming_chunks_loaded_this_frame`
    (`modules/gaussian_splatting/core/performance_monitors.cpp:336-337`) is non-zero on
    at least one frame during the path, which shows loads directly rather than
    inferring them;
  - `gaussian_splatting/streaming_chunks_evicted_this_frame` (`:338-339`) is non-zero on
    at least one frame.

  Record the per-frame series of both monitors, and of
  `gaussian_splatting/streaming_loaded_chunks`. A streaming run that quietly ran
  resident, never loaded, or never evicted, has not exercised what the Streaming dimension judges.
  The path must return to a previously loaded region whose chunks were demonstrably
  evicted. Retain a chronological trace identifying the region/chunks, the original
  loaded frame, their eviction, and the reload of those same chunks on return.
  Capture the region before departure and after its reload at the same camera pose,
  each with its pose-matched control. Link both judged frames to the lifecycle trace
  in `engagement_proof`. Aggregate load/eviction counters alone do not establish this
  identity: an unrelated load after an unrelated eviction is insufficient. This
  trace must come from an observable signal of the **active renderer's** runtime
  chunk lifecycle. The current release editor exposes aggregate stats through
  `GaussianSplatRenderer.get_render_stats()`, but its script bindings do not expose
  `current_streaming_system` (`renderer/gaussian_splat_renderer_bindings.cpp`).
  `GaussianStreamingSystem.get_residency_request_status()` (removed with its class)
  was bound on that class (`core/gaussian_streaming.cpp:494-506`), but an independently constructed system
  does not observe the renderer's system. The load debug log identifies chunks
  (`:3818-3820`); `_unload_chunk()` emits no matching identity event (`:3870-3906`).
  World chunk bounds identify source regions, not their live GPU residency.

  **This identity proof is not executable with the current release-editor API.**
  Separate instrumentation in
  [#1152](https://github.com/klausi3D/godotGS/issues/1152) must first provide a
  script-readable, frame-linked lifecycle trace from the active renderer, or a
  separately reviewed observable mechanism that establishes the same identity.
  The required trace contract is:

  - each successful GPU-resident load and each eviction identifies the world
    payload hash/generation, renderer/system instance, asset id and runtime chunk
    id, with an explicit mapping to that payload's source chunk/region;
  - event sequence and rendered-frame ids bind the initial load, actual eviction
    and later reload of the same runtime chunks to the captured frames;
  - resets, world replacement and failed/pending uploads are distinguishable from
    completed loads and evictions; missing events or lost trace entries are
    reported as unavailable evidence.

  This is a requirement for follow-up tooling, **not an API available today**.
  The harness must check that the candidate editor supplies it before attempting
  a complete C7. Until then record C7 as incomplete, with `engagement_proof: null`
  and the missing signal explained in `EVIDENCE_README.md`; record
  `BLOCKED #1152` while that dependency is open. Aggregate-only corridor captures
  remain diagnostic evidence and cannot yield Streaming `PASS` or `ACCEPT_EDITOR`.
  Once the signal exists, missing identified eviction/reload evidence requires
  recapture, never a waiver.
- **C7's content is synthetic, not a real scan.** `open_world_corridor_20m` is built by
  repeating `synthetic_spiral.ply` (25,000 splats, 800 instances, about 20M in total;
  `tests/fixtures/benchmark_asset_manifest.json:140-157`). It is classified as a
  `chunked_open_world_candidate`, not as `real_chunked` proof
  (`docs/testing/benchmark-suite.md:306-310`). So C7 lets the signer judge streaming
  **behaviour**: holes, popping, stale content after an eviction, and readiness. It does
  **not** show real-scan appearance under streaming, and the proof boundary has to say so.
  Whether a streamable world derived from a hashed real scan should be required is left
  to the procedure's first execution.
- **C7 content and its interim.** C7 uses the corridor world; its builder was fixed by
  [#1080](https://github.com/klausi3D/godotGS/pull/1080) (Refs
  [#1075](https://github.com/klausi3D/godotGS/issues/1075)). The
  `lightweight_smoke` streaming content may be captured only as a labelled
  **interim**, `C7-interim-lightweight-smoke`. It does not substitute for C7: while C7
  has only its interim capture, C7 remains incomplete and the pass cannot reach
  `ACCEPT_EDITOR`. Use `BLOCKED #N` only for a current, tracked blocking issue.
- **C3 and C4 have to prove that the temporal stage was engaged, and the proof has to
  discriminate.** Moving-camera GS output is very nearly, but not exactly,
  frame-deterministic (see #1025 on
  [Known Public Alpha Limitations](../development/known-public-alpha-limitations.md)).
  So "some pixel differs" is not enough. Follow the #1025 measurement:
  1. Replay the camera path **twice** with no temporal stage, and record the maximum
     per-pixel difference between the two replays as the **noise floor**.
  2. Choose an **in-frame control region**: a static mesh area with no splats in it.
  3. The temporal run must move that control region, relative to the no-temporal
     replay, by more than the noise floor. Otherwise the viewport may have silently
     refused FSR2 or TAA, and the run fails.

  Record the noise floor, the region, and the measured difference.
- **C8, the exhibition recipe.** The WorldEnvironment uses the **AgX** tonemapper
  (`tonemap_mode = 4`, `TONE_MAPPER_AGX`) with `tonemap_exposure = 0.354`, which is 2^−1.5, that is
  −1.5 stops. This is the recipe the #921 packet recorded. It is set on the
  `Environment` resource, not through camera attributes or GS colour grading. Record
  both values.
  C8's WorldEnvironment must actually be active: a Camera3D environment override
  is not allowed for this configuration. On each judged frame record
  `Environment.get_tonemapper()` and `get_tonemap_exposure()` from that active
  resource, and retain the frame-linked trace. Requested settings alone do not
  establish that the exhibition recipe was rendered.

### Controls: pose-matched, one per judged frame

Every judged capture has a **splats-hidden control frame from the same camera pose**:

- for a still configuration, one control;
- for a motion burst (C3, C4, and the C7 path), one control per frame, captured by
  replaying the same path with splats hidden and paired by frame index;
- for C6, one control for the pre-swap capture and one for the post-swap capture.

If a capture is bit-identical to its paired control, that capture saw no splats. That
is a **failed run**, not a passed one ([evidence integrity](evidence-integrity.md)).
Comparing a frame to a control from a different pose proves nothing, because the
background differs anyway.

Bit inequality alone is not presence proof either. For every judged frame, choose
and record a splat-content region of interest (ROI) and a pixel-difference metric.
Capture **two splats-hidden repetitions**, preserving the capture's active temporal
settings, path, frame timing, warmup and background. Measure their per-frame
repeatability difference in that ROI as the noise floor. With the same metric and
ROI, the capture-to-control difference must be **greater than** that floor.
Record both control references and the measurements in `presence_proof`; retain
the full-resolution images bound by their hashes. Missing measurements or a
difference at or below the floor require recapture, never Presence or Discrimination
`PASS`. This also applies to still configurations with temporally varying output.
This presence floor is separate from C3/C4's no-temporal engagement floor: its
controls retain the temporal settings of the judged configuration.

## What the signer judges

| Dimension | A failure |
| --- | --- |
| Presence | In any configuration, splats are absent, or the frame shows only background while the counters report success. **This is an automatic fail**: the alpha "may not ship with splats missing under its own default settings" (bar §10). |
| Appearance | Blown highlights, crushed blacks, or a colour cast that the source capture does not have. A visible sRGB/linear double decode (the shape of #930). |
| Depth interleaving (C5) | Splats draw over the occluder, or a halo or gap appears at the silhouette. |
| Temporal (C3, C4) | Trailing, smearing or detail dissolving across the 28 frames. Splats swimming against static meshes. |
| World route (C6) | Content does not update after the payload swap (the shape of #862), or the wrong content is shown. |
| Streaming (C7) | Holes where chunks should be, chunks that pop in or out in view, stale content after an eviction, or a scene that never becomes visually ready (the shape of #786). |
| Exhibition recipe (C8) | Splats and meshes graded differently, rather than as one consistent look. |
| Multi-node (C9, v1.0 only) | A node missing, nodes sorting or occluding each other wrongly where their coverage overlaps, or one node's content drawn with another's transform. |
| Discrimination | Any capture that matches its paired control, whose splat-ROI difference does not exceed its repeatability floor, or whose required presence/engagement proof did not hold. |

**Verdicts per dimension:** `PASS`, `FAIL`, `KNOWN #N` or `BLOCKED #N`.

**`KNOWN #N` is available only when `candidate.stage` is `public-alpha`, for an issue
that has been admitted as an accepted alpha limitation.** That means it appears in `public_alpha_issue_ledger` in
`docs/reference/renderer_release_gate_manifest.json` with
`status: accepted_alpha_limitation`, **and the acceptance's own conditions still hold**.
The alpha ledger does not waive defects for a `v1.0` candidate. In this procedure a
reproduced v1.0 defect is `FAIL`, not `KNOWN #N`; a different production disposition
would require a separate maintainer decision in the canonical acceptance bar, not
reuse of the alpha admission.
On 2026-09-27 the ledger has two such issues: #1025, the ≈1.5 px TAA trail in C4, and #54.
#54's acceptance lapses if a default-configured, in-envelope real scene is measured above
`max_overlap_records` (the ledger entry's `rationale` and last `evidence_required` item in
`renderer_release_gate_manifest.json`, and the #54 entry on the known-limitations page).
A `*-auto` run of the 8M primary asset is exactly such a scene. #54's band plus the
overflow log warning does **not** by itself show that condition: the known-limitations
page says the same band can appear briefly at defaults while the allocated capacity catches
up to a demand below the cap, or last while a capacity grow fails for lack of VRAM, and
that the warning fires whenever any record is dropped. So if a run shows #54's band at
defaults, the signer records the measured demand against `max_overlap_records`. Only if
the demand is above the cap has the acceptance lapsed. The dimension is then `FAIL`, not
`KNOWN #54`, and #54 blocks until its ledger entry is edited. A band that the signer
cannot attribute to either side of the cap is a dimension the captures cannot answer
(see below). Being listed on the known-limitations page is **not** enough. That page
says itself that most of its entries are disclosures that have not cleared admission.

If a pass reproduces the symptom of any other listed entry, the dimension is `FAIL`, and
the note names the entry. If the entry says it was not reproduced, the signer also posts
the reproduction on its issue. A reproduction changes the evidence that kept that entry
out of the blocker set.

**A dimension the captures cannot answer is a failure of the procedure, not a pass of
the product.** Recapture it. Do not waive it.

## The evidence bundle

### Location and storage

One directory per pass, at the **repository root**, outside the published docs:

```text
evidence/visual/<YYYY-MM-DD>-<commit12>/
├── EVIDENCE_README.md
├── summary.json
├── SIGNOFF.md
└── captures/
    ├── C1-auto_capture.png
    ├── C1-auto_control.png
    ├── C3-auto_motion_00.png … C3-auto_motion_27.png
    ├── C3-auto_control_00.png … C3-auto_control_27.png
    └── …
```

- **This path is not published.** The docs site is staged from `docs/` only: the
  `--source` default is `docs` (`scripts/stage_public_docs.py:252`), and MkDocs builds
  from the staged copy (`mkdocs.yml:6`, `docs_dir: .site/public-docs`).
- **Committed images are reduced, lossless PNGs** with a long edge of 1280 px or less.
  The **full-resolution set** is attached to the candidate's GitHub release as one
  archive, for example `realscan-visual-pass-<commit12>.zip`, with its own `sha256`.
  `summary.json` records the SHA-256 of **every full-resolution image and every reduced
  image**. So the committed bundle binds the release attachment image by image, and
  someone who downloads the attachment can verify it.
- **There is no LFS change.** `.gitattributes` keeps LFS for `*.mp4` and `*.webm` only.
- Do not name files `*.actual.png`. The release gate forbids tracked files of that name
  under `tests/visual_baselines/`, and the name suggests a baseline comparison, which
  this is not.

### `summary.json`

One JSON object. Every field is required. `null` is allowed only where the note says so,
and every `null` has to be explained in `EVIDENCE_README.md`.

```json
{
  "schema": "godotgs-realscan-visual-pass/2",
  "operator": "<who ran the captures>",
  "signer": "<the maintainer>",
  "signoff_scope": "editor_component",
  "export_visual_acceptance": "OPEN",
  "candidate": {
    "stage": "public-alpha | v1.0",
    "candidate_commit": "<40-hex: the commit the signed artifacts were built from>",
    "pre_tag_run": {"workflow_run_id": "…", "event": "workflow_dispatch | schedule", "commit": "<40-hex>"},
    "release_tag": "<v*-alpha* for the alpha; v1.* for v1.0; null until tagged>",
    "tag_commit": "<40-hex, git rev-list -n 1 <tag>; null until tagged; must equal candidate_commit>",
    "editor_build_info_commit": "<40-hex from the editor zip's BUILD-INFO.txt; must equal candidate_commit>",
    "editor_archive": {"name": "…", "sha256": "…", "sidecar_verified": true},
    "export_template_archive": {"name": "…", "sha256": "…", "sidecar_verified": true, "info_commit": "<commit= from the run's EXPORT-TEMPLATE-INFO.txt; must equal candidate_commit>"}
  },
  "full_resolution_attachment": {"release_asset": "…zip", "sha256": "…"},
  "machine": {
    "os": "…", "gpu": "…", "driver": "…",
    "rendering_driver": "vulkan", "api_version": "…",
    "resolution": [1920, 1080]
  },
  "assets": [
    {
      "id": "A1", "file_name": "baum-mit-wiese2.ply",
      "sha256": "75eb67b5fa25bc957cb3ecafecf365de3acd8de4b3dc84f3993fa3ea8c197908",
      "source_splat_count": 8000000, "obtain_from": "…",
      "imports": [
        {"route": "automatic", "preset": "ultra", "max_splats": 0, "density_multiplier": 1.0, "imported_splat_count": 0},
        {"route": "dialog", "preset": "desktop", "max_splats": 750000, "density_multiplier": 0.7, "imported_splat_count": 0}
      ]
    }
  ],
  "world_payloads": [
    {
      "id": "W1", "file_name": "….gsplatworld", "sha256": "…",
      "derived_from": "<asset id for C6; the fixture id only for C7>", "derivation": "<tool, version and settings>",
      "compressed": false, "chunk_count": 0
    }
  ],
  "non_default_project_settings": {"<key>": "<value>"},
  "configurations": [
    {
      "id": "C1-auto", "route": "node | world | streaming | multi_node",
      "execution_target": "editor | exported_game",
      "rendering_method": "forward_plus", "view_count": 1,
      "asset": "A1", "import_route": "automatic", "world_payloads": [],
      "node_quality_preset": "balanced", "max_splat_count": 500000,
      "runtime_budget_splats": 8000000,
      "scaling_3d_mode": "off | bilinear | fsr2", "scaling_3d_scale": 1.0,
      "use_taa": false, "route_policy": null,
      "tonemap_mode": 0, "tonemap_exposure": 1.0,
      "environment_trace": "<frame-linked active Environment values and Camera3D override state>",
      "visible_splats": 0,
      "payload_mode": null, "payload_streamable": null,
      "selected_route_backend": null,
      "engagement_proof": null,
      "frames": [
        {
          "capture": {"file": "captures/C1-auto_capture.png", "sha256_reduced": "…", "sha256_full": "…"},
          "control": {"file": "captures/C1-auto_control.png", "sha256_reduced": "…", "sha256_full": "…"},
          "capture_equals_control": false,
          "presence_proof": {
            "roi_pixels": [0, 0, 100, 100],
            "metric": "<pixel-difference metric and colour space>",
            "repeat_control": {"file": "captures/C1-auto_control_repeat.png", "sha256_reduced": "…", "sha256_full": "…"},
            "noise_floor": 0.0, "capture_control_difference": 1.0,
            "replay_trace": "<pose, timing, warmup and active settings shared by these frames>"
          }
        }
      ]
    }
  ]
}
```

Field rules:

- Every configuration records its actual `rendering_method` and `view_count`.
  `RenderingServer.get_current_rendering_method()` must report `forward_plus`;
  record the rendered view count from `RenderSceneBuffersRD.get_view_count()` via
  the capture's render callback (`RenderData.get_render_scene_buffers()`), and
  retain the trace in the bundle. All judged frames must have one view. Vulkan,
  a requested project setting or a disabled-XR setting is not a substitute for
  these runtime observations. Neither value is a GS `render_stats` field.
  A missing value, another rendering method or a view count other than one makes
  that run outside the procedure's envelope: recapture it, never mark it `PASS`.
- `execution_target` records the executable actually used for every configuration.
  All required configurations for this component sign-off have target `editor`.
  Editor captures cannot be relabelled as exported-game proof merely because the
  template archive was verified.
  If both targets are captured, use distinct configuration ids and capture filenames
  (for example `C1-auto-editor` and `C1-auto-exported-game`).
  Additional export captures are supplemental evidence only: they do not change
  `signoff_scope` or close `export_visual_acceptance` under this procedure.
- C1-C5 and C8 each require both `automatic` and `dialog` configurations. Their
  `asset` resolves to the `assets[].id` with the designated primary file's SHA-256
  and source count. Record the node's actual `get_splat_asset()` assignment and
  the corresponding import artifact/source binding in the capture trace. Listing
  the primary in `assets[]` while rendering another asset does not satisfy this
  requirement. Small-scene diagnostic configurations cannot substitute.
- `tonemap_mode`, `tonemap_exposure` and `environment_trace` are required for
  every configuration, with actual active-Environment values linked to all judged
  frames. C8 requires mode `4` (AgX) and exposure `0.354` (allow only ordinary
  floating-point representation error, not a different exposure). Its trace must
  show that the recorded WorldEnvironment was active and no Camera3D environment
  override replaced it. Missing or mismatched values fail C8; archive provenance
  or requested resource properties alone are insufficient.
- The fields depend on the route. Leave the other route's fields `null` rather than
  inventing values:
  - `asset`, `import_route` and `node_quality_preset` are for `node`
    configurations. They are `null` for `world` and `streaming`, which consume world
    payloads, and `null` at the top level of `multi_node`, which records them per node
    in `nodes[]`.
  - `max_splat_count` is required for `node`, `world` and `streaming`: record the
    actual node setting, not a null value or an inferred runtime budget. C6/C7 keep
    the candidate's default World3D value, currently 1,000,000. It is null only at
    the top level of `multi_node`, where each entry in `nodes[]` records its own cap.
  - `route_policy`, `selected_route_backend`, `payload_mode` and `payload_streamable` are for `world` and
    `streaming` configurations. They are `null` for `node` and `multi_node`.
  - `runtime_budget_splats` and `visible_splats` are required for every route.
  - A `multi_node` configuration lists one entry per node in a `nodes[]` array, each
    with its own node fields.
- `world_payloads` lists the payload ids a world or streaming configuration used. For
  C6 that is **both** A and B, in swap order.
- `engagement_proof` is required for C3, C4, C6 and C7:
  - for C3 and C4: the noise floor, the control region and the measured difference;
  - for C6: the before/after frame pair, shared camera pose, ROI, metric and colour
    space, the four hashed A-only control captures, swap noise floor, measured
    before/after difference and replay conditions, plus the required
    resident-backend/payload stats for both judged captures;
  - for C7: the per-frame series of `streaming_chunks_loaded_this_frame`,
    `streaming_chunks_evicted_this_frame` and `streaming_loaded_chunks`, plus the
    region/chunk lifecycle trace and its linked pre-departure and post-reload frame
    ids, both at the recorded shared camera pose. While the active-renderer
    lifecycle signal is unavailable, this field is `null` with the dependency
    explained in `EVIDENCE_README.md`; that incomplete C7 cannot yield `PASS`.
- `frames` pairs every judged capture with its pose-matched control.
  `capture_equals_control: true` in any frame makes the run a failure.
  Every frame also requires `presence_proof`, binding the splat ROI, metric and
  colour space, second hidden control with hashes, replay conditions, noise floor
  and capture-to-control difference. Both measurements use the same ROI and metric
  on the full-resolution images. The second hidden control must replay the same
  judged frame with the same active settings; C3/C4's no-temporal engagement replay
  cannot stand in for it. A missing proof or a difference not strictly above the
  floor cannot yield `PASS`; recapture instead.

### `EVIDENCE_README.md`

It records:

- the tag commit and the archive hashes;
- the name, hash and splat count of each asset, and of each world payload with its
  derivation (the assets themselves are **not** committed);
- who ran the captures and who signs;
- the reading order for the captures;
- every deviation from this page, with its reason;
- an explicit **proof boundary**: what this pass shows and what it does not.

The proof boundary says that the pass shows **one Windows machine with one NVIDIA GPU**,
the listed assets and these configurations. It shows nothing about other GPU vendors,
Linux or macOS, or, for an alpha pass, multi-node scenes, which are outside the alpha
envelope. It explicitly identifies executed editor/exported-game targets; template
provenance without exported real-scan captures proves no template visual coverage.
It also says that C7's streaming content is synthetic. If C7 ran only as its
interim, or the signed bytes were a pre-tag build (see the prerequisites), the proof
boundary says that too.

### `SIGNOFF.md`

```markdown
# Real-scan editor-component visual sign-off

- Signer: <maintainer's full name> (@<github-handle>)
- Captures run by: <name> (@<github-handle>)
- Date: <YYYY-MM-DD>
- Candidate: <candidate_commit> (pre-tag run <workflow_run_id>; tag <release_tag> added after tagging)
- Executed targets: <editor; exported_game only if actually captured>
- Sign-off scope: editor_component
- Export visual acceptance: OPEN (not waived)
- Release-wide visual acceptance: NOT ASSESSED by this component sign-off
- Bundle: evidence/visual/<YYYY-MM-DD>-<commit12>/

| Dimension | Verdict | Note |
| --- | --- | --- |
| Presence | PASS / FAIL | |
| Appearance | PASS / FAIL / KNOWN #N | |
| Depth interleaving | PASS / FAIL | |
| Temporal | PASS / FAIL / KNOWN #N | |
| World route | PASS / FAIL | |
| Streaming | PASS / FAIL / BLOCKED #N | |
| Exhibition recipe | PASS / FAIL | |
| Discrimination | PASS / FAIL | |
| Multi-node (v1.0 only) | PASS / FAIL / N/A for an alpha pass | |

Disposition: ACCEPT_EDITOR | FIX: <dimension and expected result> | SANCTION_BASELINE_UPDATE: <reason>
```

The fix/baseline dispositions follow the #921 packet; acceptance is deliberately
named `ACCEPT_EDITOR` to bind its narrower scope. For `public-alpha`,
`ACCEPT_EDITOR` requires every dimension to be `PASS` or `KNOWN #N`, for a ledgered accepted
alpha limitation whose conditions still hold. Multi-node may also be `N/A`, but only
in an alpha pass. For `v1.0`, every dimension must be `PASS`, including Multi-node;
alpha `KNOWN #N` waivers and `N/A` do not authorize production acceptance. Any `FAIL`
or `BLOCKED` rules `ACCEPT_EDITOR` out.
`signoff_scope` must be `editor_component` and `export_visual_acceptance` must remain
`OPEN`, in both the summary and the signature. A complete editor verdict is not a
template visual pass or release sign-off. Export acceptance needs its own maintainer
disposition and execution evidence; it cannot be inferred from this bundle.

**The signer is the maintainer, and only the maintainer.** The maintainer may also run
the captures. It is a solo project, and the bundle records who did each. **The signature
is the maintainer's own commit of `SIGNOFF.md`, cross-posted as a comment on the release
tracking issue.** Nothing else counts as the signature.

## Tooling

No capture tool is committed yet. The #921 packet was produced by a runner kept outside
the repository (`phase2_visual_runner.gd` and `run_visual.py`). The plan is to adapt it
into `tests/visual/run_realscan_visual_pass.py`, taking `--godot-binary`, `--asset` and
`--out-dir`, and emitting in one invocation every configuration, its pose-matched
controls, the reduced and full-resolution images, and `summary.json`, so that the
maintainer reviews and does not operate. That is R1 work in its own change. The #921
runner lacks C4, C6, C7, C8, both import routes, and the per-frame controls.
The R1 capture harness cannot supply C7's missing runtime identity signal by itself.
Its active-renderer instrumentation is tracked in
[#1152](https://github.com/klausi3D/godotGS/issues/1152), a separate change subject to the
streaming/public-API risk and review requirements in
[agentic engineering](agentic-engineering.md#risk-classes). C7 remains required
and incomplete until that mechanism is shipped in the candidate editor and its
frame-linked lifecycle proof is captured. This page defines the procedure and
pending dependency; it does not certify an executable complete pass today.

*Estimated* time for one pass once that tool exists: about 15 minutes to download,
verify and import under both routes; about 45 minutes of unattended capture; about 20
minutes of review; about 5 minutes to write and commit `SIGNOFF.md`. These are
estimates. Nobody has timed a pass.

## Decisions

Decided on 2026-09-27 by the coordinator, on the maintainer's delegation.

1. **Signer:** the maintainer only. The maintainer may also run the captures, and the
   bundle records who did both.
2. **Location and storage:** `evidence/visual/<date>-<commit12>/` at the repository root,
   which is not published. Committed images are reduced, lossless PNGs with a long edge
   of 1280 px or less. The full-resolution set is attached to the GitHub release. The
   SHA-256 of every image, at both sizes, is committed. There is no LFS change.
3. **Asset:** the largest own real scan available, which is `baum-mit-wiese2.ply` at 8M
   splats, a maintainer-confirmed own scan (2026-09-27). Assets are referenced by hash
   and never committed.
4. **Import routes:** both, automatic (`ultra`) and dialog (`desktop`).
5. **Exhibition recipe:** AgX, with `tonemap_exposure = 0.354` (−1.5 stops), as the #921
   packet recorded.
6. **Streaming:** streaming stays in the alpha envelope, so the pass needs a real
   streaming configuration: the corridor world, then blocked on #1075 (subsequently
   fixed by #1080). `lightweight_smoke` is allowed only as a labelled interim, never
   as a substitute.
7. **Platform:** Windows plus one NVIDIA GPU is enough for the alpha. That is a stated
   single-vendor blind spot.
8. **Scope:** this page discharges the **alpha half** of bar §11's "Evidence-bundle
   format and location (§6)" item. v1.0 still needs the bundle to be machine-checked for
   freshness and hashes (bar §9).

Scope addendum, decided directly by the maintainer on 2026-10-04:

9. **Execution and acceptance:** this procedure signs only the editor component.
   Required runs execute in the candidate editor and can yield `ACCEPT_EDITOR`.
   Export visual acceptance stays `OPEN`, explicitly not waived. Neither the
   editor verdict nor export-template hashes satisfy release-wide visual acceptance.
