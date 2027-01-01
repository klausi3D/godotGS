# ADR: One route, many demand producers — the world and node instances in one frame

- **Status:** **Accepted (maintainer decisions, 2026-11-04).** This record adopts
  [#788 Option 2](adr-single-route-per-frame-node-coexistence.md) ("genuine per-submission
  routing, accepted as target, deferred") as the direction and specifies how it is reached on
  the HLOD route first. Acceptance of this design does not establish implementation or runtime
  acceptance; the code PRs in §7 carry their own evidence.
- **Status update (2026-11-10):** §12 adds the route retirement decision (D-2): one route,
  and the chunk-streaming route and the legacy composite are deleted. See
  [Owner decision (D-2)](#owner-decision-d-2).
- **Status update (2026-11-11):** §12.6 records the owner's acceptance of Option D as the
  target architecture of the one route: `NodeResidency` is its single residency core, and
  tree-less worlds reach it through an automatically built tree. See
  [Owner decision (Option D)](#owner-decision-option-d).
- **Status update (2026-11-27):** §12.7 records how the resident case becomes a degenerate cut
  (node-only scenes on the HLOD route with an empty world row), when each canonical path is
  deleted, and the owner decisions OD-1 to OD-5. See
  [Owner decision (OD-1 to OD-5)](#owner-decision-od-1-to-od-5).
- **Status update (2026-12-09):** §13 records the route budget design of PR-11a-3c (budget
  classes, the splat reserve, admission before install and at object registration, a world in
  every frame across a bundle change) and the owner decisions 10 to 12. See
  [Owner decisions 10 to 12](#owner-decisions-10-to-12).
- **Status update (2026-12-13):** §14 records the approved target form (world floor, degradation
  ladder, clocks and policy) and the owner decisions N1 to N15. It says which of the decisions 1 to
  17 stay and which are superseded: §13 describes what is built, §14 what replaces it. See
  [Earlier decisions](#144-earlier-decisions).
- **Date:** 2026-11-04.
- **Risk:** this document is R0 (`docs/**`). The implementation PRs it schedules are **R2**
  (`modules/gaussian_splatting/renderer/**`, and the director changes that alter what the
  renderer draws, which are R2 by design). The pick API (a bound method) and the
  runtime-profile scenario (`tests/runtime/run_runtime_validation.py`) are **R3**. The
  automatic-route PR changes existing scene behaviour and is classed R3 (public
  behaviour/compatibility, `docs/governance/agentic-engineering.md`).
- **Refs:** #788, #855, #1131, #1095, #1163.
- **Related ADRs:** [Single route per frame: world/instance node coexistence](adr-single-route-per-frame-node-coexistence.md)
  (#788, "the #788 ADR"); [Hierarchical LOD for streamed splat worlds](adr-hlod-streaming.md)
  ("HLOD ADR"), §6.9 and §14; [Worlds beyond VRAM](adr-beyond-vram-worlds.md) ("BV ADR");
  [Resident instanced contract](gaussian-resident-instanced-contract.md).
- **Base:** `992cb8eb733` (origin/master). Module code is identical between `44836e1d6a5`
  (the merge of #1293) and `992cb8eb733` (`git diff --stat 44836e1d6a5 992cb8eb733 -- modules/`
  is empty), so every `file:line` below holds at both. Each one was re-read at `992cb8eb733` for
  this record.
- **Paths** are relative to `modules/gaussian_splatting/` unless they start with `docs/`, `tests/`
  or `modules/` (repo root). `publisher.cpp` = `renderer/resident_instance_contract_publisher.cpp`;
  `director.cpp` = `core/gaussian_splat_scene_director.cpp`.
- **Evidence status:** every status in this record comes from reading code, git history and
  issue state. **No status rests on a GPU run.** Claims that need a run are marked
  **UNVERIFIED**.

---

## 1. Problem

GodotGS is for making video games. A game frame holds a large streamed world, static objects,
movable objects, interactive objects, lights and shadows at the same time. Today no route draws
a `GaussianSplatWorld3D` and a `GaussianSplatNode3D` in the same frame.

### 1.1 The world row exists only without node instances

`GaussianSplatSceneDirector::build_instance_buffer_for_renderer()` emits the world's identity
row (asset 0) only when `world->instance_store.is_empty()` (`director.cpp:1744`). The grading
rows repeat the rule (`:1967`), and so does the grading generation (`:2114`).
`InstanceStore::is_empty()` is `instances.is_empty()` (`core/gaussian_splat_scene_director.h:494`),
so a **hidden** node removes the world too: the row loop skips hidden records
(`director.cpp:1804`), the empty test does not.

Both canonical routes consume this list:

- **Resident canonical.** The publisher packs the world's data into the atlas at dense id 0
  (`publisher.cpp:304-314`), but no row references it, so its VRAM is spent and nothing draws
  it. The bootstrap row is suppressed whenever a world submission exists (`publisher.cpp:442-449`).
- **Chunk streaming.** The streaming orchestrator builds its rows from the same function
  (`renderer/render_streaming_orchestrator.cpp:801-803`). A node whose asset has no streaming
  slot falls back to the primary dense id (`:160-164`), so it draws world data at the node's
  transform.

### 1.2 The HLOD route is exclusive and single-instance

- `has_exclusive_hlod_world_submission()` requires `instance_store.is_empty()` plus an active
  submission by the owner (`director.cpp:3045-3049`).
- The publisher refuses the route with `hlod_not_exclusive_world_submission` or
  `hlod_paged_not_exclusive_world_submission` (`publisher.cpp:1628-1638`). The same predicate
  invalidates a prepared bundle (`:1380`), names `hlod_exclusive_submission_lost` (`:1480-1481`),
  and is reported per frame under the mislabelled key `deformation_or_instance_domain`
  (`:1930-1932`).
- The bundle build requires exactly one instance and one grading row
  (`instances.size() != 1 || grading.size() != 1` → `hlod_identity_shim_unavailable`,
  `publisher.cpp:1722`). The bundle is built from `instances[0]` and `grading[0]`
  (`:1817-1818`) with `instance_count = 1` (`:1317`). Every draw record names GPU instance 0
  (`make_drawn_node(0u, …)`, `:2196`).
- Any instance-generation change invalidates the prepared bundle (`:1382`), and a transform-only
  update bumps that generation (`director.cpp:1279`). A moving node would rebuild the bundle
  every frame.
- A V4 paged world has no canonical payload. When the HLOD route does not serve, the frame is
  skipped with `hlod_paged_route_unavailable` or the route's reason (`publisher.cpp:279-285`).
  **One node in the scene makes a paged world draw nothing, the node included.**

### 1.3 What is already multi-instance

The GPU side and the selector do not assume one instance:

- `DrawnNodeGPU { instance_id, chunk_id, … }` (`shaders/includes/gs_instance_layout.glsl:108-112`);
  the binning pass checks `selected.instance_id != splat_ref.instance_id`
  (`shaders/tile_binning.glsl:878-879`).
- The camera-relative frame applies the instance's rotation and uniform scale and takes T from the
  per-draw offset (`shaders/includes/gs_camera_relative.glsl:5-11`, `:43-53`;
  `shaders/tile_binning.glsl:900-904`).
- The host forms `camera_offset = R s c + T − camera` in double
  (`core/gaussian_splat_world_frame.h:58-73`).
- `SnapshotAsset` and `SnapshotInstance` carry per-asset payload bytes charged once per asset,
  precise placements and per-instance caps under one physical budget (`lod/hlod_view_set.h:9-19`,
  `:71-93`).

Only the CPU publisher and the director's row builder are wired to one row.

---

## 2. Coexistence history

| Date | Change | Effect on world + nodes in one frame |
|---|---|---|
| 2026-03-18 | `aeeb1475cb3`, the oldest module commit in this repository | One route for everything. Node assets are chunk-streamed per instance. The world's primary data gets a synthetic instance only when the instance cache is empty (`renderer/render_streaming_orchestrator.cpp@aeeb1475cb3:1292-1295`). Instances with chunk streaming work; world + nodes do not. |
| 2026-04-14 | #229 (`7c9a815f030`) | The world-submission row moves into the director as `if (world->instances.is_empty())` (`director.cpp@7c9a815f030:1134`). The either/or now lives in the director. |
| 2026-04-14 | #232 (`2bb260c6e9b`) | `GaussianSplatNode3D` pins the resident hint. Objects lose chunk streaming; in a mixed scene the world's hint decides the route. |
| 2026-04-21 → 06-25 | #280 (`61af553128c`), #363, #416 (`7876b90230a`) | #280 removes the legacy resident fallback. #416 makes `single_route_per_frame` and `alternate_backend_fallback_forbidden` authoritative (`renderer/render_types/render_pipeline_io_types.h:60-61`). A rejected route skips the frame (`renderer/gaussian_splat_renderer.cpp:2668-2670`). |
| 2026-08-10 | #856 (`aa8c3780773`), the #788 ADR | Option 1 (warning) accepted as interim, Option 2 accepted as target and deferred, #855 first. |
| 2026-10-23 | #1267 (`c4204ab3929`) | The HLOD route lands with `has_exclusive_hlod_world_submission`, exclusive from its first commit. |
| 2026-11-03 | #1293 (merge `44836e1d6a5`) | V4 paged worlds have no canonical fallback (`publisher.cpp:279-285`). One node blanks a paged world. |

In the history in this repository, no route ever drew a world submission together with node
instances. What worked, and still works, is chunk streaming of **instance assets** in one sort.
History before `aeeb1475cb3` is not in this repository.

---

## 3. Decisions (maintainer, 2026-11-04)

These decisions are binding.

1. **Product rule.** GodotGS is for making video games. A large streamed world, static objects,
   dynamic or movable single objects, interactive objects, lighting and shadows must all work
   **in the same frame**. A feature that works only with an exclusive world, with a single
   instance or with no other nodes is not acceptable. Any such precondition is a **blocker** that
   goes to the maintainer **before** it is built.
2. **One route, many demand producers** is the target. #788 Option 2 is adopted as the direction.
   The HLOD world cut and the node instances share **one draw list, one depth sort and one byte
   ledger per view**. Instances join the HLOD route as rows 1..N.
3. **Budget.** Visible objects reserve their share first, and the world keeps a **fixed minimum
   share (floor)**. If the objects would exceed their share, that is an **explicit refusal** with
   a distinct reason and a counter. It is never a silent cut.
4. **#855 ordering.** The "#855 first" constraint of #788 §5.2(3) is **waived for the HLOD route
   only**. #855 (the chunk route) is fixed in parallel as follow-up F1.
5. **Automatic route.** A world with an HLOD snapshot takes the HLOD route **automatically**,
   together with the objects. This is a behaviour change and lands in its own PR with a release
   note.
6. **Real splat shadow casters now**, not proxy meshes (#1095, #1163).

---

## 4. Design

### 4.1 Producers, rows and the draw list

Per view there is one draw list (`DrawnNodeGPU[]`), one sort and one byte ledger. Producers write
records into the same relative bundle, which then runs the existing depth, sort, binning and
raster chain once.

- **P0, the world cut.** The existing `ViewSet` selection over the HLOD tree. Row 0 is the world's
  identity row (asset 0).
- **P1..PN, the node instances.** One row per visible `GaussianSplatNode3D`, built by the director
  exactly as today's node loop does, with the world row prepended. In PR1b each instance is drawn
  whole: one draw record per chunk of its asset. F2 puts instances under HLOD.
- **Record order.** World records keep `NodeKey` order; instance records follow, ordered by
  (row, chunk). Ties stay deterministic by `(instance_key, NodeKey)` (BV ADR I-10).
- **Assets.** One `AssetMetaGPU` and one packed payload per distinct asset. Instances of one asset
  share its payload and pay one row each.
- `build_instance_buffer_for_renderer()` is left unchanged by the HLOD PRs, so the canonical
  routes keep their behaviour until F1. The HLOD route gets its own row builder
  (world row + node rows + parallel 64-bit asset ids + precise placements).

### 4.2 Per-row transforms in the camera-relative frame

- **World records:** unchanged. The `ViewSet` forms `DrawRecord::camera_offset` against
  `snapshot.origin` and its revision.
- **Instance records:** an instance asset's payload is asset-local, so `c = 0` and the offset is
  **`T − camera`**, computed **in double** with `PrecisePlacement::from_frame_transform(node
  global transform, snapshot.origin)` and `camera_relative_offset(placement, 0, camera)`
  (`core/gaussian_splat_world_frame.h:58-73`). It is computed once per instance per view and copied
  to each of that instance's records.
- **R and s** come from the instance row, which the shaders already read. The row's translation is
  ignored in relative mode (`shaders/tile_binning.glsl:900-904`).
- **Origin shift:** the `hlod_world_origin_shifted` guard stays (`publisher.cpp:2076`). Instance
  offsets use the same `snapshot.origin_revision` as world offsets, so the two never mix revisions.
- **Non-uniform scale** stays reduced to the maximum axis, as on every route today. It is not new.

### 4.3 Asset-set generation and row generation are separate

Today one instance generation decides whether the prepared bundle is current (`publisher.cpp:1382`),
and a transform update bumps it (`director.cpp:1279`). The design splits it:

- **Asset-set generation** (`get_instance_asset_generation_for_renderer`, `director.cpp:2185`):
  adding or removing an asset changes the packed content and still rebuilds the bundle.
- **Row generation:** transform, visibility and grading changes re-upload the rows only
  (N × row size). Offsets are recomputed every view, as world offsets already are.

**Moving nodes therefore cause no rebuild.** The resident publisher already makes the same split
between its atlas and instance generations.

### 4.4 Readiness: an idle world never hides the objects

Today a streamed world whose cut is not ready publishes an **idle** bundle with draw count 0
(`publisher.cpp:1443-1462`). In the target, idle means *world records = 0, instance records still
drawn*. The whole-tree canonical bundle carries the instance assets and rows too. A world that is
loading never blanks the objects, and BV ADR I-4 (complete-or-nothing) holds **per producer**.

### 4.5 Budget rule

**Opt-in experiment for #2035.** With renderer LOD and
`rendering/gaussian_splatting/lod/automatic_object_detail`, a complete object can
also be a spatial merge of all its source chunks. The default remains full
detail. The shared atlas uses one representation per asset across all camera
and shadow passes. At packing time, the smallest power-of-two divisor that
fits the object share across registered rows sets a target for every 3D asset
except an import with LOD disabled. An objects-only atlas also checks storage once per asset.
Fixed assets contribute their full cost. An asset of several chunks is split by
place before it is merged, not by the order of its file. The packer retains a whole source
chunk when it cannot merge without crossing a semantic or encoding boundary.
The ledger and admission still check actual sizes. There is no prefix draw,
change to the source file, or relaxation of the world floor or refusal rules.
This experiment does not select by distance or solve overlap exhaustion.

- **One device ledger.** Instance payload, metadata, rows and the extra splat-ref and draw-entry
  capacity are added to `hlod_bundle_bytes` (`publisher.cpp:1206`), so `hlod_candidate_fits`
  charges them before allocation (`:1741`, `:1800`). Shared payload is charged once per distinct
  asset. On streamed and paged worlds the instance region sits at the tail of the relative atlas;
  its bytes enter the fixed bytes of `hlod_stream_page_budget` (`:1774-1779`), so the page budget
  shrinks and the ledger is never exceeded.
- **Per-view caps.** Today the world cut gets `min(leaf_count, max_splats)` (`:1657-1658`, `:2038`).
  The target splits the view caps (splats, draw records, overlap records):
  - The **world floor** `F` is a fixed minimum share of each cap that the world keeps.
  - The **object share** is `caps − F`. Visible objects reserve their need `R` from it first, computed
    on the CPU before selection.
  - The world cut gets `caps − R` (never less than `F`) through `spec.caps`; the `ViewSet` honours it
    or returns `NOT_ADMITTED` with its existing reason.
  - If `R > caps − F`, objects are admitted **in a deterministic order** until the object share is
    used up. The order is screen-space importance; ties are broken by the node's stable instance id,
    so the same view always admits the same objects and no flicker can result (#1131).
    - Each object that is not admitted is refused **explicitly**, as a whole object, never as a partial
      draw. Its reason is `hlod_instance_reserve_exceeds_object_share`.
    - Refusals are counted by `hlod_instance_refused_objects` (per frame) and
      `hlod_instance_reserve_refusal_frames`.
    - The node can query its own refusal state, so gameplay code can react.
    - The world keeps its floor `F` and keeps drawing.
    - Objects are never dropped as a group just because one of them does not fit: objects come first
      (decision 3). Stated per-object priorities that override the importance order are F3.
  - Streamed/paged bundles size the sorter from `gs_hlod_bundle::relative_capacity`, the world + admitted-instance
    draw budget bounded by `max_splats` and the view cap (#1417). Whole-tree bundles retain
    `max(canonical_capacity, relative_capacity)` because they can also sort every leaf and every row's asset.
- **The value of `F`** is set and justified in PR1b. Exposing it as a project setting is a settings
  change and is R3 (F3); PR1b may ship it as a named constant.

### 4.6 Domains that stay refused on the HLOD route

Wind and sphere effectors (`publisher.cpp:1517-1524`, `:1930-1932`), painterly, the shadow instance
filter, and non-main or multi-view passes (`:1923-1926`) stay refused, each with its typed reason. The
mislabel at `:1930-1932` is fixed: loss of exclusivity no longer exists, and effectors keep their own
key. Each domain is lifted in its own PR (F5). Under decision 1, every such refusal is a listed gap in
§8, not an accepted precondition.

### 4.7 Automatic route

Today HLOD runs only on the resident route. Under `route_policy = streaming` the plan records
`hlod_route_policy_chunk_streaming` (`renderer/gaussian_splat_renderer.cpp:1700-1705`). The runtime cut
is opt-in (`rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled`, default `false`, `lod/lod_config.cpp:400`), and the project
default `route_policy` is streaming (`core/gaussian_splat_manager.cpp:1008`). Under decision 5, a world
that carries an HLOD snapshot takes the HLOD route with its objects without either setting. That PR
states in its release note how the two settings behave afterwards (opt-out or removal).

---

## 5. Alternatives rejected

| Alternative | Why rejected |
|---|---|
| **(b) Merge the HLOD cut into the resident/chunk canonical route** | The canonical route uses absolute float positions, the non-relative shader permutation and 8 B `VisibleChunkRefGPU` with no per-draw offset. Drawing a cut there means adding `DrawnNodeGPU` and the camera-relative frame to it, which re-implements the HLOD route inside it. It would also need page-managed residency in an atlas packed whole per asset. A V4 paged world has no canonical payload at all (`publisher.cpp:279-285`). The whole-tree canonical bundle loses the cut, the parents and the 100 km frame. |
| **(c) Two routes per frame, composited** | #788 §5.2(2): with one colour and one depth per pixel, independent sorts cannot order transparent splats across routes. It contradicts "one depth sort". |
| **Keep exclusivity and warn (#788 Option 1 only)** | Violates decision 1. A warning names the defect; it does not draw the scene. Option 1 stays useful as a diagnostic (GR-21). |
| **Hard-reject world + nodes (#788 Option 3)** | Rejected in #788 §5.3, and it contradicts decision 1. |
| **Proxy meshes as splat shadow casters** | Overruled by decision 6. |
| **Instances take everything first, the world gets the rest** | The world could be starved to nothing by objects. Decision 3 gives the world a floor and refuses the excess explicitly. |
| **#855 first for every route** | Waived for the HLOD route by decision 4: #855 concerns the chunk route's cull, not the HLOD path, and keeping the order would leave paged worlds blank with any node. |

---

## 6. Tests that pin today's exclusivity

They change honestly; none is weakened.

- `tests/runtime/test_hlod_resident_main_view.gd` adds and removes a transient `GaussianSplatNode3D`
  and expects a rebuild. It stays valid, because adding a node changes the asset set. Its comment
  calling the world "exclusive" changes, and a sibling case asserts that a **transform-only** change
  does not rebuild.
- `modules/gaussian_splatting/tests/test_scene_director_submission_scaffolding.h:2235` ("World submission produces identity
  instance in build_instance_buffer_for_renderer") pins the world-only row of `build_instance_buffer_for_renderer`. It is
  unchanged until F1.
- `qa_stream_multi_asset.tscn` stays quarantined (`tests/examples/godot/test_project/scripts/qa_test_runner.gd:78-80`)
  until F1. The HLOD PRs do not prove chunk-route coexistence. (Later: the scene was deleted together with the
  chunk route it needed.)
- The reason keys `hlod_not_exclusive_world_submission`, `hlod_paged_not_exclusive_world_submission`,
  `hlod_exclusive_submission_lost` and `hlod_identity_shim_unavailable` are removed with their code
  paths in PR1b. The HLOD ADR lists the first one among the edit-route causes (§14.5.1); PR1b updates
  that list.

---

## 7. PR sequence

| # | PR | Class | Content | Evidence |
|---|---|---|---|---|
| PR0 | This ADR + amendments to the #788 and BV ADRs | R0 | Design record | Docs checks |
| **PR1a** | HLOD bundle becomes multi-row and multi-asset, with N = 0 instances | R2 | `hlod_bundle_bytes`, `hlod_build_bundle`, the prepared-contract check, the remap and the test observation hook take N rows and M assets. Exclusivity stays. | **Byte-identical output**: the existing HLOD tests pass unchanged; the bundle-bytes equality (`publisher.cpp:1330`) holds |
| **PR1b** | World + moving nodes on the HLOD route | R2 | Drop `instance_store.is_empty()` from the HLOD predicate (rename to `has_hlod_world_submission`); drop the single-row check; add the instance producer (§4.1–4.2), the generation split (§4.3), the idle rule (§4.4), the budget rule (§4.5), a per-frame `sort_dispatches_frame` counter and per-source drawn counts | CPU doctests (routing, rows, generations, ledger, budget split, offsets at 1 km and 100 km, draw list). A **C++ `[SceneTree][RequiresGPU]` doctest** with a V4 paged world and 8 moving instances in front of and behind it: `hlod_reason == "active"`, world and instance splat refs both > 0, one sort dispatch, pixel order verified, a background control; it **must be red on base**, proved by a rebuild and run on base. Missing stats fail, never skip. VRAM and frame time at 0 and 8 instances against base; a real-scan visual capture |
| **PR-auto** | Automatic HLOD route (decision 5) | R3 | §4.7, with a release note | Existing scenes before/after; release note |
| F1 | Canonical routes draw the world row with nodes; #855 root-caused | R2 | Always emit row 0 when a submission is renderable (`director.cpp:1744`, `:1967`, `:2114`); remove the primary-dense-id fallback (`render_streaming_orchestrator.cpp:160-164`); un-quarantine `qa_stream_multi_asset.tscn` | Runs in parallel with PR1a/b |
| F2 | Instances under HLOD | R2 (+R3 if the format gains instance-tree data) | Node assets with a baked tree become `SnapshotAsset`/`SnapshotInstance`; top-level instance tree (HLOD ADR §6.9) | |
| F3 | Per-object budget policy | R2/R3 | Per-instance caps, priorities, the floor as a setting, per-instance telemetry | |
| F4 | Picking | R2; R3 for the bound API | `SplatRef.instance_id` → row → `ObjectID`, per frame; a pick that returns a stable instance key | |
| F5 | Domains still refused on the HLOD route | R2 each | Effectors (`frame_anchor`), shadow instance filter, painterly, light views (with decision 6), extra views | |
| F6 | Runtime-profile scenario for world + moving instances | R3 | Registration in `tests/runtime/run_runtime_validation.py` | |

The splat shadow caster work (#1095, #1163) runs under decision 6 alongside this sequence; on the HLOD
route it needs the light-view producer of F5.

---

## 8. Game-rendering requirements GR-01..GR-21

Status vocabulary: **WORKS** (an existing gate or test exercises it; its latest result was not
checked here), **WORKS ALONE ONLY**, **PARTIAL**, **MISSING**. "Combined" means world + movable
objects + lights + shadows in one frame. **Today no requirement is WORKS in the combined scene.**

| ID | Requirement | Today | Key evidence | Path to WORKS |
|---|---|---|---|---|
| GR-01 | Static streamed world larger than VRAM (chunk and HLOD/V4) | PARTIAL | Never rendered above VRAM; HLOD pilot caps (`core/gaussian_splat_hlod_runtime_data.h:14-18`), opt-in (`lod/lod_config.cpp:400`), exclusive (§1.2) | BV program + this ADR |
| GR-02 | Movable objects in the same depth sort as the world | WORKS ALONE ONLY | Breaks with a world on every route (§1) | PR1a/b, F1 |
| GR-03 | Instancing and memory sharing | PARTIAL | Atlas packs each asset once; amortised SH cache shared across instances (#1245) | #1245, node-count benchmark |
| GR-04 | Spawn/despawn and asset swaps without hitches | PARTIAL | Transform churn avoids a repack; a new asset repacks the whole atlas; any spawn blanks a paged world today | §4.3; incremental atlas (BV segmented pool) |
| GR-05 | Picking/raycast against objects and the world | MISSING | The unused stub `InteractiveStateManager::pick()`, which always returned an empty result, is deleted; rays go through `GaussianSplatSceneDirector.intersect_ray()`; node AABB not bound (#1024) | F4 |
| GR-06 | Collision for objects and the world | MISSING | No physics use in module runtime code | Collider bake + streaming (#1193) |
| GR-07 | Animation/deformation of objects | PARTIAL (rigid, alone) | Rigid + uniform scale; wind/effectors refuse HLOD (`publisher.cpp:1517-1524`) | F5; per-producer deformation flags |
| GR-08 | Dynamic lights on splats | PARTIAL | Shared lighting applier; light caps clamp silently; no lit gate | Light-cap counter; lit gate |
| GR-09 | Splat shadows, cast and received | receive PARTIAL, cast MISSING | "The shadow raster currently rasterizes no splats" (`docs/architecture/lighting-system.md:101`); fail-closed `NO_CASTER_RASTERED` (`renderer/gaussian_splat_renderer.cpp:2071-2089`); HLOD refuses non-main passes (`publisher.cpp:1923-1926`) | Decision 6: real casters (#1095, #1163), HLOD light-view producer |
| GR-10 | Mesh↔splat compositing | WORKS ALONE ONLY | Per-splat scene-depth clip gated with one node; no splat depth write-back (#1025) | Depth write-back |
| GR-11 | Transparency, TAA/FSR, post-processing | PARTIAL | No splat motion vectors (#1025); `transparent_bg` under TAA/FSR2 (#989); static-camera instability (#1240) | Motion vectors, #1240 |
| GR-12 | LOD and streaming for objects and world under one ledger | MISSING | Objects resident-only since #232; HLOD has its own byte limit; no device ledger yet | §4.5; BV D-11 widened |
| GR-13 | Editor workflow | PARTIAL | Same coexistence break in the editor preview; no warning (#788 Option 1 not implemented) | #788 Option 1, PR1b, F4 |
| GR-14 | Export | PARTIAL | Windows template published; Linux template not in the release list; GSQ design only | BV GSQ chain; export smoke |
| GR-15 | Frame targets in the combined scene (3080 p95 ≤ 25 ms / p99 ≤ 33.3 ms; 3090 p95 ≤ 16.7 ms / p99 ≤ 20 ms) | MISSING | Never measured combined; the combination does not render | GR-18, then BV P4 measured in GS-COMBINED-1 |
| GR-16 | Multi-view (split screen, second camera, XR) | PARTIAL | HLOD refuses `view_count != 1` and non-main passes (`publisher.cpp:1923-1926`); XR composite fails (#1160) | Per-view producers under one ledger |
| GR-17 | Several worlds per scenario | MISSING | A second live world loses arbitration (`director.cpp:2444`) | Out of scope here (BV ADR §1.3) |
| GR-18 | Frame-coherent measurement | MISSING | Pass values up to 120 frames old count as valid (`renderer/tile_renderer.cpp:2999`); `frame_gpu_timing_valid = frame_total > 0` (`:3026`); #530 | BV-04b widened |
| GR-19 | Temporal stability | PARTIAL | #1240, #1131 | BV-25 |
| GR-20 | Scene switch and teardown without stalls | PARTIAL | Destructor dispatch can block (#588) | #588 |
| GR-21 | No silent source loss | MISSING | The world row's absence produces no reason (`director.cpp:1744`); the resident skip is a `WARN_PRINT_ONCE` (`renderer/gaussian_splat_renderer.cpp:2669`) | #788 Option 1; per-source `dropped_sources` counter |

---

## 9. GS-COMBINED-1 hard gate

GS-COMBINED-1 is the scene a game uses. It is the acceptance scene for decision 1. Its harness and
lane are **R3** (gate machinery and workflow) and land as their own PR; this section is the spec.

### 9.1 Lane

- It runs on PR, push and schedule, split into **two jobs** so that the required status and the
  runner trust boundary both hold:
  - **The trusted GPU execution job** runs on the 3080 runner and carries the per-job fork guard
    (`github.event_name != 'pull_request' || head.repo.full_name == github.repository`). Untrusted
    fork code never runs on the persistent self-hosted runner (`docs/governance/review-policy.md:59-66`,
    the same guard as `.github/workflows/release_ci_runtime.yml:43`). A fork PR is validated only
    after a maintainer moves it to a same-repository branch.
    Since 2026-12-23 a second job with the same guard compiles the editor on a runner without the
    `gpu` label and hands it over pinned to commit, run id and SHA-256. The execution job compiles
    nothing. The status job needs both and passes only if both succeeded.
  - **The required status job** runs on a hosted runner. It `needs:` the execution job and has
    the job-level condition **`if: ${{ always() }}`** and no other. A job with `needs:` is skipped
    when its dependency is skipped or fails, unless its job-level condition overrides that, and a
    skipped job would satisfy a required check. A step-level `if: always()` cannot start a skipped
    job. `always()` is the only job-level condition allowed here, because it can never skip the
    job. Inside the job, a step reads `needs.<execution job>.result` and is fail-closed. It passes
    only if that result is `success` on this head. If the execution job is skipped, as for a fork PR, the status
    fails with the reason `gs_combined_requires_trusted_branch`. If it is cancelled or fails, the
    status fails too.
- Optimized build with tests enabled.
- **Variant A:** the way of a large world: a plain file, its V4 package from the out-of-core builder with the GSQ codec, and
  the route settings of a new project. **Variant B:** the same content as a V4 paged HLOD world, baked in memory and stored
  exactly. Until PR-12 variant A was a chunk-streamed plain world.
  Both run on every trigger, pilot scale first.
- Deterministic: fixed seed, fixed camera spline, 600 frames, fixed timestep, pinned settings file,
  cold cache for variant B.

### 9.2 Content

- The world (≥ 1 km², SH3), from the BV generator.
- 32 `GaussianSplatNode3D` (4 assets × 8 instances) on scripted paths, at least 8 interpenetrating world
  geometry, each with 16 tracer splats at known positions.
- One designated picked object under a scripted cursor ray.
- One skinned mesh character in front of, inside and behind world foliage.
- One directional light with shadows and 4 omni lights with shadows.
- Shadow receivers: a mesh floor under a splat object, splat ground under a mesh, a splat object over the
  splat world.

### 9.3 Assertions (every frame unless stated)

**Fail-closed rule.** Every counter is **present and fresh** (frame serial = current frame) in the
stats. A missing key, a stale serial, a NaN or an empty frame list fails; it is never a skip. The harness
asserts that it ran 600 frames and that each assertion family evaluated on ≥ 590 frames, so a run that
executes nothing fails.

| ID | Family | Assertion |
|---|---|---|
| A1 | Sources | `world_drawn_splats > 0`, and `object_drawn_splats[i] > 0` for every object in the CPU-computed frustum mask |
| A2 | One sort | World and object splats enter one overlap sort: one sort dispatch per view, `sort_input_sources ⊇ {world, objects}`, no second splat composite pass |
| A3 | Route | `route_skip_reason == "none"`; `hlod_reason == "active"`; `dropped_sources == 0`; no log line matching `frame skipped`, `not_exclusive` or `identity_shim` |
| A4 | Interpenetration | 8 pixel probes where world and object splats alternate in depth match a CPU-sorted reference within 3/255 |
| A5 | Transforms | Tracer centres within 0.5 px of the CPU projection; each of the 512 tracers is measured or excluded for a named reason, a frame that does not add up fails (#1694) |
| A6 | Picking | `pick` returns the target whenever it is under the cursor; `partial` only for non-resident regions |
| C1–C3 | Compositing | Character mask in front, inside and behind foliage against a depth-prepass reference |
| L1–L3 | Lights | Each light's ROI luminance follows its intensity ramp (Pearson r ≥ 0.95); `lights_dropped == 0` |
| S1–S4 | Shadows | `shadow_casters_rastered[light] > 0` on the latest draw of each shadowed light (S1 below); receiver ROI luminance ratio ≤ 0.6 in the three setups; `NO_CASTER_RASTERED == 0` |
| B1 | Budget | Ledger sum equals the device allocation less Godot's own measured baseline within 2 % (note below), stays within budget; `silent_truncation_frames == 0` |
| T1 | Stability | A 120-frame **frozen-scene** segment with TAA off. Every time-dependent input is frozen for the segment: the camera, object transforms and scripted paths, character animation, light intensities and positions, wind and effectors, and the scene time handed to shaders. Pass: 0 frames differ from the segment's first frame. The harness asserts that the inputs really were frozen (their per-frame digests are equal); a segment whose inputs changed is INVALID, not a pass |
| P1–P3 | Performance | Frame-coherent p95/p99 against GR-15. Report-only until the BV calibration, but with a **hard** validity check that timing is complete for ≥ 99 % of frames |
| V1 | Multi-view (variant job) | Split screen: A1–A4 per half |

**S1 cached shadows (owner decision 2026-12-28, #1424).** The sun must draw every frame. Each omni lamp may
keep its own last measured shadow while Godot reuses it. After the scene is ready the harness moves the four
shadow-casting roofs 25 cm within their respective lamps' ranges for one draw, then restores them for a second draw.
Both draws must be fresh and complete for each lamp. The restored draw starts that lamp's history for this run.
A later drawing replaces it even if the new one fails. A missing measurement, a partial redraw or a face without
casters or proof of emptiness fails S1. The 600 measured frames and all receiver limits stay the same.

**B1 baseline (owner decision 2026-12-14).** `device_allocated_bytes` counts every device buffer, Godot's own
included; alone they are 8 % of variant B, so the ledger could never meet 2 %. The harness therefore measures them in
every run: same renderer, resolution, lights, meshes and shadows, before the first splat node exists. B1 compares the
ledger with `device − baseline`, and the 2 % is 2 % of that difference.

- Never a constant. A missing, zero, unsettled or too large baseline fails B1 with its own code.
- Never after the splats are removed: splat buffers of 100 MB (A) and 219 MB (B) were still alive then.
- Buffers only. The device value holds no Godot textures, so subtracting them would hide splat memory.
- A splat node or a live splat renderer during the measurement refuses the baseline.
- Limit of the method: a device buffer that no splat node and no renderer owns counts as Godot's. One as large as the
  unexplained rest would hide that rest.

### 9.4 Forcing controls (each must make the gate fail, in the same job)

1. Restore `instance_store.is_empty()` exclusivity → A1 or A3 fails.
2. Drop the objects from the sort input (debug flag) → A2 or A4 fails.
3. Disable the shadow caster pass → S1 fails.
4. Delete the stats key `object_drawn_splats` → the fail-closed rule fails.
5. Freeze one pass timestamp for one frame → the P-family validity check fails.
6. Make `pick` return no hit → A6 fails.

A family whose subject is not built yet (for example picking before F4) **fails**; it does not skip.
Until every family passes, GS-COMBINED-1 reports which requirements are not met. That is the honest
status of decision 1.

---

## 10. Consequences

- The #788 ADR's Option 2 is no longer deferred for the HLOD route; its §5.2 constraints are answered
  here: (1) the single-value route API is kept and the HLOD route carries all producers; (2) compositing
  is solved by one sort, not by composite ordering; (3) #855 first is waived for HLOD only.
- The BV ADR no longer lists instanced worlds as a non-goal; its producer set, ledger, milestones and
  invariants are amended to match (dated note in its "User decisions" section).
- Every new precondition of the form "only with an exclusive world, one instance or no other nodes" is
  a blocker for maintainer review before it is built (decision 1).

## 11. What is not verified here

- Which side vanishes on the chunk route in a world + node scene. Code reading says the world row is
  missing; #788 §3.2 says the instance side. One GPU capture with different fixtures on both sides
  settles it (F1).
- Lighting and shadow receive on the HLOD route.
- Whether HLOD enforces the uint16 quantized chunk-id limit once instance chunks are appended.
  **Answered by reading (2026-11-11):** it does not. The quantized node pack casts the node
  index to `uint16_t` with no range check (`renderer/hlod_node_pack.cpp:98` at `91cdcd1e4f9`);
  see §12.6.5. Refs #1413.
- The cost of a whole-atlas repack on asset spawn (O(total atlas) by code; not measured).

---

## 12. Route retirement decision (D-2)

- **Status:** Accepted — decided by the owner on 2026-11-10. The owner's confirming comment on the PR that adds this section and its merge confirm that the recorded text matches the decision (see **Confirmation** below).
- **Refs:** decision D-2 of the 2026-11 codebase audit; findings I-02, I-03, D-01, D-06, D-07
  and J-19.
- Claims in this section were re-read at `b58bbe35d1f`.

### 12.1 Problem

Sections 1 to 11 decide that the world and node instances share one draw list on the HLOD
route. They do not decide whether the other routes stay. Today a frame can take one of these
paths:

- the **resident canonical** route;
- the **chunk-streaming** route (`renderer/render_streaming_orchestrator.cpp`,
  `core/gaussian_streaming.cpp`, `core/streaming_global_atlas_registry.cpp`), the project
  default under `rendering/gaussian_splatting/streaming/route_policy`;
- the **HLOD** route, for a world with an HLOD snapshot when no refusal applies;
- for compositing, the pre-upscale hook and the **legacy post-scene composite**
  (`interfaces/output_compositor.cpp`, used for forward mobile, multiview and probes).

The HLOD route refuses a setup through `GaussianSplatRenderer::hlod_streaming_unsupported_reason()`
(in `renderer/resident_instance_contract_publisher.cpp`), whose keys
`lod/hlod_auto_route.h` publishes. A refused setup falls back to another route. So every
feature lands on three to four routes, and each route drifts: chunk-route LOD draws a prefix
and does not reduce VRAM (D-01, D-06); a rotated or translated world loses HLOD (D-07); one
wind or effector setting moves a streamed world off HLOD (I-02); splat shadows exist on the
HLOD route only (I-03); the legacy composite is the path that dropped splats for scaled
viewports (J-19).

### 12.2 Options

- **Option A: one route.** The HLOD streaming route, with the resident case as a degenerate
  cut and a single `TileRenderParams` producer (#788 Option 2, as adopted in §3).
  - Cost: finish the migration; delete the chunk route and the legacy composite.
  - Enables: feature parity by construction; one place to test.
  - Limits: every refusal in `hlod_streaming_unsupported_reason()` must be lifted before the
    fallback it protects can be deleted.
- **Option B: keep the routes and require parity.** Every feature PR covers all routes, with
  a parity test.
  - Cost: feature work multiplied on every PR, for the life of the project.
  - Enables: no route is deleted; existing setups keep their path.
  - Limits: parity rests on a test every PR must extend; drift returns where it does not.

**Audit recommendation: A.** The refusal list in `hlod_streaming_unsupported_reason()` is
the work list.

## Owner decision (D-2)

- **Option chosen:** **A, one route.** HLOD streaming is the product route, with the
  resident case as a degenerate cut and a single `TileRenderParams` producer. The
  chunk-streaming route and the legacy composite are deleted.
- **Decided by:** the owner, 2026-11-10.
- **Recorded in:** the owner's answer in the 2026-11-10 session, recorded in this section.
  Sections 1 to 11 were accepted separately
  (maintainer decisions, 2026-11-04) and are not affected.
- **Confirmation:** the pull request that adds this section, [#1399](https://github.com/klausi3D/godotGS/pull/1399), was opened from the owner's
  account (`klausi3D`), as every agent PR here is, and GitHub does not let a PR's author
  approve it (see "Require review from Code Owners" in
  [GitHub settings](../governance/github-settings.md)), so an approving review cannot be
  obtained. The confirmation is the one practised for the owner's OK
  ([Review and merge policy as practised](adr-review-merge-policy.md)): a
  [comment on #1399](https://github.com/klausi3D/godotGS/pull/1399#issuecomment-6778694507), posted from `klausi3D` on 2026-11-10 by
  the coordinating agent, quotes the owner's OK given in the coordination session that day
  (“ja ich stimme den adrs zu. so machen wir es erstmal.”) and states that the owner confirms the recorded text of decisions D-1 to D-8
  matches the decisions; `klausi3D` then merged #1399 (`821c17e4e6c`).
- **Rejected:** B. It keeps every existing path working without a migration, at the cost of
  multiplying every feature by the number of routes.

### 12.3 Work list and order

This record schedules no code. The tasks below each cite this section.

1. **Refusal table** (CLN-RT01-1). Each refusal key gets an owning task, and a test derives
   the key set from source so the table cannot drift. At `b58bbe35d1f` the keys of
   `hlod_streaming_unsupported_reason()` are `lod_disabled_canonical_leaves`,
   `shadow_instance_filter`, `unsupported_view_or_material` (painterly),
   `deformation_or_instance_domain` (wind and sphere effectors) and
   `unsupported_instance_transform_domain`. `GaussianSplatWorld3D::_hlod_auto_route_refusal()`
   and `plan_world()` add world-level keys, including `hlod_world_transform_unsupported`.
2. **One `TileRenderParams` producer** (CLN-RT02, I-07).
3. **Lift the refusals** (CLN-RT03, I-02, D-07): rigid world transform (CLN-RT03-1), wind
   (CLN-RT03-2), sphere effectors (CLN-RT03-3), painterly (CLN-RT03-4). The keys without a
   task at this date (`lod_disabled_canonical_leaves`, `shadow_instance_filter`) get one in
   step 1.
4. **Retire the chunk-streaming route** (CLN-RT07, takes D-01 and D-06), after step 2 and the
   streaming evidence task CLN-EV03.
5. **Retire the legacy post-scene composite** (CLN-RT05, J-19), after the platform decision
   D-3.

Splat shadows on the one route (I-03) are the shadow track, CLN-LT02.

### 12.4 Consequences

- CLN-RT04 (chunk-route LOD fix) and its children are void: they assumed the chunk route
  survives. Their findings D-01 and D-06 move to CLN-RT07.
- §3 is unchanged. Decision 4 schedules a parallel fix of #855 on the chunk route (F1 in §7).
  Under this decision the chunk route is deleted, so that fix and the retirement now overlap;
  the owner rules on F1's chunk-route part.
- The [Worlds beyond VRAM](adr-beyond-vram-worlds.md) ADR (Proposed) uses the chunk route as
  the flat arm for tree-less worlds. The beyond-VRAM program continues in parallel (owner
  decision D-8); how tree-less worlds reach the one route is not decided here. *Decided on
  2026-11-11 in §12.6.3: through an automatically built tree.*
- The [#788 ADR](adr-single-route-per-frame-node-coexistence.md) carries a status line that
  points here.

### 12.5 Out of scope

- Deleting or migrating any route: the tasks in §12.3 do that and carry their own evidence.
- How the resident case becomes a degenerate cut, and when the resident canonical code is
  removed. The owner's answer names two deletions, the chunk route and the legacy composite.
- Scheduling CLN-RT07 against open beyond-VRAM PRs. Under owner decision D-8, a task that owns a
  path an open beyond-VRAM PR holds is not dispatched.

### 12.6 Target architecture of the one route (Option D)

- **Status:** Accepted — decided by the owner on 2026-11-11. The owner's confirming comment on
  the PR that adds this section and its merge confirm that the recorded text matches the
  decision (see **Confirmation** below).
- **Source:** an architecture review of the D-2 backend question, written on 2026-11-10 against
  `91cdcd1e4f9` (code and ADR reading only; no build, GPU run or test run). The review is a
  working note outside the repository; the decision and its reasons are recorded here.
- **Base:** code `file:line` citations in this section were re-verified for D2-0 at
  `316cf0178b3d1964f81e72005f0ae07f21f65b20`.
- **Evidence status:** the D2 amendment in §12.6.6 records the owner-supplied lane result; the
  local measurement in §12.6.4 is marked **[M]** with its source. D2-0 runs no build or GPU lane.
  Statements about runtime behaviour that are not a direct reading of code are marked
  **[inference]**; acceptance of the design is not implementation or rendering evidence.

#### 12.6.1 Decision

One route, one residency owner, one page store with one read service, one cut:

1. **Residency.** `NodeResidency` (`lod/hlod_node_residency.h`) is the single residency core of
   the one route, over `GaussianAtlasAllocator` and a pool sized once from the streaming budget
   inside the device ledger. This is [Worlds beyond VRAM](adr-beyond-vram-worlds.md) D-1 with its
   Step C pulled forward.
2. **Under it** move the layers the beyond-VRAM program built beside the chunk route: the GSQ
   codec (`io/gsq/**`), the GSQ page source (today `core/streaming_gsq_chunk_payload_source.*`),
   `PayloadReadService` (`io/gs_payload_read_service.*`) and decode on worker threads straight
   into the GPU record. `GaussianAtlasAllocator`, the device ledger and the flythrough lane stay.
3. **On top of it** sits the HLOD cut (`ViewSet` / `CutHistory`), with the producers of §4 (world
   cut, node instances; later per-asset trees and light views).
4. **`GaussianStreamingSystem` is deleted at the end of the migration**, as a selection, residency
   and render path: its upload pipeline, regulator, visibility and eviction controllers, atlas
   registry, pool growth, prefix LOD and `render_streaming_orchestrator`.

**Clarification of D-2.** "The chunk-streaming route is deleted" means item 4. It does not mean
the layers in item 2; they stay and move under the one route.

#### 12.6.2 Why

- The alternative of keeping the chunk stack as the backend under the HLOD cut was already
  rejected by the BV ADR ("Chunk streamer as the seed", D-1 alternatives): its unit is a fixed
  64k chunk with LOD as a draw count, it has the regulator ratchet, and it has no per-node
  generations. The cut needs a per-node resident mask, whole-transition admission of a parent's
  missing children and protection of drawn nodes and their ancestors
  (`lod/hlod_node_residency.h:154-165`); `NodeResidency` has them, the chunk stack does not.
- The route-neutral layers do not depend on `GaussianStreamingSystem`: `PayloadReadService`'s
  first runtime caller is the GSQ page source (`io/gs_payload_read_service.h:20-21`). Rebuilding
  them for the HLOD route would discard working code and the codec evidence.
- Keeping two routes with parity was rejected by D-2.

#### 12.6.3 Tree-less (flat) worlds reach the route through an automatically built tree

Tree-less worlds reach the one route through an **automatically built rule-1 tree**. D2 builds it
offline in the producer binary from the plain-GSQ file, using a tiled `sat` merge of children's
payloads for interior nodes, with no error raster. This supersedes importance-prefix selection
(owner decision, §12.6.6). Rule 1 is the existing merge-only identity
(`core/gaussian_splat_hlod_tree.h:57-69`); the merge defines the geometric error and needs only
child payloads (`core/gaussian_splat_hlod_merge.h:190-200`), so stitching needs no descendant-leaf
prefix reads. The full rule-3 quality bake stays the shipping path, but is not required for M3.

The input chunks are re-cut into fixed-lattice octree leaves; GSQ chunks are not reused as
leaves. The output is a separate ordinary V4 GSQ package plus a sidecar manifest, leaving the
plain input unchanged. D2 builds neither from the generator nor during import or runtime.

**Not a leaves-only degenerate cut**, for these reasons, read from the contracts
**[inference, not run]**:

- The selector publishes a complete cut or nothing: every non-COMPLETE/EMPTY status has
  `selected_count` 0 (`lod/hlod_runtime_selection.h:45-46`). Residency admits a parent's missing
  children as one whole transition, "every run is allocated or none is"
  (`lod/hlod_node_residency.h:160-165`). A tree-less world is one synthetic parent with thousands
  of children, so after a teleport the whole visible set would be admitted and loaded as one
  transition, with no coarse image meanwhile.
- If the visible leaves exceed the drawn budget there is no coarser frontier to fall back to, so
  the view draws nothing. Tier A's needed sets reached 449 chunks
  ([Worlds beyond VRAM](adr-beyond-vram-worlds.md) G-c), far above a drawn budget of 1M–4M splats.
  The chunk route hides this with prefix LOD, which D-2 deletes.
- Leaves are capped at 16,384 splats (`core/gaussian_splat_hlod_tree.h:45`), so a flat world needs
  re-cutting into leaves either way.

A leaves-only cut is used only if a CPU-only spike (the selector over a one-level tree with Tier
A's leaf table at the eight checkpoint poses) shows that it publishes a complete cut within budget
at every Tier A checkpoint. This leaves-only S1 control runs within D2-4 alongside the auto-tree
oracle cut; its outcome is pending, not inferred from the contracts above.

#### 12.6.4 Migration order and milestones

The owner set this order on 2026-11-11 (see the owner decision below). It replaces the full M2
program on the chunk route with a gate repair and one frozen reference run.

1. **Gate repair (route-neutral).** The beyond-VRAM lane's gates are repaired before any
   reference is recorded:
    - a needed chunk or node counts as **served only when it is GPU-resident**;
    - checks run **during movement**, not only at the stops;
    - the probe captures **screenshots**;
    - a **drawn-fraction / coverage** measure is added. It is report-only, like the other
      beyond-VRAM gates, until it is hardened.
2. **Frozen chunk-route reference.** One Tier A run on the chunk route with the repaired gates;
   its run id and gate values are recorded in the BV ADR ([§10, M3](adr-beyond-vram-worlds.md):
   three runs, 2026-12-16). This replaces the full M2 program on the
   chunk route: BV-13b, BV-C6 and BV-14 are no longer done in full there, and only their
   route-neutral parts carry over (gates and the settle oracle; the GSQ codec work). After the
   run, only fixes the reference needs land on chunk-only code.
3. **Option D migration:**
    1. Shared layers move under the HLOD streamer: read service, GSQ node payloads through the
       common page store, a bounded ready queue, worker and upload sizing, decode telemetry.
       Proven on T0 against the same T0 on the chunk route.
    2. The HLOD route scales: the cap blockers in §12.6.5.
    3. Out-of-core writer and tiled rule-1 auto tree for tree-less input (D2-0–D2-5; §12.6.6).
    4. **M3 = Tier A auto tree on the one route**, after #1417 is fixed, measured against the
       frozen reference of step 2, also in GS-COMBINED-1 variant B. G1, G2a, G4 and G10 keep
       their thresholds. G6 and G6t are
       re-registered with a settle definition for a cut and are not looser than the reference
       without an owner disposition. That re-registration is its own PR under the BV ADR §8.4
       guard; this section changes no threshold or gate.
    5. Lift the refusals (§12.3 step 3), collapse selection, re-home the GPU tests.
    6. Delete the chunk route and the legacy composite (§12.3 steps 4 and 5).

Steps 3.1 to 3.3 can run in parallel.

**Route-neutral work that continues alongside:** the GS-COMBINED-1 S1 per-light shadow caster
counter (engine; Refs #1313). #788 (the world missing next to node instances) is re-checked on
the HLOD route, not patched on the chunk route.

**Why the order changed.** A local Tier A flythrough on 2026-11-11 showed holes, a fill order
that does not run from the camera to the horizon, and seam flicker, while every gate passed. A
read-only diagnosis at `91cdcd1e4f9` traced this to the chunk route and to blind spots in the
gates:

- The chunk route's LOD is a prefix of each chunk: `effective_count = count / splat_skip_factor`
  (`core/streaming_visibility_controller.cpp:958`). On the lane it drew 1/8 density beyond about
  100 m, and the drawn fraction was 0.14–0.51 **[M, local run, not recorded in the repository]**.
- Content ends at the lane's 400 m far plane ([Worlds beyond VRAM](adr-beyond-vram-worlds.md) G-c).
- Each chunk switches LOD level directly from its distance, with no hysteresis
  (`core/streaming_visibility_controller.cpp:943-949`).
- At the time of that diagnosis, the settle oracle counted queued and in-flight chunks as
  served and was checked only at the eight stops. The legacy condition remains at
  `core/gaussian_streaming.cpp:3573-3574`; the current GPU-residency measure is separate
  (`core/gaussian_streaming.cpp:3555-3571`).
- G11 compares against a reference at the same LOD, and G11h covers the HLOD arm only.

A full M2 program on top of these gates would certify the defects it cannot see.

#### 12.6.5 Known blockers to raising the HLOD caps

The HLOD route is capped today at 1,048,576 leaf splats, 1,572,864 payload splats and 32,768 nodes
(`core/gaussian_splat_hlod_runtime_data.h:14-16`, enforced for paged admission as
`hlod_source_admission_limit` at `core/gaussian_splat_world.cpp:1193-1195`) and at 512 MiB of
HLOD-owned GPU bytes, which also bounds the streamed atlas (`:18`; passed as the HLOD-owned cap
into the page budget at `renderer/resident_instance_contract_publisher.cpp:2220-2222`, and the
candidate refused above it at `:2245`). Raising them is blocked by:

> **Status (D1, 2026-11-11, PR #1416):** the count caps are now structural: the payload must fit a
> uint32 (`MAX_PAYLOAD`) and the node count the V4 reader bound of 1,048,576 (`MAX_NODES`), checked
> by `gs_hlod_runtime::source_admission_refusal()`. The 512 MiB cap is split: a whole-tree bundle
> keeps it as a deliberate budget (`rendering/gaussian_splatting/lod/hlod_whole_tree_vram_budget_mb`),
> a bundle of objects without a world only when the project sets that value (#2035; they have no tree to stream),
> a streamed bundle is capped by the device ledger limit and the atlas limit. The quantized record
> stores the full 32-bit node id (first item below). The other items below are still open.

- **16-bit node id on the quantized path.** `renderer/hlod_node_pack.cpp:98` passes
  `uint16_t(p_node)` as the quantized chunk id with no range check, into the `uint16_t chunk_id`
  of `PackedGaussianQuantized` (`renderer/gaussian_gpu_layout.h:389`). It is safe only while the
  node cap is 32,768; above 65,535 nodes the id truncates silently **[inference]**. The chunk
  route refuses the same case explicitly (`core/gaussian_streaming.cpp:4293-4299`). The PR that
  raises the node bound adds a guard and boundary tests at 65,535 / 65,536. Refs #1413.
- **Per-frame O(N) in `NodeResidency`.** Eviction candidates, stale-load cancel and stats loop
  over every node (`lod/hlod_node_residency.cpp:179`, `:223`, `:285`, `:545`, `:558`); BV-15.
- **In-core V4 writer.** `GaussianSplatHlodPagedSource::write_package` takes "a resident, complete
  HLOD world" (`io/gaussian_splat_world_paged.h:151-154`); the out-of-core writer has no V4 mode
  yet (`io/gs_world_writer.h:29`, BV-18a). Tier A cannot be baked on this route today.
- **Raw V4 reads without the read service.** The HLOD streamer reads each node through
  `read_node_payload()` (`renderer/hlod_node_streamer.cpp:127`), which opens a new `FileAccess` per
  call (`io/gaussian_splat_world_paged.cpp:747`).
- **Unbounded ready queue and untested throughput.** Packed payloads waiting for upload are outside
  the 8 MiB read cap (`renderer/hlod_node_streamer.h:46-51`); the defaults of 32 MiB per frame and
  16 jobs (`:44-45`) have never run above 512 MiB.
- **Pool addressing.** Uploads use a `uint32` byte offset (`renderer/hlod_node_streamer.cpp:489`),
  and the page budget refuses `pages * page_splats > UINT32_MAX`
  (`renderer/resident_instance_contract_publisher.cpp:2224`).

Risks at scale that do not block the caps but must be watched before M3: no cross-fade
(`DrawnNodeGPU::fade` is "written as 1.0 and not read yet", `renderer/gaussian_gpu_layout.h:272`),
and no compaction (`fragmented_groups`, `lod/hlod_node_residency.h:141`).

#### 12.6.6 D2 amendment: owner decisions (2026-11-11)

**Accepted by the owner, verbatim:** "das passt starte das bitte so".
The decision accepts Q1–Q7 of §9.2 of the external design source
`Z:/docs-remediation-notes/architecture-2026-11-10/D2_AUTO_TREE_DESIGN.md`, read in full for D2-0.
The accepted decisions are recorded here so the working note is not needed to interpret them:

| Question | Accepted decision |
| --- | --- |
| **Q1 — interior rule** | Rule-1 `sat` merge, not importance-prefix selection. Thinning causes today's far-field holes; merging preserves coverage, supplies the cut's geometric error and permits a local stitch from tile-root payloads. No new bake rule or error raster. |
| **Q2 — M3 world** | The auto tree is **the Tier A world for M3**. A rule-3 quality bake of Tier A is not required for M3. |
| **Q3 — plain cache** | Accept **one batched re-prime of the plain worlds** if BV-18a/BV-C4 must edit `gs_world_writer.*` or `gaussian_splat_world_format.h`. Prefer separate auto-tree sources and `TREE_SOURCES`; do not evade source-fingerprint invalidation. |
| **Q4 — runner prime** | **90 min** deadline, **20 GiB RAM**, **12 GiB scratch**, **12 GiB output**, **12–24 workers**. The bounded-job contract and remaining manifest requirements are in [HLOD streaming §15.2](adr-hlod-streaming.md#152-bounded-job-contract). |
| **Q5 — import** | An auto tree at import for `res://` paged-GSQ worlds comes later and is outside D2. |
| **Q6 — identity** | Pin bake digests **per toolchain**, with portable tiled-versus-in-core identity tests as the proof; do not claim cross-platform bake byte identity. |
| **Q7 — leaves-only** | Run the leaves-only S1 check **within D2-4**, at the eight Tier A checkpoint poses with the frozen drawn budget. |

**Reason for replacing prefix selection.** Today's chunk route draws far chunks as
importance-thinned prefixes, the same mechanism as importance-prefix selection. That thinning
is what opens today's far-field holes, as measured in
[lane run 43001272885](https://github.com/klausi3D/godotGS/actions/runs/43001272885)
(G16: needed chunk not GPU-resident in **51.49 % of moving frames**;
**drawn < 0.5 × expected in 4492 of 4614 samples**) **[M, owner-supplied lane result]**.
The HLOD ADR's measurement supports the mechanism: "Uniform thinning (C) loses coverage" and
"the grass patch becomes a see-through speckle"
(`docs/architecture/adr-hlod-streaming.md:208-210`, re-verified in the current tree;
[HLOD streaming §5.2](adr-hlod-streaming.md#52-image-quality-at-equal-budget-region-of-change-crop-psnr-db-ssim)).
Repeating thinning in auto-tree parents would retain that cause of holes; this is why the owner
chose the rule-1 `sat` merge. The decision and lane result do not yet prove that the future auto
tree renders correctly.
Distant vegetation can become softer with `sat`; M3 must still provide screenshots and the
repaired gates' drawn-fraction evidence against the frozen chunk-route reference.

The dependency-ordered **D2-0–D2-5 PR split** and required evidence are recorded in
[Worlds beyond VRAM §10, P3](adr-beyond-vram-worlds.md#p3-hlod-at-scale-m3).
BV-18a/b supply out-of-core V4 writing and W13; **BV-C4 is required for Tier A** (uncompressed
V4 is too large). D2-1/2 can proceed alongside that writer/codec work. Loading and streaming
Tier A for M3 additionally need D1's shared layers and cap work, including BV-16a, and
**[#1417](https://github.com/klausi3D/godotGS/issues/1417) must be fixed before M3**.
D2's CPU preparation and oracle checks alone make no rendering claim. This R0 amendment
changes no code, workflow, guard, threshold or runtime acceptance gate.

#### Owner decision (Option D)

- **Question put to the owner (2026-11-11):** "Option D als Zielarchitektur annehmen?"
- **Answer:** "1. ja".
- **Program order (2026-11-11):** to the proposal "start Option D now; first repair the gates,
  freeze the chunk route as reference instead of the full M2 program", the owner answered "gut .
  dann mache die vorarbeit bis an option d heran." This is the order in §12.6.4.
- **Decided by:** the owner, 2026-11-11.
- **Confirmation:** the PR that adds this section is opened from the owner's account
  (`klausi3D`), as every agent PR here is, so an approving review cannot be obtained. The
  confirmation is the one practised for the owner's OK
  ([Review and merge policy as practised](adr-review-merge-policy.md)): a confirming comment on
  that PR from `klausi3D` and its merge by `klausi3D`.
- **Rejected:** keeping the chunk stack as the backend with the HLOD cut on top; discarding the
  GSQ codec, read service and decode path with the chunk stack; two routes with parity (D-2).
- **Not decided here:** the container change for GSQ node payloads (BV ADR amendment of
  2026-11-11, decided in BV-C4); the code PRs carry their own risk class and evidence.

### 12.7 Degenerate cut and canonical retirement

- **Status:** Accepted — decided by the owner on 2026-11-27 (see
  [Owner decision (OD-1 to OD-5)](#owner-decision-od-1-to-od-5) below). Acceptance of this design is
  not implementation or rendering evidence; each code PR in §12.7.4 carries its own evidence.
- **Source:** a read-only migration plan written on 2026-11-27 against `ae3a41df12b` (code reading
  only; nothing built or run). The plan is a working note outside the repository; the design, the
  PR list and the decisions are recorded here so the note is not needed to interpret them.
- **Base:** code `file:line` citations in this section were re-read at `a89ed71ced6`. Paths are
  relative to `modules/gaussian_splatting/` unless they start with `tests/` or `docs/`.
  `publisher.cpp` and `director.cpp` are as at the top of this record; `renderer.cpp` =
  `renderer/gaussian_splat_renderer.cpp`.
- **Evidence status:** every statement comes from reading code. **No statement rests on a GPU
  run.** Runtime claims are marked **[inference]**; the precondition of PR-1 (§12.7.4) is the first
  GPU check of them.

This section answers what §12.5 left open: how the resident case becomes a degenerate cut of the
one route, and when the canonical code paths are removed.

#### 12.7.1 Where the HLOD route stops today

The HLOD route needs a world submission with an HLOD snapshot. Without one, every entry point falls
back to a canonical path:

- `try_publish_hlod_resident_contract()` returns the canonical result when the opt-out is set, when
  there is no snapshot, or when there is no world submission (`publisher.cpp:2488-2499`).
- `_build_hlod_instance_rows_locked()` builds no rows without an active, renderable world
  submission (`director.cpp:2026-2029`), so a node-only scene has no row 0 and no bundle.
- `_is_hlod_shadow_route_owner()` requires a snapshot and a world submission
  (`renderer.cpp:2051-2059`). Otherwise the canonical shadow pass runs (`renderer.cpp:2446-2530`)
  and fails closed with `NO_CASTER_RASTERED` when it rasters nothing into the light view
  (`renderer.cpp:2495-2502`).
- The canonical routes emit the world row only when the scene has no node instances
  (`director.cpp:2104`; §1.1). **[inference]** A world without a tree next to one node therefore draws
  only the node on the chunk-streaming and resident routes.

**GS-COMBINED-1 variant A** (before PR-12) is therefore not a node-only scene. It is a chunk-streamed plain v3 world
plus node instances, pinned to `hlod_runtime_cut_enabled=false` and `route_policy=1`
(`tests/runtime/gs_combined_1_harness.gd:105-111`). By the reading above it draws the objects only.
The harness comments that PR-auto has not landed (`:97-99`, `:999`) are stale: PR-auto merged as
#1309. Variant A is redefined in PR-12 (§12.7.4); its predicates do not change.

#### 12.7.2 Design

**Cases.**

| Case | Answer |
| --- | --- |
| **C1** node-only scene | **Empty world row.** Row 0 is reserved with zero world records; P0 (the world cut, §4.1) is absent, the `ViewSet` is skipped, and the nodes are drawn whole as in PR1b. This is an explicit "P0 absent" mode of the publisher, not an empty snapshot: `core/gaussian_splat_hlod_runtime_data.*` is in the Tier A tree key (`TREE_SOURCES`). |
| **C2a** streamed or plain-GSQ world without a tree | The offline automatic tree (§12.6.3, D2). It stays on the chunk route until CLN-RT07 (PR-13). |
| **C2b** resident world without a tree | An automatic in-core rule-1 tree built at submission, with budgets and an explicit refusal (**OD-1**, PR-6). |
| **C3** bare renderer without a director | Not a product shape. Its tests move to C1 or C2b with their predicates unchanged. |

**The P0-absent mode.**

- **Rows.** Without a world submission the director emits a zero, non-casting row 0. This keeps
  `WORLD_ROW == 0` (`renderer/hlod_bundle_rows.h:28`) and the row-0 check of `rows_refusal()`
  (`renderer/hlod_world_instances.h:124`).
- **Snapshot and world nodes.** No snapshot is captured; the bundle has `world_nodes = 0` and the
  `ViewSet` is not run.
- **World floor.** The floor `F` (`renderer/hlod_world_instances.h:35-36`) applies only when P0
  exists. Applied without a world, it would cap the objects at half the view cap with nothing to
  protect (`renderer/hlod_world_instances.h:226-231`).
- **Shadow caster.** `GsSplatShadowCaster` works unchanged once its route predicates accept an
  objects-only bundle: `renderer.cpp:2051-2059`, `publisher.cpp:2488` and `publisher.cpp:3082`
  (and `_world_has_hlod_submission()`, `director.cpp:3360-3365`, if needed).
- **Light-view demand for objects** is cheap, because object assets are resident whole: per-light
  caster caps with an explicit refusal and a counter (PR-4). The caster pass already accepts a draw
  list that differs from the main view's (`inputs.view_draws`, `renderer.cpp:2359-2364`).
- **Light-view demand for the world** is a `ViewSet` per light plus multi-owner admission (the
  instanced-HLOD ADR's A7a/A7, PR-5).
- **A world that cannot be served.** When a world submission exists but yields no snapshot, the
  objects-only bundle reports it explicitly as `hlod_world_without_snapshot:<cause>` and counts the
  frame in `hlod_world_producer_dropped_frames`. It is never a silent drop.

**Fate of each canonical path.**

| Path | Fate |
| --- | --- |
| (a) The canonical shadow pass (`renderer.cpp:2446-2530`, its scoped state `renderer.cpp:407-452`) | Deleted in PR-2 |
| (b) The resident direct publisher (its rows: `director.cpp:2080-2160`) | Deleted in PR-11 |
| (c) The bundle's GPU-culled canonical mode (`renderer/render_instancing_orchestrator.cpp:192-205`) | Kept for refused views until PR-9 and PR-10; deleted in PR-11a-1: a refused view draws no world splat, with its key counted in `hlod_refused_views_by_reason` |
| The chunk route | Deleted in PR-13 (CLN-RT07) |
| The legacy composite | Deleted in PR-14 (CLN-RT05) |

**Hard parts.**

1. **Painterly** (OD-4).
2. **Wind on off-screen casters** needs the per-row margins (`renderer.cpp:2233-2261`).
3. **`shadow_instance_filter`** dies with path (a). `tests/ci/test_hlod_wind_contract.py:48` pins it
   and changes in the same PR, replaced by a test that derives the refusal keys from source.
4. **Orthographic views** stay on path (c) until PR-9, which changes the selector and therefore the
   Tier A tree key.
5. **Multiview** is out of v1.0 and ends as an explicit refusal: since PR-11a-1 its own key
   `hlod_view_multiview_unsupported` and counter `hlod_multiview_refused_views`.
6. **Previous-frame caster list.** Casters come from the previous main view's draw list
   (`renderer/hlod_shadow_caster_plan.h:7-12`), so frame 0 reports `NO_ACTIVE_HLOD_VIEW`.
7. **An empty light face** pushes a placeholder record (`renderer/hlod_shadow_face_cull.h:286-289`),
   and the pass reports `rastered_splat_count = plan.casters` (`renderer.cpp:2382`). The S1 counter
   therefore overstates what reached the face (PR-3).
8. **Quantized payloads** were refused as casters (`shadow_caster_quantized_payload_unsupported`;
   instanced-HLOD ADR A7b). Lifted by A7b (#1593): the caster decodes them like the depth pass, and only a
   layout with bit depths outside 8 to 16 still refuses (`quantized_payload_supported`).
9. **Origin shift** (`hlod_world_origin_shifted`, `publisher.cpp:3418`) fell back to path (c); since PR-11a-1 it draws no
   world splat, loudly.
10. **Instance identity.** Path (c) and the HLOD frame are entered only for one identity instance
    (`renderer/render_instancing_orchestrator.cpp:192`). The resident route passes exactly one
    identity transform (`renderer.cpp:2794-2796`); PR-1 confirms it for a node-only scene.
11. **The opt-out.** `hlod_runtime_cut_enabled=false` promises "the routing from before the automatic
    route exactly" (`lod/hlod_auto_route.h:11-12`). PR-1 does not honour it for objects-only bundles,
    a public behaviour change (**OD-2**).

#### 12.7.3 Interaction with the instanced-HLOD ADR

- Its Stage A assumes the one route exists; that holds after PR-1 and PR-11.
- Its A7 (light views) overlaps PR-4 and PR-5 and is built once, generic over producers. A7a
  (multi-owner admission) is a prerequisite of PR-5; A7b (quantized casters) is needed by node scenes
  too.
- Objects-only bundles can approach the 65,535 Y dispatch limit (A2a).
- An SH cache for row 0 only (A1) would remove the SH cache from node-only scenes (#1245); this goes to
  the owner with A1.

#### 12.7.4 PR sequence

All code PRs are R3.

| PR | Content | Tier A tree key |
| --- | --- | --- |
| PR-0 | This section (R0). | not hit |
| **PR-1** | **Objects-only HLOD bundle:** empty row 0, the P0-absent mode, widened predicates, `hlod_world_without_snapshot:<cause>` with `hlod_world_producer_dropped_frames`, path (c) for refused views, a release note on the opt-out (OD-2). **Precondition:** a GPU capture on the base of a tree-less world plus one node, on the chunk and resident routes; if the world draws, PR-1 covers C1 only. **Gates:** a GPU node-only scene with a directional light (`hlod_reason == active`, `SHADOW_HLOD_SPLAT_CASTERS`, rastered splats == asset splats, depth size == atlas rect), red on the base; the bare-renderer S1 red case moved to a node scene with its predicate unchanged; a CPU route matrix; the HLOD GPU tests, GC1 variant B and GS-GAME-1 equal to master. **Controls:** restore the snapshot gate; `cast_shadow=false`; a GC1 control-3 runtime switch. | not hit |
| PR-2 | Delete the canonical shadow pass and `shadow_instance_filter`; a refusal table whose keys a test derives from source (CLN-RT01). A non-HLOD pass reports `SHADOW_SKIP_ROUTE_NOT_HLOD:<reason>`. | not hit |
| PR-3 | S1 honesty: count per light face; an empty but proven face gets its own outcome. The predicate is never loosened. | not hit |
| PR-4 | Light-view demand for object casters, with per-light caps. Gate: an object behind the camera shadows an in-view receiver. | not hit |
| PR-5 | Light-view world cut: a `ViewSet` per light, A7a multi-owner admission, commit-before-latch (#1545), light caps. Batched with PR-9. | likely hit |
| PR-6 | OD-1: automatic in-core tree for resident tree-less worlds. | hit if the world or auto-tree sources change |
| PR-7 | OD-3: LOD off as a leaves cut on the relative path; over the cap it is `NOT_ADMITTED` (`hlod_lod_off_leaves_not_admitted`, counter `hlod_lod_off_not_admitted_frames`). | not hit |
| PR-8 | Rigid world transform (CLN-RT03-1). | |
| PR-9 | Orthographic main views on the relative path (F5). | hit (selector) |
| PR-10 | OD-4: painterly (CLN-RT03-4) and one `TileRenderParams` producer (CLN-RT02). | |
| PR-11 | Delete paths (b) and (c); retire `hlod_runtime_cut_enabled` and `route_policy = resident`; multiview becomes an explicit refusal. | |
| PR-12 | GS-COMBINED-1 variant A uses the D2 auto-tree V4 GSQ world (owner disposition); predicates unchanged, except that the ones that asked variant B for the HLOD route now ask both. | |
| PR-13 | CLN-RT07: delete the chunk route. Needs PR-11, PR-12 and M3. | hit |
| PR-14 | OD-5: CLN-RT05, delete the legacy composite. | |

An empty tree-key cell is not assessed yet; each PR runs the tree-key check before it is pushed.

**Where PR-1's GPU gates run.** The node-only scene gate and the moved #1565 case run in the native
runtime scenario "Resident HLOD Main View" (`tests/runtime/test_hlod_resident_main_view.gd`), as a
node-only phase with the predicates unchanged; they are not `[SceneTree][RequiresGPU]` doctests. The
HLOD route refuses a main view without render buffers (`publisher.cpp:3073-3078`), and the doctest
harness's dummy rasterizer cannot create a render target or render buffers
(`modules/gaussian_splatting/tests/test_renderer_pipeline.h:2082-2093`), so no doctest can reach an
active HLOD view. The CPU route matrix stays a doctest.

**Order:** PR-0 → PR-1 → {PR-2, PR-3} → PR-4 → PR-5 (after A7a). PR-6 to PR-9 can run in parallel after
PR-2. PR-10 follows OD-4. PR-11 comes after PR-1, PR-2 and PR-6 to PR-10. Then PR-12 → PR-13, and PR-14.

#### Owner decision (OD-1 to OD-5)

- **Direction (2026-11-27).** On the migration plan, the owner answered "dann wäre es gut, wenn wir
  gleich diese Zielarchitektur umsetzen nach dem ADR": the target architecture of this record is
  implemented now. There is no canonical shadow caster; node-only scenes move to the HLOD route, and
  the instanced-HLOD ADR's A7 is built once, shared with PR-4 and PR-5.
- **Question put to the owner:** OD-1 to OD-5, each with the coordinator's recommendation.
- **Answer (2026-11-27):** "Od1-od5 genehmigt" (all as recommended).

| ID | Question | Decision |
| --- | --- | --- |
| OD-1 | Automatic in-core tree for resident worlds without a tree? | Yes: built at submission, with a budget and a loud refusal (PR-6). |
| OD-2 | Do objects-only bundles ignore the `hlod_runtime_cut_enabled` opt-out? | Yes: they take the HLOD route even with the setting `false`. A behaviour change with a release note (PR-1); the setting is retired in PR-11. |
| OD-3 | LOD off as a leaves cut? | Yes, on the relative path. Over the cap it is a loud `NOT_ADMITTED`, not thinning (PR-7). |
| OD-4 | Painterly: port per-splat stylisation, or refuse it? | Refused explicitly on the one route for now; stylisation is ported only on real demand (PR-10). |
| OD-5 | Reflection probes when the legacy composite is deleted? | Decided later, with PR-14. |

- **Also decided:** the S1 omni lights stayed red at that point. The later decision is in section 9.3.
- **Decided by:** the owner, 2026-11-27, in the coordination session.
- **Confirmation:** the PR that adds this section is opened from the owner's account (`klausi3D`), as
  every agent PR here is, so an approving review cannot be obtained. The confirmation is the one
  practised for the owner's OK ([Review and merge policy as practised](adr-review-merge-policy.md)):
  a confirming comment on that PR from `klausi3D` and its merge by `klausi3D`.
- **Rejected:** a canonical splat shadow caster for node-only scenes; an empty snapshot in place of the
  P0-absent mode (it would change Tier A tree-key sources).
- **Not decided here:** the frozen chunk-route reference id (§12.6.4), the cost of an in-core auto
  tree, and the omni-light shadow work (#1424).

## 13. Route budget: classes, admission and a world in every frame (PR-11a-3c)

- **Date:** 2026-12-09. **Refs:** #1613, #1631, #1671.
- **Context.** The route's memory rules grew per call site: a full rebuild released the old bundle
  before its candidate was built, an object registration grew the sorter before anything was
  reserved, `max_splats` was checked by no one, and the admission basis was the device-wide
  `MEMORY_BUFFERS` reading with foreign buffers in it. PR-11a-3c replaces this with one budget design
  in four stacked parts (c1 to c4). The owner decisions 1, 2, 7 and 8 of PR-11a-3 and 10 to 12 below
  bind it, as does the rule that world, objects and light draw in one frame.

### 13.1 Behaviour

- **The world draws in every frame.** A bundle change builds its candidate next to the old bundle,
  and the old bundle is released only when the candidate can draw (c1).
  - A whole-tree candidate is complete when it is built. A streamed candidate starts with an empty
    atlas and is committed only with a resident root (**ready commit**, whatever the reason of the
    rebuild: objects, `max_splats`, quantization, grading, budget). It waits next to the old bundle over
    several frames: its root is requested through the streamer's ordinary path and polled once per
    frame, never waited for on the render thread. Meanwhile the old bundle draws by the contract it was
    accepted with: its capacity, layout, limits and grading, not the new settings (added objects are held
    out of the admitted set). The candidate is committed at the start of the first frame its root is
    resident. The world is then coarser for the frames its finer nodes take to stream, never absent. A
    further change, an edit of the world included, replaces the waiting candidate. Otherwise it waits as
    long as its root takes. A root that can never be read is counted and warned about once, and the old
    bundle draws on: building again would read the same data.
  - In an edited world the root is stale and never loaded. Its place takes the coarsest cut the views need:
    the fresh nodes right below the stale ones that they see. A pool holds those of the whole world where
    they fit; that is a wish, never a minimum.
  - One function decides what becomes of the drawing bundle, `gs_hlod_budget::choose_pool`: a full pool, the
    coarsest one, wait, or release first. The pool pricing and the check of a lowered `G` both ask it, and the
    pricing releases the drawing bundle only when nothing else is left. Known limits:
    - The check prices the layout of the drawing bundle. Quantization switched off in the same frame can pass it
      and end in a wait, with the old bundle above `G`.
    - When only `G` as a whole holds the coarsest cut and not the world's share of it, a release can be followed by
      attempts that find no room, because they price by shares.
    - A wait with no bytes left to retire has no end of its own. The change stays unapplied with one warning per
      process, every frame prices it again, and the bundle may stay above `G`.
    - In an edited world, a camera that turns to a part whose coarsest cut does not fit the bundle shows no world
      while it looks there.
  - An object instance that comes or goes meanwhile is taken into the old bundle's own tail. When that
    bundle has no room for it, the new root is loaded in the frame of the change.
  - Where no old bundle can draw (a first load, another world, a bundle released first), the root is
    loaded in the frame of the commit, for at most about 50 ms (`HLOD_REPRICED_ROOT_MAX_USEC`). A root
    that misses it is counted (`hlod_candidate_root_prime_failures`) and streams in.
  - When the full new pool only fits after the old one is gone, the root alone goes next to the old
    bundle, and the full pool follows when the old bytes have retired. If `G` was lowered under the
    old bundle, that root may take up to 5 % of `G` on top of the bytes already held, one root at a time: while
    released bytes still retire, the bundle that draws waits. No other change goes over `G`. A pool that got less than
    its share because the one before it still stood grows as soon as a view lacks pages in it. A root that needs more is built after a release, and the world is absent for the
    retire window (counted in `hlod_world_absent_frames`).
  - A light view that already cast this frame's shadows binds the frame to the old bundle. The change
    waits for the next frame, whose light view leaves the rows unlatched.
  - A lowered `G` is accepted only if the root fits next to what the route keeps (its overlap storage
    never shrinks). Otherwise it is refused with a key and the old `G` stays.
  - A beside build needs the old and the new bundle on the device at once, so the ledger prices both.
    When only the two together are refused and the new one alone fits, the old bundle is released
    and the rebuild retried without it, instead of refusing the objects for a double count.
  - A change that cannot be made without a world gap fails instead. The last valid state keeps
    drawing and the change is refused with a key.
  - A frame without the world remains only in three counted cases, each with a key: a world that does
    not fit even with its coarsest cut (loud at load); a changed world source when even the
    reduced streamer does not fit next to the old bundle (decision 11, then decision 8); a view
    that grows after the admission beyond what even a re-priced pool leaves room for (decision 12,
    revised 2026-12-11).
  - `hlod_world_absent_frames` counts main-view frames that have a world snapshot and draw no world
    record, once per main view (`render_scene_instance`), including every view of a world refused at
    its admission that never reaches the route. `hlod_world_producer_dropped_frames` keeps counting
    frames without a snapshot.
- **Object admission at registration** (c1). A changed object set is admitted before the sorter grows:
  the old bundle plus the new region, the sort growth and the scratch per record are checked against
  the route's headroom (`gs_hlod_budget::admit_registered_objects`, `renderer/hlod_budget_classes.h`).
  What does not fit is refused as a whole asset with the key `hlod_instance_over_route_budget`. The
  bundle contract covers the admitted set, so the old bundle stays current and keeps drawing. A
  refused asset is tried again after the device's frame delay (the route's live bytes count deferred
  frees until then), then with a doubling backoff up to 240 frames, and at once when the object set
  changes. Only a memory refusal of the objects refuses them; an allocation, sort or readiness failure
  brakes and retries as before. In c1 the bound is the route's existing ledger limit; c3 replaces it
  with `G`. A changed world source over the CPU limit brakes unless the new snapshot alone fits it (c3, 13.4).
- **`max_splats`** (c2) is validated against the production cut: the same selector the frame runs, with
  the current residency, one implementation. A value below the coarsest cut is refused and the old
  value stays. Values inside the splat reserve rebuild nothing.
- **Load** (c2, c3): the admission runs before the snapshot is installed. When it fails, nothing
  changes, `max_splats` and the preset fields included.

### 13.2 Design elements

- **Budget classes** (c3, pure, `renderer/hlod_budget_classes.h`): `O` objects (region, per-record
  scratch, rows), `F` frame (all registered views: grid textures and buffers, compositor scratch;
  once: sort at the reserve, fixed scratch, overlap, the shadow caster set, the CPU view-set
  reservation), `W = G - O - F - margin` world (whole when it fits next to a minimal streamer, else
  streamed with pool `min(W, override)`). Each class owns its own ledger categories.
- **`G`** (c3): `rendering/gaussian_splatting/hlod/route_vram_budget_mb`, 0 = the device limit `L`,
  > 0 = `min(value, L)`. It binds the HLOD route only until PR-13 brings the chunk route onto it.
- **Splat reserve `K_res`** (c2): fixed at a world's admission as the needed sort capacity plus 25 %,
  capped by the view cap. Sort buffers are sized to it, so `max_splats` changes inside it rebuild
  nothing. `K_res` falls only at a new admission.
- **Validation at the selector** (c2): `hlod_validate_splat_budget(S)` runs the frame's selector with
  frustum culling off and the current resident mask; valid means `COMPLETE` or `EMPTY`.
- **Route-owned ledger and retire predicate** (c3): an entry per RID at its allocation site with
  a measured delta; a freed entry retires with the RenderingDevice's own frame index
  (`get_captured_timestamps_frame()`) and expires after `get_frame_delay()` frames. The route's
  peak includes the retire window. Foreign Godot bytes are reported apart.
- **The device-wide measurement is a guard**, not an admission basis (c3): above `L` the route stops
  growing, holds and counts `hlod_device_guard_frames`.
- **Emergency brake** (c4): a new `FRAME_OVER_BUDGET` cause; holding is allowed only when the excess is
  foreign. Retries back off (1, 2, 4 ... 64 frames) and latch; the hysteresis works in both
  directions and resize is quantized and debounced.

### 13.3 Sequence and evidence

| Part | Content | Time gate (optimized build) |
| --- | --- | --- |
| c1 | Bundle change without a world gap, object admission at registration, `hlod_world_absent_frames` | GS-GAME-1 P1: p95 <= 25 ms, p99 <= 33.3 ms, spawn max <= 50 ms |
| c2 | `max_splats`, `K_res`, validation at the selector, `gpu_sorter_rebuilds` | P1; no sorter rebuild for a cap change inside the reserve |
| c3 | `G`, classes, route-owned ledger, admission before install | P1 and P2 |
| c4 | Re-admission, brake, hysteresis, resize, reef acceptance (decision 1) | P1 and the reef runs |

Each part is R3 and gets two independent reviews (correctness, GPU/performance). PR-11a-3d starts
after all of 3c (decision 7).

#### Owner decisions 10 to 12

- **Question put to the owner (2026-12-09, after the red-team round of the plan):** the three open
  questions of the PR-11a-3c plan, each with costs and a recommendation.
- **Answers:**

| No. | Question | Decision |
| --- | --- | --- |
| 10 | `max_splats` above the splat reserve | Build the new sort buffers next to the old ones when old + new fit in `G`; otherwise refuse with a key (the value takes effect after a reload). |
| 11 | The world source changes (edit, quantization, device) and old + new do not fit | Force the rebuild onto a smaller streamer (briefly coarser, never absent); only when that does not fit either, objects-only under decision 8. |
| 12 | A view larger than `G` allows | Revised by the owner 2026-12-11 (replaces the screen-size rule of 2026-12-09): reserve `F` at admission for the size the route actually renders, not for the screen. A view that grows after the admission re-prices the pool smaller through the c4 re-pricing / resize-growth path (the world stays visible, the route's bytes stay within `G`). The bytes per pixel are measured, `min(48, measured)`, once a grid was measured; 48 B/px is the safe upper bound before. |
| 13 | Projection and sort buffers rounded up to a power of two of `K_res` | Owner 2026-12-11: exact sizing on `K` is its own measured PR after Lane A, not part of c3/c4. |

- **Decided by:** the owner, 2026-12-09, in the coordination session.
- **Confirmation:** as for §12.7: a confirming comment from `klausi3D` on the PR that adds this
  section, and its merge by `klausi3D`.

### 13.4 Addendum: c3 as built (2026-12-10)

This addendum records the points 13.2 left open and the places where c3 differs from it. It changes
no owner decision.

- **Classes, exactly** (`gs_hlod_budget::budget_classes`):
  - margin = 5 % of `G`;
  - `O` = region bytes + rows + records x scratch per record;
  - `R_F` = overlap records x 32 B, capped at 25 % of `G`;
  - `F` = view + sort at the reserve + fixed scratch + `R_F` + shadow caster + CPU views;
  - `W = G - O - margin - F`, or 0 when that does not fit. Sums saturate.

  `F` prices **one** tile grid at the size the route renders (decision 12 as revised 2026-12-11): the
  tile renderer's provisioned grid, which every larger view resizes, so this is what the route holds. Before
  any view was drawn (no grid) the main window's size stands in for it, or the project's window size
  when no window is reported (headless). The screen's size is not read. The bytes per pixel are
  `min(48, measured)` from the live grid and compositor scratch, or 48 B/px before a grid exists. A
  view that grows after the admission is the resize-growth path's (13.5): the pool is re-priced
  smaller inside `G`. A whole-tree world has no pool to re-price: its view can grow by the margin and
  the minimal-streamer room the whole admission keeps; beyond that the larger view is refused by name
  (`hlod_view_size_memory_limit`).

  **Scope (PR #1677):** `F` prices one route view. Two route views of different sizes in one frame
  (split screen, a second camera) share the one tile grid and are not priced as a sum; such a frame is
  counted (`hlod_route_multi_view_frames`) and warned once by name (`hlod_route_multi_view_unpriced`).
  Pricing the sum over the registered route views, with the retire of their grid reallocations, is
  the follow-up PR after #1677.

  The shadow caster term is the caster's upper bound for the world's bundle, not its bytes at
  admission (it allocates with the first splat-shadow light, usually after the load): one flag per
  bundle row, the deformation uniform, and one draw record per entry of the relative draw list (the
  world's nodes plus one per row and chunk), because a light view lists the main list's object
  records and its own world cut, which names each node at most once (review P-M2).
- **Admission** (`gs_hlod_budget::admit_world`, `GaussianSplatRenderer::admit_hlod_world`). It runs
  in both install paths, after the c2 validation and before anything is released.
  - **Whole** needs the whole tree plus a minimal streamer (its tables and the root's page run) to
    fit within `W`. From streamed, it also needs 10 % of `G` more. A paged world is never whole.
  - **Streamed** needs the minimal streamer to fit within `W`. Its pool is then held to at most `W`:
    the streamed atlas reserve is `G - W` in place of the overlap storage at its hard cap.
  - **Refused**, when no world was installed before: the world is installed, its world route is
    closed (`hlod_world_route_available()` is false), and the objects draw through the objects-only
    bundle. This is counted and warned once per world, and the node shows a configuration warning.
  - **Refused**, when an admitted world is installed: the submission is refused (`ERR_OUT_OF_MEMORY`)
    and the installed world keeps drawing.

  Keys: `hlod_world_over_budget_class:{objects_exceed_budget, frame_exceeds_budget,
  coarsest_cut_exceeds_world_class}`. Without a RenderingDevice the admission is `UNKNOWN`
  (`hlod_budget_no_device`, C-M16) and runs in the first frame that has one. A max_splats value
  below the coarsest cut is refused earlier by the c2 validation, under its own key
  (`max_splats_below_coarsest_cut`). It gets no world-class key of its own.
- **`G` everywhere.** One function prices every HLOD caller (`hlod_route_ledger`):
  - the publication, the frame, the object admission, the `max_splats` reserve and the contract
    check all use `G`;
  - the chunk route and path (b) keep `L`.

  The test override `test_set_hlod_route_limit_override` now limits the publication as well as the
  frame (B1). In c3 the setting is read at each world admission, so a change applies from the next
  install. c4 re-admits at once.
- **Route-owned ledger** (`RouteOwnedLedger`, `renderer/device_vram_ledger.h`). It replaces the
  per-RID entry list in 13.2. For each of seven sources it records the owner's live bytes and a
  freed-bytes counter:
  - bundle;
  - sort;
  - tile buffers;
  - HLOD scratch;
  - target textures;
  - compositor;
  - shadow caster.

  The freed counters come from `RouteRetireScope`, which measures the device delta around each
  release or reallocation of the sorter, the tile sort resources and the scratch, and from the
  texture reconcile. A drop in live bytes counts as freed too; the larger of the two is taken, never
  both. Freed bytes are stamped with `get_captured_timestamps_frame()` and stay counted until
  `get_frame_delay()` frames have passed. This is the frame in which `_free_pending_resources()`
  frees them (N-c3-3 checks the step against `MEMORY_BUFFERS + MEMORY_TEXTURES`).

  The admission basis (`get_hlod_owned_byte_upper_bound`) is now these route-owned bytes, not the
  device-wide reading. The route's peak, the foreign bytes beside the peak and the sample count are
  render stats.
- **A view may be smaller than its grid (#1844).** `ViewExtent` holds two sizes. `drawn` is what the view rasters, selects its detail
  for and composites. `allocated` is what its grid has, and the only one that is priced, compared or remembered.
  - A view that fits in both directions into the grid the last view was given draws into a part of it. Nothing is allocated, no pool
    is built, and the picture is the one of a grid of its own, pixel by pixel (64-bit sort keys, up to 65,536 tiles).
  - `provision_hlod_route_frame()` alone decides this. A larger grid is given back at once when the coarsest pool fits only without
    it. Ten seconds after the last view that filled it, it goes if the smaller one fits beside it. If it does not and the view
    lacks pages, the pool gives way first, to its coarsest one, and the view stays lit in the larger grid. It does so once, and is
    refined only after the view has its own grid. Only a pool that cannot give way, or that gave way without making enough room, lets
    the grid go first. It stays while a view of this frame or the last one fills it.
  - A lowered budget is not refused because of a grid the present view does not fill. The smaller grid is allocated under the old
    budget first, and the view stays lit. Where it finds no room, the pool gives way first. **Known gap (#1870):** where that is
    not enough either, the larger grid goes before the smaller one is there, and two frames are dark (measured: 2560 x 1440, then
    1280 x 720, budget 380 to 360 MiB within ten seconds). Several views or a shadow-casting splat light can add a few.
  - The price, measured at 80 % of 3840 x 2160 with 994,778 splats: 87 MiB for the grid's textures and the compositor's copy, until
    the grid goes. Another 162 MiB of tile buffers that grew at the larger size stay, with or without this rule (#1727).
  - **Unchanged:** a view that grows beyond the grid it has takes the way of 13.5, with the coarsest pool for a moment. A change of
    size alone does not admit a refused world again.
  - **Known gap (#1866):** two views of different size with a shadow light keep the small pool the larger one's opening left.
- **Device guard.** When the device-wide reading exceeds `L`:
  - optional growth is 0;
  - a larger view grid is still resized, priced against `G` like any view (review round 1, K-m1:
    the grid must hold the view, so keeping a smaller one left the view empty);
    `hlod_device_guard_grid_resizes` counts these;
  - `hlod_device_guard_frames` counts the frames, with one warning.

  It never refuses the world or the objects.
- **#1674 bounds guard.** Before the draw list is uploaded, the splats it names are checked against
  the bundle's splat-ref capacity and the sort buffers. A list larger than either is refused for
  the frame (`hlod_capacity_contract_mismatch`, `hlod_capacity_mismatch_frames`; a view-only
  refusal, never a demotion). Nothing of that frame is drawn.
- **c1 review m1.** A changed world source over the CPU limit no longer brakes when the new snapshot
  alone fits the CPU limit. The release-first retry also applies to the CPU limit, because the kept
  snapshot is released together with the kept bundle.
- **Review round 1 (fixes over the c3 commit).**
  - The admission is pure: it returns the `G` setting and source it priced under, and only
    `apply_hlod_world_admission()` takes them over and configures the ledger (K-M1).
  - The admission no longer needs the tile renderer: a first load on a renderer that has not drawn
    yet is admitted at install (view priced at the main window's or project viewport size). A world
    admitted only at its first RD frame and refused there continues that frame as objects-only, and
    the editor refreshes the node's configuration warning when the reason changes (K-M2).
  - The compositor's HLOD scratch and the splat shadow caster report freed bytes; the ledger retires
    them for the frame delay like the other sources. The GPU buffer manager's sort buffers counted as
    `SORT` while the route's sorter had adopted them, and `F` priced them (K-M3, P-M3); since #1697 the
    renderer has no such buffers, and `SORT` is the sorting pipeline's own allocation on every route. The tile resolve's fallback textures were already recorded as route textures.
  - A pool record is priced with its per-record frame scratch: the pool's atlas share of `W` is
    `W x stride / (stride + scratch per record)` (P-M1, partly).
  - The peak resets with every install; a device change clears the ledger (K-m4).
  - The measurement's cost per frame is published as sum and call count of the last completed frame
    (`hlod_route_measure_frame_usec`, `_calls`); the second reconcile in the measurement is gone (P-m2).
- **Review round 1, second part (lane A, part 2).**
  - A pool page is priced with its atlas bytes, its per-record frame scratch and its page
    bookkeeping; the atlas share handed to the streamer is `pages x page size + object region`,
    because the page budget takes the region off the atlas again. The objects' region is now
    subtracted once (P-M1).
  - The page budget's ledger term is `G - (F not in the route ledger yet) - live` instead of
    `G - live`: a first streamed load leaves room for the grid, the overlap storage, the compositor
    scratch and the shadow caster that are allocated after it. The CPU view reservation is never in
    the route ledger and always counts as outstanding (P-M1).
  - `R_F = max(seed at K_res, measured demand)`. The measured demand is the largest overlap request
    of the installed world's frames (`hlod_overlap_demand_peak_records`, kept per world). The target an
    admission has priced already is asked for too, but is no measured demand (#2012). An admitted
    world's overlap storage grows at most to `R_F`; a larger request is bounded and counted
    (`hlod_overlap_rf_bound_frames`), and the next admission of the same world prices the measured
    demand (P-m6).
    - A streamed view's cut refines up to a record limit (`gs_hlod_bundle::view_overlap_limit`): the target the pool is
      priced with, from the `max_splats` of now, times the view's pixels over 1920 x 1080, never below the target and never
      above the 25 % of `G` that `R_F` may take. Nothing a view drew before enters it. It is linear on purpose, without a
      tuned exponent: at 4K it is about twice the need measured with 1M splats (8.9M of 16.9M records), and the selector
      uses 80 % of it.
    - A cut that lacks records asks for its need, at most the limit. The storage grows to the whole limit and the objects
      where that fits (measured at 4K with 1M splats and six objects: 18.5M to 20.4M records, 494 to 545 MiB), else to
      the need with the slack that fits, else to the need. A resident
      pair of blended levels that was refused asks for the whole limit only, because the selector names no need for it.
      `R_F` follows such a request only while a pool priced with the rest of `W` holds the splat reserve.
    - So a view shows the same after any other view, size or `max_splats` as in a fresh renderer, **wherever the whole limit
      fits the budget**. Where it does not, what a view draws depends on what the storage already holds, in both directions:
      - A view can keep more than a fresh one gets. Measured at 2560 x 1440, the budget lowered to 601 MiB under an unchanged
        pool: 748,293 splats, fresh 533,474.
      - **Known gap:** a storage that has to grow again. The new one is allocated beside the old one, so what an earlier view took
        counts. 1440p first and then 4K under one budget needs 254 + 545 MiB, a fresh 4K view 131 + 545. With about 676 to
        799 MiB free the used view gets the need with slack instead, and stays coarser than a fresh one if its cut needs
        more. Derived from the measured sizes, not measured itself.
      - **Known gap:** the budget is lowered so far that the pool is rebuilt smaller. The storage never shrinks and leaves less for
        the pages, so a view above 1920 x 1080 ends coarser than a fresh one until the world is loaded again (2560 x 1440 at
        500 MiB: 382,237 splats, fresh 533,474; at 420 MiB: 52,736, fresh 256,057). At 1920 x 1080 the limit is the target, and
        the lowered view was never coarser than the fresh one.
    - Without a limit (a target from the seed's floor, `max_splats` below about 699,000) the storage grows by halves until no pair
      is refused, within the same 25 %.
    - The pool does not give way to the storage yet, although it may hold far more pages than the view uses: at 4K a budget
      of 1.5 GiB still leaves 99,042 of 846,423 splats, with 131 of 4,739 pages in use.
  - `F` prices the sort, the scratch, the bundle capacity and the overlap seed at the splat reserve
    `K_res` (`gs_hlod_bundle::splat_reserve`), not at `max_splats` (K-m3). The 48 B/px view estimate
    (`gs_hlod_budget::VIEW_BYTES_PER_PIXEL_ESTIMATE`) is checked against the route ledger's measured
    HLOD textures and compositor scratch at 512 x 512 by a GPU test.
  - Every pricing caller records the limit it priced with (test builds only). A GPU test checks that
    the objects-only publication, the world's publication and the frame price with `G`; a second
    test shows the in-place region refresh pricing an object's admission with `G` (K-M4, N-c3-5).
    A behavioural refusal at `G` is not reachable with the test worlds: a `G` that admits the world
    leaves the margin (5 % of `G`) beside the route's live bytes.
- **Remaining** (not changed by c3):
  - #1674 is not closed. The original mutation M-c2-4 (objects-only capacity from `max_splats`) now
    ends in a refusal instead of a crash. M-c2-1 (the contract check's capacity from `max_splats`)
    still crashes the process, in the present-target case "a world merged from tiles and baked out
    of core", after a `publication_failed` brake. The draw-list bounds guard does not cover that
    path; the crash site is not located yet (no symbols in the optimized build). Owner #1674.
  - Shadow caster coverage is not measured by N-c3-4 (no light casts splat shadows in its scene);
    owner #1613.
  - Release-first rebuilds draw no world until the released bytes have retired. This is a physical
    limit: not even the new root fits next to the old bundle (13.1).

### 13.5 Addendum: c4 as built (2026-12-10)

- **`G` at run time.** A change of `route_vram_budget_mb` re-admits the installed world at once
  (`readmit_hlod_world_for_budget_change`). If the minimal representation does not fit the new `G`,
  the change is refused with `hlod_budget_change_refused:<reason>` and `G_old` stays the route's
  limit; the refused value is not retried until the setting changes again.
- **`FRAME_OVER_BUDGET` brake.** The publication passes `p_allow_hold = live route bytes <= G`. When
  only bytes that the device frees within its frame delay push the route over `G`, the frame is
  held, and the held frame draws world and objects with the resources it holds: its retiring bytes
  are not charged against `G` for the mandatory checks, and optional growth is 0. When the route's
  own live bytes exceed `G`, nothing is held and the publication does not brake either: the attempt
  releases the bundle first, re-prices the pool against `G` minus all the route's bytes in the same
  frame, the released bundle still retiring included (K2; the pool shrinks;
  `hlod_frame_over_budget_repriced_frames`), and refines the pool once that bundle has retired
  (`hlod_repriced_refines`). The world is dark at most for that retire window (frame delay + 1
  frames on a streamed re-pricing; frame delay + 2 when a view grows over `G`, the third frame being
  the grid's warm-up), and every such frame is counted in `hlod_world_absent_frames`. The root is
  the minimal mandatory set; when not even the root fits, the attempt brakes to objects-only under
  its own cause (counted, keyed). A tile grid of another size than the requested view is released
  (`hlod_repriced_grid_releases`, the #1619 pattern); the requested view's own grid only when the
  brake draws nothing (no objects), because then no view provisions it again and a smaller next
  view needs the room (owner decision 17, 2026-12-12).
- **Objects in the retire window (owner decision 16, Option B).** Objects draw in every frame
  (decision 8). The world and the objects share one bundle, so a re-pricing releases them together,
  and objects-only priced against `G` minus all route bytes would not fit beside the retiring world.
  In a re-priced frame with retiring bytes (the route over `G` by its own bytes, not a view's grid
  growth), an objects-only bundle of at most 5 % of `G` is therefore priced against `G` minus the
  route's live bytes, with all its bytes within `G` + 5 %; its frames draw within `G` + 5 % and grow
  nothing while the released bytes retire. The route exceeds `G` by at most that bundle, and only
  until the released bytes retire (`hlod_objects_only_margin_builds`,
  `hlod_objects_only_margin_bytes_max`). A grid-growth re-pricing keeps strict pricing: there the
  objects-only bundle beside the retiring bytes put the larger grid's frames over `G` (measured). Larger objects are
  priced strictly and stay dark for the retire window, at most frame delay + 1 frames
  (`hlod_objects_only_margin_refusals`, `hlod_objects_dark_frames`). Separate object and world
  bundles, which remove the trade-off, are a follow-up. A streamed view whose larger grid does not fit next to the pool is re-priced the
  same way with the grid's bytes counted (`hlod_view_growth_repriced_frames`): the pool shrinks
  first, then the grid is allocated, never next to the old pool over `G`. While two view sizes share
  the route, a view whose grid has no room even next to the bare root is refused alone
  (`hlod_view_growth_refused_frames`): the pool the other view draws from is neither released nor
  priced for it. A repeated hold during
  the backoff draws like the first one.
- **Backoff and latch.** Per brake cause, the next candidate attempt waits 1, 2, 4 ... 64 frames
  (`hlod_brake_retry_skipped_frames`). A change of snapshot, `G`, view size or object set, or a
  measurement below `G - 5 %`, releases the latch.
- **Hysteresis.** Whole to stream follows the class; stream to whole needs the whole bundle beside
  a minimal streamer with a further 10 % of `G` spare. The pool reserve moves only when the class
  boundary moves by more than 5 % of `G`, or when `G` or the view size changes, so a spawn at the
  boundary leaves the page budget unchanged (CPU test N-c4-6 over 120 re-admissions).
- **Refusal roles.** A load refusal has the role `refusal` in
  `docs/reference/hlod_refusal_owners.json` and no brake counter; a frame over `G` has the role
  `brake`.
- **Not built: resize quantization and shrink debounce** (plan section 2.4). The tile grid must
  match the view exactly (`prepare_hlod_scratch` refuses any other size, and `hlod_view_grid_action`
  resizes per view and frame). A grid in 128-px steps, or a larger grid kept for 30 frames, would need
  the tile renderer to draw a sub-rectangle of its grid. Only the admission prices the view in
  128-px steps (`gs_hlod_budget::quantize_view_extent`). A resize drag reallocates the grid in each
  frame whose size changed, and the frame-delay retire keeps those bytes inside `G` (GPU test "a
  resize drag draws the world in every frame under G"). Owner #1613.

---

## 14. Target form of the route (phase 0 of the deletion plan)

**Status:** owner decision 2026-12-13 (plan v2 approved with all its recommendations). Nothing in this section is built
unless it says so. Code facts were read at master `d8bdf308780` (2026-12-15); names, not line numbers, are the reference.

The yardstick is a game-ready renderer: animated nodes, picking, effects (wind, recolour, effectors), lighting, shadows, and
world and objects in one frame. A deletion or a refusal of something drawn today is a regression unless its replacement is
merged first. Each change below states what it keeps.

Words used here: `G` is the route's byte limit (decision 1). `K` is the splat capacity of the sort and projection buffers.
*Floor* is the coarsest world that can be drawn (the root run) together with the admitted objects.

### 14.1 Byte states and the floor

| Symbol | Meaning |
|---|---|
| `F(K, V)` | Frame storage for the set `V` of all views of the frame: grids, scratch, sort buffers, overlap |
| `O`, `Of` | Object bytes in the main bundle, and their copy in the floor bundle |
| `M` | Margin, 5 % of `G` |
| `Wf` | World bytes of the floor (`stream_min_world_bytes`) |
| `W` | World pool of the main bundle |

| State | Live at the same time | Rule |
|---|---|---|
| STEADY | `F + O + M + Wf + Of + W` | `<= G` |
| REPLACING: a candidate is built next to the old bundle | `F + O + M + Wf + Of + W_old + W_new + Sort_new` | `<= G`, otherwise **the candidate is dropped**; old bundle and floor stay |
| CANDIDATE_READY: committed, the old bundle retires | as REPLACING, with `W_old` retiring | no new peak |
| FLOOR_ONLY: no main bundle | `F + O + M + Wf + Of` | `<= G`; admission requires it |

- `K` follows from the budget: the largest `k` with `F(k, V) + O + M + Wf + Of <= G - W_min_pool`. Today admission computes
  `k` from the cap, the view cap and the world's need, with a 25 % reserve, and does not go back to `k` when `G` is short.
- The release-first retry (`hlod_candidate_release_first`) stays only for worlds without a floor.
- A re-pricing never releases the floor. A test that releases it must be red.
- **Changed since the plan was written:** there is one sort buffer pair per renderer, and it is priced (#1708). `Sort_new`
  is therefore the only second pair that can exist, and only while it grows.

- **The table must hold for the measured device bytes, not only for the ledger.** It does not yet: in GS-COMBINED-1
  variant B the device holds about 190 MB more than the ledger for up to two frames near the start. The cause is unknown
  (#1709). Until it is named, a state that fits `G` in the ledger is not proven to fit on the device.

**Open (measurement, not a decision):** the size of `Wf` for the 200M reef and the floor total at `G` = 1 and 4 GiB, each at
1080p and 4K. It is needed before the floor is built (PR 1.6a), not before 14.3.

### 14.2 Degradation ladder

One step at a time. Each step is a state of the policy in 14.3, has a counter and has a test that is red without it.

1. **Lower `K`** down to the world's minimum. The cut gets coarser.
2. **Coarser cut** per view through `world_view_caps`, down to the root run.
3. **Lower internal resolution** automatically, with a lower bound (N3). The 50 % in the plan is an example; the bound itself
   is **open** and needs an owner decision before PR 1.5.
4. **Loud refusal at load:** editor warning, refusal key, counter, `WARN_PRINT`. The last accepted binding (world, objects,
   grid) stays. No frame becomes silently empty.

A change of step prices again. The ladder needs a render target; without one, decision 9 holds.

### 14.3 Clock, policy, ready commit, device guard

This is the contract for PR 1.1 and PR 1.2a.

**Clocks.** Each time domain is a type of its own (`renderer/hlod_route_clock.h`, PR 1.1). Ticks of two domains neither
convert nor compare.

| Domain | Advances | Used for |
|---|---|---|
| `RouteAttempt` | once per publication attempt, whatever comes of it: drawn, braked to nothing, refused. Two views in one engine frame are two attempts | every wait, retry, backoff and poll of the route |
| `RendererFrame` (`frame_counter`) | per completed render pass; stands still while a publication draws nothing | diagnostics only, never a wait |
| `ServerFrame` | per compositor frame | which views share a frame. **Exception, stays:** a light view is retired after 8 server frames without use (`HLOD_LIGHT_VIEW_IDLE_FRAMES`) |
| `DeviceFrame` | per device frame | when a freed resource is really gone. **Exception, stays:** a re-priced pool is refined once after the old bundle has been freed (`hlod_repriced_refine_frame`), because it waits for exactly that |
| `WallTime` | always | measured durations. **Exception:** where no accepted bundle can draw, the root is loaded synchronously for at most about 50 ms (`HLOD_REPRICED_ROOT_MAX_USEC`, 13.1). The floor can make it unnecessary |

The streamer keeps a sixth counter of its own, the *streamer tick*. It advances once per `HlodNodeStreamer::begin_frame()`:
per prepared main view, or per root poll. It drives page retirement, read retries and owner expiry, and keeps that meaning.
It is **not** a device frame: with two views it runs twice as fast, and in frames that prepare nothing it stands still. Its
retire delay alone therefore does not make page reuse safe. The order on the device does: pages and tables are written only
with `buffer_update`, a copy that the rendering graph places after earlier readers. The check under synchronization
validation with four or more views is open (#1710).

| Part of PR 1.1 | State at `d8bdf308780` |
|---|---|
| Brake latch waits in publication attempts (`hlod_route_clock`; `hlod_brake_latch_attempts` before PR 1.1) | done |
| Light view reads the hold of the last attempt (`hlod_frame_over_budget_held`) | done |
| Admission retry deadline (`hlod_admission_retry_at`) | done in PR 1.1, waits in publication attempts |
| Polling and age of the pending candidate (`polled_at`, `frames`) | done in PR 1.1, one poll per publication attempt |

With PR 1.1 the admission wait also ages in attempts that draw nothing. For a world that is not paged, a due retry runs only
in an attempt with a render target: without one it would release the kept bundle for a candidate that is never built.

**Policy.** The target is one pure header (`renderer/hlod_route_policy.h`) with a CPU test over the whole state table.

- States: `UNPRICED`, `ADMITTED(kind, capacity)`, `REFUSED(reason)`, `REPLACING(candidate)`, plus the ladder step.
- One price fingerprint: snapshot, object set, view set, splat cap, device, `G`. The object set is the **asset** generation,
  never the row generation: a node that moves must not cause a new price. The brake latch already does this.
- A new fingerprint gives exactly one new attempt. The same fingerprint backs off.
- **The bound on attempts, as the code has it:** at most `log2(N) + 1` attempts in `N` publication attempts until the wait
  reaches its cap (64 for the brake, 240 for the admission), then one attempt per cap length. Decision 17 states the bound
  without the cap. That is stricter than what is built; the cap stays, so a standing refusal is still looked at again.
- Hysteresis uses the capacity that was really admitted.

| PR | Builds |
|---|---|
| 1.2a | The retry rule, shared by the brake latch and the admission retry. Each keeps its present key fields |
| 1.2b | `ADMITTED`; splat cap and device in the fingerprint; the re-admissions for `G` and overlap, the bare-peak hysteresis and the splat-cap latch |
| 1.3 | The view set in the fingerprint |
| 1.7 | `REPLACING` |

**Known gap until PR 1.3:** with two views of different size, the size in the brake latch's key alternates. Each change looks
like a new situation, so the backoff does not take hold.

**Ready commit (built, 13.1).** A candidate commits only with a resident root. There is no timeout: the
accepted bundle draws on, so this needs no floor. **Open:** a candidate that cannot be
built at all (an allocation or sort failure) still releases the accepted bundle and brakes (decision 8).

**Device guard (PR 1.3).** Checked before **every** allocation, mandatory grid and scratch included, against a value read in
the same frame: `RD(MEMORY_BUFFERS + MEMORY_TEXTURES) + wanted <= 0.60 x heap`. A refused mandatory allocation is a ladder
step, never an attempt to allocate. Today the guard compares the value of an earlier frame and holds optional growth only; the
view grid is resized although the guard is active (counted in `hlod_device_guard_grid_resizes`).

### 14.4 Earlier decisions

| Decision | Subject | Now |
|---|---|---|
| 1 | `G` = min(user, device); the atlas override is an extra pool limit | **stays**, the override included |
| 3 | `force_cpu_sort` is refused loudly and testably | **stays**, also after the CPU sort code is deleted |
| 8 | Stale bundle and failed rebuild: objects only | **superseded by the floor**: coarse world and objects draw. Objects-only stays for a route without a world snapshot |
| 9 | No render target: refused, nothing drawn | **stays** |
| 10, 11 | Splat cap above the reserve; world source changes | **stay**, as ladder steps 1 and 2 with the same behaviour (proof in PR 1.4a) |
| 13 | Buffers exactly at `K` instead of a power of two | **stays**, its own measured PR (1.4b) |
| 16 | Objects-only in the retire window against `G - live` | **superseded by the floor**, which carries the objects through the window |
| 17 | An empty brake releases its own grid; bounded attempts | **partly superseded**: an empty brake exists only without a snapshot and without objects, and releases its grid there. The bound on attempts stays, with the cap named in 14.3 |

A superseded rule stays in force in the code until the PR that builds its replacement is merged.

### 14.5 Decisions N1 to N15 (approved 2026-12-13)

| # | Decision |
|---|---|
| N1 | The importer writes V4 by default, only together with the out-of-core source; importer version 7 to 8; the import matrix is the acceptance |
| N2 | Migration: re-import by the version step, editor warning, export preflight, loud refusal at run time. No run-time converter |
| N3 | Ladder step 3 is allowed, with a lower bound and a counter (the bound is open, 14.2) |
| N4 | Non-rigid world transforms are baked in, not refused. Mirrored worlds are baked in (this needs mirrored SH) or refused loudly; **which of the two is open** |
| N5 | Worlds with mixed DC encodings are served quantized |
| N6 | Named product limits: no CPU sort fallback, V4 in an encrypted PCK (preflight), XR (#1160), orthographic views, spot and omni shadow limits |
| N7 | A world whose payload carries a `GaussianAnimationStateMachine` warns and is drawn without it. This holds only while animated **nodes** are proven on the route (14.6) |
| N8 | `set_gaussian_data` is deprecated first and removed one release later at the earliest |
| N9 | GC1 variant A moves to V4 before the opt-out goes, after A4 and A5 are triaged |
| N10 | Each report-only flythrough threshold is enforced, kept as a report, or removed before the chunk route is unwired. Decided on 2026-12-24: all 17 are judged on the HLOD route and stay reports; two are weaker (`adr-beyond-vram-worlds.md`, "The entries on the HLOD route") |
| N11 | A read throughput target in MB/s for reef and teleport. **The value is open** |
| N12 | HLOD node load and evict telemetry replaces `open_world_proof` in the release gate. Decided on 2026-12-24: the Tier A fly-through is the release proof for large worlds, and `streaming_corridor` and `city_flyover` claim no streaming |
| N13 | `streaming_chunk_bake` stays as asset chunking and is renamed; no format change |
| N14 | The floor is a bundle of its own (variant F), measured at a 1 GiB budget |
| N15 | A frozen reference of the chunk route: at least three runs with spread, the shared-layers T0 arm included |

### 14.6 Animation

`GaussianAnimationStateMachine` (keyframes per splat) is drawn on **no** route, before and after this plan
([features/animation.md](../features/animation.md)). That is a known gap, not a regression, and it is not closed here.

Animated nodes are a different thing: an `AnimationPlayer` that moves, turns and scales `GaussianSplatNode3D`. The owner's
condition on N7 is an image proof of this on the route, with a streamed world, wind, recolour and shadows, and one failing
control per defect. The runtime scenario "Moving Nodes On HLOD Route" is written for it and lands in a PR of its own. **Until
that PR is merged with a passing GPU run, the condition is open**, and N7 must not be built.

### 14.7 Order

Clock, policy, view-set price and device guard, `K` from the budget, ladder, floor, ready commit. `K` and the view set come
before the floor because `F` depends mostly on `K`. The ladder comes before the floor so that every overrun has a named
result. `route_policy` goes only together with the chunk route. Changes that touch the world-cache key share one rebake.
