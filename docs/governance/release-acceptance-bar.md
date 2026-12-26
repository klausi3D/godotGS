# Release Acceptance Bar

What GodotGS must satisfy before it is released, and how that is verified.
Resolves the question posed in issue #360.

Two stages. **Public Alpha** ships earlier on a reduced bar and says "alpha" on
the tin. **v1.0 Production** is the full bar below. Every claim in either stage
must be backed by a lane, an evidence bundle, or a named human signer — a claim
with none of those is not a claim, it is a hope.

Recorded against base `de2cb8007ba` (2026-09-03). Code citations below were read
at that commit; re-verify before relying on them.

> **Amended 2026-09-17 at `b915afc51c5` (#1016).** The public-alpha envelope now
> **includes streaming open worlds**. It previously excluded them, which put this
> document in direct contradiction with the release-gate manifest — the alpha could
> not pass its own gate, and no work on the alpha's declared scope would have changed
> that. The decision, the options weighed and the full cost are recorded in
> [ADR: widen the public-alpha envelope to streaming open
> worlds](../architecture/adr-alpha-envelope-widened-to-streaming.md). §5, §6, §7, §9.1,
> §10 and §11 below are amended accordingly. **The gate was not narrowed and no
> threshold was lowered**; the scope moved to meet the gate.

## 1. Release intent

**v1.0 is production-ready**: someone can ship a commercial game with it.

This sets the height of everything else. Where a decision below looks expensive,
that is the intent being honoured, not scope creep.

## 2. Supported platforms

v1.0 targets **Vulkan** only, validated on **NVIDIA and AMD** GPUs. D3D12, Metal,
mobile, web and XR are out of v1.0. The decision and the options weighed are in
[ADR: v1.0 platform and graphics-API targets](../architecture/adr-v1-platform-targets.md).

| Platform | Graphics API | GPU vendors | v1.0 rung | Notes |
| --- | --- | --- | --- | --- |
| Windows | Vulkan | NVIDIA, AMD | `production-tested` | Primary target. CI has no Windows GPU lane today: the Windows GPU job in `.github/workflows/release_builds.yml` is skipped unless a Windows GPU runner is registered. |
| Linux | Vulkan | NVIDIA, AMD | `editor-tested` | Requires a real-GPU lane (see work items). |
| macOS | — | — | `build-supported` | Not a v1.0 target. The module builds; explicitly disclosed as unvalidated. |

Rungs are the ladder in
[`docs/reference/compatibility-matrix.md`](../reference/compatibility-matrix.md).

**AMD validation is a v1.0 requirement and no AMD lane exists yet.** No CI workflow
targets an AMD runner. The AMD lane needs AMD runner hardware; the cleanup plan creates it
as CLN-EV12-2.

Linux at `editor-tested` is **not** yet satisfied. The GPU-backed Linux job (`gpu-tests` in
`.github/workflows/baseline_qa.yml`) now selects the `sorting` and `qa` categories; those
lanes still have to be proven and pinned (CLN-SH05, from #596).

## 3. Performance bar

**Peer-relative, measured out-of-band.** GodotGS must be at least as fast as
comparable published Gaussian-splatting renderers on the *same splat files*,
compared against those renderers' *published* numbers. This is a release-time
exercise; it is deliberately **not** wired into CI.

In-CI benchmark baselines (#523) therefore serve **regression detection only**.
They answer "did we get slower than ourselves"; they never answer "are we fast
enough". Do not let a green benchmark lane stand in for the peer comparison.

### 3.1 Two published figures

GodotGS carries real-time lighting, shadows and effectors that peer renderers do
not. A raw comparison conflates "slower renderer" with "doing more work", so the
release publishes two numbers:

- **Parity** — extras inactive, like-for-like against peer published numbers.
- **Feature cost** — the marginal ms of each extra, measured on the same scene
  and camera path.

### 3.2 How the extras are made inactive — and the trap

Cost is driven by **scene composition**, not by a feature switch. Verified at the
base commit:

- **Lights** — `gs_accumulate_directional_lights` bounds its loop by
  `scene_data_block.data.directional_light_count`
  (`shaders/includes/gs_lighting_common.glsl:60`). A scene with no light nodes
  runs zero iterations.
- **Shadows** — `shadow_strength = 0.0` makes `shadow_sampling_enabled` false
  (`shaders/tile_binning.glsl:1298-1299`), skipping `gs_directional_shadow()`.
  The QA project already pins this, so the configuration is known to render.
- **Effectors** — `effector_count == 0` early-returns
  (`shaders/includes/gs_deformation.glsl:29-30`).

**Trap — do not use these as an "off" switch.** `direct_light_scale` and
`indirect_sh_scale` are applied as post-multiplies *after* the accumulation work
(`shaders/tile_binning.glsl:1367`, `shaders/tile_resolve.glsl:383`). Setting them
to zero blanks the image while paying the full cost. A parity number produced
that way is false.

**Residual, disclosed not hidden:** even at zero lights the shader still carries
the lighting path — the `params.lighting_config.z > 0.5` branch
(`shaders/tile_binning.glsl:1306`), normal computation, SceneData binding and its
register pressure. Parity is therefore *close to* a peer renderer, not identical
to one compiled without lighting. State this alongside the number.

## 4. What blocks a release

The bar states a **rule**. The blocker list is regenerated by query at release
time, so it cannot go stale.

**Blocking:**

1. Any defect a user can hit in a supported configuration, inside the supported
   envelope (§5).
2. Any gap that makes the readiness claim itself uncheckable — a metric collected
   but never compared, a lane that passes without executing, a benchmark that
   measures less than it names.
3. Any documentation claim the code contradicts (§8).

**Not blocking:** internal refactors with no user-visible and no evidence effect.

Rationale for keeping refactors out: a rule that blocks the release on
"decompose `publish()`" predictably ends with P1s being relabelled P2 to unblock,
which is the same shape as weakening a gate to make a check pass.

## 5. Supported envelope

v1.0 claims **full scope**: single-scene resident rendering, multi-node scenes,
and streaming open worlds. Anything outside the envelope is not a promise.

Because streaming and multi-node are *inside* the envelope, their defects are
user-visible-correctness blockers under §4.1 by definition. This is the most
demanding of the envelope options and is a deliberate choice.

**Streaming open worlds are now also inside the *alpha* envelope (§10.1).** The only
scope the v1.0 envelope adds over the alpha's is **multi-node scenes**. Consequently
every streaming defect is an alpha blocker under §4.1, not a v1.0 one — §11 lists which
issues that moved.

## 6. Visual proof

**Human eyes on real-scan content.** Synthetic CI fixtures (2k–30k splats) keep
their regression role, but they do not carry the "looks right" claim — GPU-001
was absent under production defaults while every counter reported success, and a
QA pin masked it (#903, #921).

Required at release, across the supported envelope, plus the exhibition recipe
and an FSR2 motion-ghosting check. This generalises the condition already bound
to the #921 fix.

**What the signer compares against.** At default settings the image must match the
reference rasterizers (gsplat and the graphdeco-inria rasterizer) on the same real scan and
camera, within a stated tolerance; clamps, caps and fades are opt-in and off at default
settings. The signer compares the candidate render with that reference render. The
contract is in
[ADR: reference parity at default settings](../architecture/adr-reference-quality-contract.md).
Its numeric tolerance, reference versions and scene list are not yet set, so this
comparison has no numeric pass criterion until they are.

**The alpha's pass now has to cover streaming too** (§10.1). The procedure first drafted
on #1012 covered only the resident and world routes. Its in-repo version,
[Real-Scan Visual Pass](real-scan-visual-pass.md), adds a streaming configuration (C7)
that has to prove it actually streamed and evicted, and it defines the bundle format, the
location and the signer field described below. Its policy choices were decided on
2026-09-27 by the coordinator, on the maintainer's delegation: the maintainer signs; the
bundle lives at `evidence/visual/`, outside the published docs; both import routes; the
exhibition recipe is AgX at −1.5 stops. It has **not been executed**, and its streaming
configuration still requires its corridor capture and load/eviction proofs; the
corridor-builder blocker #1075 was fixed by #1080. It discharges the alpha half of the §11 item
"Evidence-bundle format and location (§6)". v1.0 still needs the bundle machine-checked
(§9).

Template archive provenance is not exported-game real-scan appearance evidence.
The procedure records the executable target of each capture; editor-only captures
do not discharge template visual coverage. Export-proof scope still requires an
explicit maintainer decision, and no release-wide visual `ACCEPT` follows while
that decision or its required captures are missing.

**Binding:** a dated evidence bundle committed in-repo carrying screenshots,
metrics, the asset's content hash, and a named human signer. The asset itself is
referenced by hash and never committed.

## 7. API and settings stability

**A bounded public surface.** All 193 project settings are classified as
`public` / `internal` / `debug_only` / `deprecated_alias`. Public settings carry
a stability promise and real behavioural coverage. Everything else is documented
as subject to change.

At the base commit the manifest
(`modules/gaussian_splatting/config/project_settings_manifest.json`) records 193
settings of which **3** are marked `public`, **150** carry no `publicness` at
all, and **139** are `inventory_only` — present in the inventory with nothing
verifying they do anything.

**Corrected 2026-09-17: those figures count only *literal* fields, and read alone they
understate the public surface by a factor of about fifty.** `publicness` is inherited
from the longest matching family prefix and only then overridden per setting
(`modules/gaussian_splatting/tests/check_project_settings_manifest.py:313-331`), and 21
of the 23 families default to `public` — including the root family. So the three numbers
above are each true, and the number that describes the surface a user is exposed to is
that **153 of the 193 settings resolve to `public`**, and that **106 of those 153 are
also `test_coverage: inventory_only`** — public by inheritance with nothing verifying they
do anything. (139 is the `inventory_only` count across all 193, not the public subset;
the two figures are different and had been conflated.) Only `…/debug/` (`debug_only`) and
`…/lighting/` (`internal`) inherit anything else.

**A consequence, recorded because it is a §4.2 shape.** §9's machine criterion
"`publicness` is set on every setting in the manifest" **already passes today**, because
the guard evaluates the *resolved* entry
(`check_project_settings_manifest.py:377-378`). The §11 work item "Classify all 193
settings; guard that `publicness` is always set" is therefore satisfied as written while
150 settings remain unclassified in practice. If the intent is explicit per-key
classification — and it is — the guard must check the **literal** field. That is a
v1.0 item, not an alpha one, but the criterion should not be cited as evidence in the
meantime.

A promise over a surface that large is unkeepable; a small kept promise is worth
more than a large broken one.

## 8. Disclosure

**Known issues are generated, not hand-written.** Release notes list every known
issue reachable inside the supported envelope, derived by query, each with an
observable symptom and a workaround where one exists. Hand-maintained lists in
this repository have drifted from source every time they were audited.

**A wrong doc is a user-facing defect** and blocks under §4.3. A doc that asserts
behaviour the code no longer has sends a user to debug their own project for our
bug — strictly worse than no doc. Known instances of this shape are listed in the
work items.

### 8.1 Disclosed, not blocking

Defects that are real and reachable but do not block, each with the reason and a
workaround. The generated list (§8) supersedes this one; these are recorded here
because they were decided before the generator exists.

**This section and the known-limitations page are not two copies of one list.** This
section is the **disposition record**: why a defect does not block, which §10.1 condition
lets it stand, and the evidence behind that call.
[Known Public Alpha Limitations](../development/known-public-alpha-limitations.md) is the
**user-facing disclosure** — what a user hits and what to do about it — and it is the page
the release-gate manifest binds to as `known_limitations_page`, so it is the only valid
`docs_path` for an `accepted_alpha_limitation` (§9.1). Every row below has an entry there;
a row marked *proposed* has its entry in that page's fenced "Proposed, not yet accepted"
section, which is explicitly **not** citable as an accepted limitation. Keep the mechanism
here and the symptom there, and do not let either grow a copy of the other. The wider
version of this problem — one mechanism described across four documents, wrong twice in one
week in opposite directions — is tracked as **#1036**.

Most rows here are here because the defect is **outside** what §10.1 admits, is
**not ours to fix**, or is **not reproduced** — none of which engages §10.1's
"an in-envelope defect is a blocker" rule. A row for a defect that *is* in
envelope and *is* reproduced engages that rule head-on, and may stand only under
the narrow exception §10.1 states, with all four of its conditions met. Such a
row must say so in its `Why it does not block` cell, so the two sections cannot
drift apart. Exactly one row does that today: `#929 residual`.

| Issue | Symptom | Why it does not block | Workaround |
| --- | --- | --- | --- |
| **#989** | `transparent_bg` viewports render fully opaque under TAA or FSR2. | **Upstream Godot, not ours.** Alpha is hardcoded to 1.0 in `taa_resolve.glsl` and the FSR2 callbacks; a mesh-only control shows identical loss with no splats present, so it is not splat-specific and cannot be fixed in a module PR. | Do not combine `transparent_bg` with TAA or FSR2. |
| **#983** | A buffer-allocation failure during a tile-sorter grow loses both sorters; the reduced-capacity fallback then churns per frame. | Pre-existing, strictly narrower than what #982 fixed, and a **code-reading finding not reproduced on NVIDIA** — unproven, not absent. | Reduce splat count rather than capping overlap records. |
| **#54** *(accepted 2026-09-25 — a named human has accepted this as a public-alpha limitation, so this is a disclosure and not a blocker: [maintainer disposition on #54](https://github.com/klausi3D/godotGS/issues/54#issuecomment-5838456717))* | When the tile pipeline's overlap-record demand exceeds the configured `max_overlap_records`, the tiles with the highest tile index lose their records and render as **background**. Row-major tile order makes that a **hard horizontal boundary: everything below one scanline is empty**, with a single partially-truncated tile row at the seam. **Measured 2026-09-22** on an RTX 3090 (Vulkan, `dev_build=yes` editor binary at `6f4552076c7`), 100,000 splats filling a 512×512 viewport at `tile_size = 16`: demand **708,814 records** (7.09 per splat), and with `max_overlap_records` forced to 100,000 / 250,000 / 500,000 the last lit scanline was **95 / 191 / 351** of 512 (837 / 651 / 340 of 1024 tiles empty). At 1,000,000 and at the **100,000,000 default** there was no drop at all. | **Not reproduced in envelope** — the category §8's preamble names, so this does **not** engage §10.1's in-envelope rule and needs no §10.1 exception. Three measured reasons. **(1) The default has 141× the headroom this scene needs.** A frame drops records when its demand exceeds the currently **allocated** capacity; a **lasting** drop needs demand above `max_overlap_records` (default 100,000,000, `renderer/gpu_sorting_config.h:28`) or a capacity grow that keeps failing (below). Every drop above was produced by forcing that setting 200–1000× below its default. **(2) Transient below the configured setting, permanent above it — and the setting is the cap.** The CPU consumes the flag and raises capacity toward `unclamped_total × 3/2` on the next frame (`renderer/tile_renderer.cpp:822-836`), but `_clamp_overlap_record_budget` (`:3480-3487`) caps that at `get_overlap_records_hard_cap()`, which returns **`max_overlap_records` itself** (`gpu_sorting_config.h:101`) — not a fixed 100M. So a spike self-corrects only while demand stays under the configured value and capacity is merely behind it; once demand exceeds the configured value the truncation is **permanent**. **The transient case is reachable at defaults** (review of #1043): on the default async path the allocated capacity starts at ≈50 records per visible splat (`renderer/tile_renderer.cpp:843`), shrinks toward measured demand, and grows only from a previous frame's readback (`:820-836`, `:963-975`), so a sudden demand jump — a fast move into a dense close-up — can truncate for a frame or a few while `max_overlap_records` stays at 100M. That follows from the code; it has **not** been captured, and its duration is not measured. **A failed grow can also make it last below the cap:** when a replacement sorter cannot be allocated (VRAM pressure), the working sorter is kept at its old capacity and the grow is retried with backoff (`renderer/tile_render_resources.cpp:1399-1424`), so records above that capacity keep being dropped until a grow succeeds. It logs its own warning ("Global composite sort grow to … could not build its replacement"); the related allocation-failure case is the #983 row above. The measurements above are all the permanent case — still truncated on the 24th frame, on the same scanline as the first — which is why the number that matters is the default setting (100,000,000) against this scene's 708,814-record demand, and not any claim that overflow is self-healing. An earlier revision of this row said truncation persists "only above the 100M cap"; that was wrong in a way the captures already contradicted, and is corrected here. The one response that *would* converge by reducing splat count is off by default (`overflow_autotune_enabled = false`, `interfaces/gpu_culler.h:118`, after an exponential-decay incident described at `:110-117`, never re-validated since its root cause was fixed). **(3) It is not silent, and this was observed, not inferred.** The always-on `WARN_PRINT_ONCE` at `renderer/tile_render_debug_stats.cpp:221-226` fired in the measured run, `get_overflow_drop_events()` reached 24, and the `gaussian_splatting/overflow_tile_count` monitor (`core/performance_monitors.cpp:272`) reported 837 of 1024 tiles. That monitor counts only **fully emptied** tiles (`shaders/tile_rasterizer.glsl:148-150`); a partially truncated tile is not counted, so the warning, not the monitor, is the detection signal. **What the artifact is not:** the region above the seam is **pixel-identical** to a non-overflowing render of the same scene (0 differing pixels, max channel delta 0, across all three budgets), the boundary is **stable frame to frame** on a static camera (identical last-lit scanline over frames 20–23), and nothing crashes. So this is a capacity-envelope defect, not a correctness one. **The one thing not measured:** whether a *real* in-envelope scene can reach 100M records at defaults. Scaling the measurement by screen area at constant angular size gives ≈56 records/splat at 1080p, so the cap is reached at **≈1.8M visible splats**. Whether a splat limit keeps a scene below that depends on the import route and the node. **Godot's automatic import** uses preset 0, which is Ultra; it is also the fallback for an unknown id. Ultra sets `max_splats = 0` and `density_multiplier = 1.0` (`io/gaussian_import_preset.cpp:10-19`, `:137`). The renderer treats exactly that metadata as a full-fidelity request (`renderer/gaussian_splat_renderer.cpp:127-134`) and sets `runtime_budget_splats` to the asset's whole count rather than `max_splat_count` (`:1617-1619`). That budget is what culling and streaming size to (`render_quality_orchestrator.cpp:403`, `render_data_orchestrator.cpp:405`). So on this route no splat limit applies, and a scene with more than ≈1.8M splats in view can reach the cap on either node. **The module's import dialog** preselects `desktop` (`editor/gaussian_import_dialog.cpp:973-976`). That preset caps the asset at 750,000 splats at 0.7 density (`io/gaussian_import_preset.cpp:56-57`, applied at `io/resource_importer_ply.cpp:96-99`), and `max_splat_count` then also applies. On a default `GaussianSplatNode3D` that limit is 500,000: the class declares 1,000,000 (`nodes/gaussian_splat_node_3d.h:140`), but its constructor applies the default Balanced preset (`:137`; `nodes/gaussian_splat_node_3d.cpp:356`), which overwrites it with 500,000 (`nodes/gaussian_splat_node_helpers.cpp:1342`, `:1682`) before it reaches the renderer (`:1972`). That is ≈28M records, ≈3.6×. `GaussianSplatWorld3D` keeps 1,000,000 (`nodes/gaussian_splat_world_3d.h:90`, published as `max_splats` at `gaussian_splat_world_3d.cpp:483`), and so does the node's Quality preset (`:1712`). There the asset's 750,000 binds: ≈42M records, ≈2.4×. Other import presets and node qualities change these figures. (The revision merged in #1043 gave ≈3.6× as *the* default headroom; that holds only for the dialog route on a default node.) Reaching 100M at 500,000 splats would need ≈200 tiles per splat (an average splat ≈224 px across); at 750,000 it would need ≈133 (≈185 px). That is an extrapolation from a synthetic grid, not a measurement of real content; **if someone measures a default-configured in-envelope scene above the cap, this row is wrong and #54 blocks.** Note also that the issue's own title is stale: no shader reads `indirect_dispatch.overflow_flag`, but the CPU does, and the harm the issue describes is instrumented. **Accepted on 2026-09-25** — the maintainer accepted this as a disclosed alpha limitation ([record](https://github.com/klausi3D/godotGS/issues/54#issuecomment-5838456717)), after the brief band at defaults, the extrapolated headroom and the unlimited automatic-import route were put to them as risks — so this row is a disclosure rather than a proposal, and the limitation is listed on [the known-limitations page](../development/known-public-alpha-limitations.md), which is the `docs_path` §9.1 requires. **What the acceptance is, and is not.** The record is headed "§10.1 condition 4", but this row does not stand under the §10.1 exception: its reason is that the defect is not reproduced in envelope, which needs no exception, and #54 is not a residual of a landed fix (condition 1). What the acceptance supplies is the named human disposition the *proposed* marker was waiting on. **It lapses on the measurement named above:** a default-configured, in-envelope real scene measured above the cap puts #54 back in §11. #54 stays open as the tracking issue for the engineering fix. **The gate can resolve #54, and that is all.** #54 has a `public_alpha_issue_ledger` entry (`docs/reference/renderer_release_gate_manifest.json`, `status: accepted_alpha_limitation`, `docs_path` string-equal to `known_limitations_page`), and `_validate_candidate_issues` prefers the manifest classification over the bundle's (`check_renderer_release_gates.py:1918`), so a bundle cannot contradict this row in either direction; reinstating #54 as a blocker therefore means editing that entry (R3), not writing a `blocking` bundle. But #54 is `priority:P2`, outside `classification_labels_any`, so a snapshot derived from those labels does not contain it and the gate never asks; the entry fixes the answer only if the question is put (`:1916`). Its `evidence_required` strings are checked for shape only (`_validate_issue_evidence_requirements`, `:248-254`) — read them as an instruction to the human signer. Keep this cell and that entry saying the same thing. | Reduce splat density, or move the camera back, so overlap demand falls. If you changed `rendering/gaussian_splatting/gpu_sorting/max_overlap_records` from its default, **do not leave it below your scene's demand** — that is the only condition that makes the truncation permanent; the default is already 100M (≈2.4 GB at full use: 24 B/record with 64-bit keys, key+value plus the radix ping-pong copy, `renderer/gpu_sorting_config.cpp:413-420`) and lowering it is the only way the measurements above were produced. A brief band after a sudden close-up at defaults is the self-correcting case. The one-shot overlap-record warning in the log tells you whether you are hitting this at all; `gaussian_splatting/overflow_tile_count` counts only fully emptied tiles and can read 0 on a small overflow. |
| **#929 residual** *(accepted 2026-09-20 — the §10.1 condition-4 acceptance exists, so this is a disclosure and not a blocker: [maintainer disposition on #1025](https://github.com/klausi3D/godotGS/issues/1025#issuecomment-5752837553))* | With **TAA** on, splat detail trails its true position by **≈1.5 px** while the camera or the content moves — 0.27–0.87 frames stale, 6–26× an in-frame geometry control. The trail does **not** grow with camera speed (1.48 px at 15°/s, 1.65 px at 56°/s). **Under FSR2 there is no ghosting**: 0.000 frames of staleness at scale 1.0 on both pans, 0.04 px on a dolly, i.e. at the control's floor; at scale 0.5 the splat trail is at or below the control's in two of three motions. Static-camera swimming is fixed separately. Measured for the first time in [#1025](https://github.com/klausi3D/godotGS/issues/1025#issuecomment-5751997279) — an earlier revision of this row said “TAA or FSR2”, which the measurement refuted. | **In envelope, disclosed under the §10.1 exception** (residual of a landed fix; a wrong fix is worse than the defect; workaround exists). TAA reprojects splat pixels with `velocity == 0` (`taa_resolve.glsl:315`) *and* widens its variance clip when velocity reads zero (`:276`), so the one missing input costs twice. FSR2 escapes both: it detects the `(-1,-1)` velocity sentinel and derives a camera motion vector from depth, and the composite already feeds its reactive mask through the destination alpha (`viewport_blit.glsl:206-208` → `params.reactive`), which suppresses history on splat pixels. **Two claims this cell previously made are withdrawn as refuted by #1025:** velocity write-back does *not* require depth write-back — the dependency runs the other way — and it is *not* an engine-boundary R3 change: the module already holds the `RenderSceneBuffersRD *` (`gaussian_splat_renderer.cpp:2409`), already caches the previous-frame camera (`:2420-2421`), and the velocity target is RG16F carrying the storage bit, so the addition measures as one `imageStore` in a dispatch that already runs. (Depth write-back *is* separately blocked: `RB_TEX_DEPTH` has no `STORAGE` bit off the MSAA path, so it needs its own raster pass — and it buys nothing for ghosting.) What keeps this out of the alpha is not cost but risk: **a wrong velocity smears confidently**, which is worse than a bounded 1.5 px trail on one stage that is off by default. Tracked as **#1025** (`priority:P1`, `needs-adr`), which stays open as the tracking issue; #929 itself is closed. **Condition 4 was met on 2026-09-20** — the maintainer accepted this residual as a disclosed alpha limitation ([record](https://github.com/klausi3D/godotGS/issues/1025#issuecomment-5752837553)) — so this row is a disclosure rather than a proposal, and the limitation is listed on [the known-limitations page](../development/known-public-alpha-limitations.md), which is the `docs_path` §9.1 requires. **The gate can now act on it.** #1025 has a `public_alpha_issue_ledger` entry (`docs/reference/renderer_release_gate_manifest.json`, `status: accepted_alpha_limitation`, `docs_path` string-equal to `known_limitations_page`), added by #1040 for **#1038** as the R3 manifest edit that was deliberately not bundled into the R0 documentation change recording this acceptance. Before it existed, `check_renderer_release_gates.py:1921-1924` failed any candidate classifying #1025 as `accepted_alpha_limitation`. The ledger entry is now the disposition of record: `_validate_candidate_issues` prefers the manifest classification over the bundle's (`:1918`), so a bundle cannot contradict this row in either direction. The entry's `evidence_required` strings are checked for shape only (`:248-254`); read them as an instruction to the human signer. Keep this cell and that entry saying the same thing. | `use_taa = false` — Godot's own default — for content with a moving camera. **FSR2 needs no workaround at either scale**, and neither does a still camera. |

Holding an issue open for a defect we do not own would put it in the §4 blocker
query, which would block the release on someone else's repository. That is why
#928 was closed by #988 with the boundary stated in both directions rather than
left open for #989.

## 9. How the bar is verified

**Fail-closed machine gate, plus a named human signer.**

Machine-checked, failing closed on anything missing or absent:

- the §4 blocker query returns empty;
- every required lane **ran** and passed;
- the §6 evidence bundle exists, is fresh, and its hashes resolve;
- `publicness` is set on every setting in the manifest.

Human-signed, because these are product judgements:

- the real-scan visual pass;
- the peer-comparison numbers;
- the accuracy of the known-issue disclosure.

**"Ran" is load-bearing.** A job-level `if:` yields `conclusion: skipped`, which
counts as SUCCESS against a required check — a silent total bypass. The gate must
assert execution, not merely the absence of failure. See
[evidence integrity](evidence-integrity.md).

### 9.1 What the candidate evidence bundle must contain

This is the specification #961 builds against. It was **derived by running**
`tests/ci/check_renderer_release_gates.py --mode candidate` against the real
`docs/reference/renderer_release_gate_manifest.json` until it returned
`Renderer release gate candidate check passed`, not by reading the manifest — the two
differ, because several required fields are enforced in the validator and named nowhere
in the manifest. Re-derive it the same way if the validator changes.

**Two files, never one.** The evidence bundle and the issue snapshot are passed
separately (`--candidate-evidence`, `--issues-json`) and the gate refuses them if they
are the same file: "an issue snapshot embedded in the candidate evidence cannot certify
its own blocker set".

**Top-level fields of the evidence bundle:**

| Field | Requirement |
| --- | --- |
| `commit` | must equal the run's `--expected-commit` |
| `commit_time_utc` | parseable; every artifact's mtime is checked against it |
| `release_channel` | `public-alpha` — **or** a matching `release_tag`; the selector accepts *either* (`_candidate_selector_matches`, `:900-910`), it does not require both. Set both anyway. |
| `release_tag` | matches `v*-alpha*` |
| `artifacts` | object keyed by the ten group names below |
| `gpu_harness_report` | repo-relative path to the GPU report JSON; the same file as the artifact group `gpu_harness_report` |
| `benchmark_report` | repo-relative path to the benchmark report JSON; the same file as the artifact group `benchmark_suite_report` |
| `issue_classifications` | object; classifies each open P0/P1/release-blocker |
| `resolved_manifest_issues` | proof rows for manifest-tracked blockers that are now closed |

**Ten artifact groups**, each requiring `path`, `sha256`, `godot_binary_commit` and
`godot_binary_mtime_utc`: `linux_release_archive`, `windows_release_archive`,
`runtime_validation_report`, `gpu_harness_report`, `production_evidence_summary`,
`benchmark_suite_report`, `compatibility_source_snapshot`,
`docs_release_acceptance_report`, `known_limitations_page`, `open_world_proof`. Each
path must resolve *inside* the repository, the file must exist, its re-hash must match
`sha256`, and its commit must not be stale. Its mtime must not predate `commit_time_utc` —
but note that check is **conditional**: `_candidate_artifact_mtime_failures` (`:1127-1137`)
compares only when *both* timestamps parse, and `_parse_time` (`:862-866`) returns `None`
on anything malformed, so an unparseable `godot_binary_mtime_utc` skips the comparison
silently rather than failing. Emit ISO-8601 and do not rely on the gate to catch a
malformed one. The workflow binds an eleventh group, `windows_export_template_archive`,
via `--artifact-sha`.

> **Artifact groups are integrity-checked; the five that carry a verdict are also
> content-checked (#1016, PR #1046; #1863).** `_validate_candidate_artifact_group`
> (`tests/ci/check_renderer_release_gates.py`) runs the required-field, hash, commit
> and mtime checks for every group. For a group listed under
> `artifact_requirements.content_validators` in the manifest, it then also runs
> `_validate_candidate_artifact_content`. That list holds `runtime_validation_report`,
> `production_evidence_summary` and `open_world_proof`:
>
> * **`runtime_validation_report`** must be the report of
>   `run_runtime_validation.py --profile release-ci` from the candidate commit, run with a
>   binary of that commit. Every GDScript scenario of the profile must be in it once, and
>   every scenario in it must have passed: not failed, not skipped, not without a completion
>   marker, and not without an assertion. The rules must be those of
>   `tests/runtime/runtime_scenarios.json`, not of another `--scenario-config`. The renderer
>   proof must have passed. The report must not contradict itself: a passed scenario has exit
>   code 0, no reason and its completion marker, the proof is the one its scenarios give, and
>   the run was not headless. The runner writes `schema`, `commit` and `godot_version` for
>   this check, so a report from before #1863 is refused.
> * **`production_evidence_summary`** must be the `summary.json` of
>   `collect_production_evidence.ps1` from the candidate commit, with every readiness flag
>   true and every recorded command passed. The binary, and the runtime report behind
>   `815_ready`, must be of that commit too. A true flag or a passed command next to a field that
>   makes it false (an exit code, a marker count, the painterly status, no streaming QA scene)
>   is refused. The runtime scenarios and the QA run must be recorded (`required_commands`). A flag may be waived only in the manifest
>   (`waived_flags`), with an issue number and a reason. A waiver excuses a flag that is
>   false, not a run with `-SkipQA`: QA must have run and nothing but the streaming scene
>   may be missing. No flag is waived today, and
>   `871_ready` and `902_ready` are still false on master (#1241), so no candidate can pass
>   until they are true or an owner waives them.
>
> `gpu_harness_report` and `benchmark_suite_report` are read through the top-level
> `gpu_harness_report` and `benchmark_report` paths (below). Each group must name the same
> file as its path. The other five groups are listed in
> `artifact_requirements.integrity_only_groups` with the reason why nothing reads them; a
> person has to. `--mode contract` fails for a required group that is in none of these places.
>
> Before the `open_world_proof` validator existed, a bundle pointing
> `open_world_proof` at the repository's `README.md` with a correct digest exited 0 with
> no failures; it now fails. Since decision N12 the artifact must be the
> `open_world_proof.json` that the Tier A fly-through on the HLOD route writes
> (`beyond_vram_flythrough.yml`, `mode=flythrough_hlod`), and
> `_open_world_hlod_flythrough_proof_content_failures` requires all of the following. The
> limits are in the manifest, and a value the run did not measure is null and refused.
>
> * **It is the right run:** the binary is of the candidate commit, the world was drawn on the
>   HLOD route, the file it flew is the tree that the lane verified, the run completed with
>   exit code 0, nothing else used the GPU, the lane's own verdict is PASS (camera path, card
>   and settings among others), and its forcing controls were active and fired.
> * **It streamed:** at least 150,000,000 splats (26.4 GB of GPU data, more than an RTX 3090
>   holds), and at least 1,000 nodes loaded and 1,000 evicted in each of two repetitions. The
>   cold fill does not count.
> * **The world stayed complete:** no moving frame without the world, none that drew a node
>   without data, and all 16 checkpoints reached the detail the error limit asks for: nothing
>   wanted, nothing missed, and no memory or splat limit that cut the detail short.
> * **It stayed within its means:** the first checkpoint was complete within 3.5 s of the cold
>   start, no overlap records were dropped at a checkpoint, and the route stayed within its GPU
>   memory limit.
>
> It does not judge how often a moving frame still showed a coarser node. The file reports that
> number. Until N12 the artifact was the chunk route's `open_world_corridor_proof` lane report;
> its checks and what replaces each are in
> [the ADR](../architecture/adr-open-world-proof-content-validation.md), section 7.
>
> `--mode contract` also fails if one of the three validators is removed from the
> manifest (`_validate_content_validation_coverage`). What the gate still does
> **not** do is run the lane itself. It validates a supplied report. The gate refuses
> **proof that says the wrong thing**. Producing the proof on the release commit is
> still a #961 and human-signer obligation. `workflow_blocking_behavior_machine_enforced:
> false` and the "open-world proof must be blocking rather than advisory" entry under
> `documented_non_enforced_rules` still describe the workflow, which is a separate question.

**GPU harness report.** `supervisor_exit` must be **present** and `0` — a report without
it is refused outright, which closes the delete-the-field laundering path. If present,
`totals_authoritative` must be `true`, and the run-verdict list/scalar fields must be
empty/zero. `batches` must be a **list** of objects each carrying `name`. Every batch in
`gpu_harness_policy.required_batches` must appear and meet its own `minimum_test_cases`.
The per-batch minimums live in `docs/reference/renderer_release_gate_manifest.json`, and
that manifest is the only source for them. They are not repeated here because a copy drifts
(this page once said `RendererSceneTree` needed 1 while the manifest required 2). Every batch additionally needs
`test_cases` and `assertions` as **objects**, `summary_parse_ok: true`,
`case_assert_audit_ok: true`, a `zero_assertion_cases` list, and a `zero_assert_reported`
count that reconciles with that list's length. Zero RID leaks, no timeout, `rc` 0.

**Benchmark report.** A row per lane in `benchmark_acceptance.candidate_required_lanes` —
`static_baseline`, `streaming_corridor`, `city_flyover`, `instance_storm`,
`integrity_sentinel`, `parity_fidelity` — each carrying all fifteen
`required_fields_non_null`. GPU timing is checked by name: when
`gpu_timing_available` is true, `gpu_time_frame_ms` must be a positive number; when it is
not, the row must carry an explicit `gpu_frame_time_source`/`gpu_time_frame_source` of
`"unavailable"`. Silence is a failure, not an exemption. A timed-out lane fails, and a
CPU/fallback route fails unless the lane explicitly allows it. A lane whose repository
asset manifest (`tests/fixtures/benchmark_asset_manifest.json`) gives it a `proof*`
`evidence_role` must also carry *measured* streaming evidence. No required lane has such a
role today: `streaming_corridor` and `city_flyover` gave theirs up with decision N12
(2026-12-24), because they stream nothing; `open_world_proof` is the streaming proof (§9.1).
The requirements are
`streaming_telemetry_measured: true`, a `queue_pressure` object with
`source: "streaming_state"` and a finite non-negative `frames`, and a `proof_status` of
`pass` or `warn` (`_candidate_lane_streaming_evidence_failures`). The role is read from
the repository, not from the row, so a row cannot relabel itself out of the requirement.
The row's own `proof_status` is not trusted either: the gate re-scores the row's nested
`report` against the lane's contract in `run_benchmark.py`'s `LARGE_WORLD_PROOF_CONTRACTS`
with the harness's own `_evaluate_large_world_proof_contract`, and refuses a lane that has
no contract whatever status the row claims (`_candidate_lane_proof_contract_failures`).
Before N12 neither lane had a large-world proof contract, so no run could satisfy this.

**Visual acceptance — evaluated per benchmark-lane row, not once per bundle.** Every lane
row carries its own capture fields and is checked independently
(`_candidate_lane_visual_failures`, `:1598`): at least `capture_count_min` captures;
reference-match count equal to capture count; SSIM and PSNR non-null. Two further
conditions fire only when the field is present — `capture_threshold_pass_count` must equal
`capture_count`, and `visual_reference_match` must not be `false`.

**Issue snapshot — and the bundle cannot classify anything.** This is the part of the gate
that is easiest to get wrong, so it is stated as the validator behaves rather than as the
field names suggest. The population is every **open** issue carrying `priority:P0`,
`priority:P1` or `release blocker` (`classification_labels_any`, manifest `:26-30`). For
each, exactly one outcome passes:

| Classification | Source | Result |
| --- | --- | --- |
| `blocking` | anywhere | **always fails** — "candidate issue #N is still blocking" (`:1793-1799`) |
| `accepted_alpha_limitation` / `deferred` | the **bundle**'s `issue_classifications` | **fails** — "must be tracked in `public_alpha_issue_ledger`" (`:1918-1926`) |
| `accepted_alpha_limitation` / `deferred` | the **manifest**'s `public_alpha_issue_ledger` | passes, if it carries a non-empty `evidence_required`, and for an accepted limitation a `docs_path` string-equal to `known_limitations_page` |

So `issue_classifications` in the bundle cannot admit anything the manifest has not already
admitted. **The only two passing routes for an open relevant issue are: close it, or add it
to the manifest ledger — an R3 edit needing an ADR, two reviews and CODEOWNER approval.**

> **But the gate cannot tell whether the snapshot is complete, and that is a §4.2 gap in the
> machinery itself.** `--issues-json` is parsed as supplied (`:1729-1737`, `:1883-1927`); the
> validator never queries GitHub and has no notion of what the open issue set actually is.
> An **empty** snapshot passes, except that manifest-tracked `blocking` entries must still be
> accounted for (`:1851-1880`) — which is the one thing that saved Run B in the ADR. Keeping
> the snapshot in a separate file from the evidence prevents a bundle from *certifying
> itself*; it does nothing about an omitted or fabricated row. **So "every open P0/P1/
> release-blocker is closed or ledgered" is a property of an honest snapshot, not something
> this gate establishes.** Whoever builds #961 must generate the snapshot from a live query
> in-workflow and bind it to the run, or the issue check is decorative. Recorded here rather
> than left implicit, because a criterion that cannot fail is not a criterion.

> **The real precondition, and the single largest cost of the public alpha: every open P0,
> P1 and release-blocker must be closed or ledgered.** Measured **2026-09-19**: **2 open P0**
> (#182, #184), **36 open P1**, **4 carrying `release blocker`** (#1010, #1011, #1012,
> #1016) — **38 distinct issues**. The figure moves — it was 37 hours earlier, before #1025
> gained `priority:P1` — so re-query it rather than quoting this line; the rule above is what
> binds.
>
> **Ledger contents, measured separately on 2026-09-22** (do not read the two counts as one
> subtraction): five entries — #351, #352, #360, #369, and **#1025 since #1038**. One of the
> 38 above, #1025, is therefore discharged by a ledger entry rather than still outstanding;
> the other 37 are neither closed nor ledgered. *(Amended 2026-09-25: a sixth entry, **#54**,
> was added after its acceptance. #54 is `priority:P2`, so it is not one of the 38 and moves
> neither count.)*
> An earlier revision of this section said the precondition was "#351, #352 and #360 must be
> closed"; that was wrong twice over — #351 and #352 closed in June, and the requirement was
> never about three issues.
>
> Of the ledger's own `blocking` entries, **#360 is still open** and so fails the gate;
> #351 and #352 are closed and must appear in `resolved_manifest_issues` with
> `state: CLOSED`, because an open-only snapshot will not contain them.
>
> **A gap in the other direction.** No item in §11's numbered list is still open, but
> the last five to block were all invisible to this population: #1077 (item 11, fixed
> 2026-10-04), which carries no `priority:` or `release blocker` label, and before it
> #851, #833, #929 and #54.
> (The streaming items #1016 admitted, #320, #786 and #883, are `priority:P1` and so are
> visible to it; the 50M-asset lane has no issue at all.) Those four have all left the list. (#851, still
> `priority:P2`, was fixed by #1078 and closed on 2026-10-01 (§11 item 8). #833 was fixed on master by #1027, #1031 and #1032 (§11 item 9). #929 closed on 2026-09-20; it carried only `program:prod-ready` and was never visible
> here either. #54 was accepted on 2026-09-25; it is still `priority:P2`, and its ledger
> entry answers for it only if a snapshot contains it — see its §8.1 row.)
> **#1030 is unlabelled** and invisible the same way — §11 does not list it as
> a blocker, but the known-limitations page discloses it, so it is in neither population.
> The bar's hand-derived blocker set
> and the machine's are disjoint; labelling them is a prerequisite for this gate to mean
> what §11 says it means. #1025 was in this list until 2026-09-19, when it was given
> `priority:P1` for exactly this reason — the remedy, demonstrated once.

## 10. Public Alpha — the reduced bar

The alpha exists so that design errors are found early by users rather than late
by us, while the v1.0 program is still being built.

| | Public Alpha | v1.0 Production |
| --- | --- | --- |
| Envelope | Resident scene + world node + **streaming open worlds** (see §10.1) | + multi-node |
| Blocks | User-visible correctness, **plus evidence integrity (§4.2) wherever the candidate gate relies on the evidence** | + evidence integrity everywhere |
| Visual proof | Real-scan human pass **required** | Same, across full envelope |
| API stability | **No promise**, stated plainly | Bounded public surface (§7) |
| Peer comparison | Not required | Required (§3) |
| Gate | **Fail-closed candidate gate (§9, §9.1) + human sign-off** | Same, over the full bar |
| Labelling | "Alpha" stated prominently | — |

The real-scan visual pass is required at **both** stages. An alpha may ship with
gaps; it may not ship with splats missing under its own default settings.

**Two rows of that table changed on 2026-09-17 (#1016), and both were wrong before rather
than relaxed now.**

- **Gate.** The alpha's gate was recorded as "Human sign-off". That has not been true since
  the candidate gate existed: `release_builds.yml` maps every `refs/tags/v*` to the stable
  channel, which runs `release_candidate_gate`, and `public_alpha_predicate` forecloses
  every other publishing route. A `v*-alpha*` tag must pass the machine gate **and** carry
  the human sign-off.
- **Blocks.** Evidence integrity (§4.2) was recorded as v1.0-only. An alpha that publishes
  through a fail-closed evidence gate cannot also be exempt from the rule that the evidence
  must mean something — the two are the same claim. §4.2 binds the alpha wherever the
  candidate gate rests on the evidence in question. This is a **correction, not a raised
  bar**: it makes the table agree with machinery that already ran.

### 10.1 The alpha envelope, stated precisely

"A single resident scene" is not self-explanatory, and an earlier draft of this
document said "~2M splats", a number no default sets. The alpha
envelope is:

- **Forward+, single view.** The pre-upscale composite is single-view only;
  multiview and reflection probes keep the legacy post-scene hook, and Forward
  Mobile is a separate route. None of those are in the alpha envelope.
- **`GaussianSplatNode3D` with an imported asset, and `GaussianSplatWorld3D`.**
  The world route is **in** the alpha envelope by maintainer decision, which
  makes #862 an alpha blocker (see §11).
- **Streaming open worlds are IN, as of 2026-09-17 (#1016).** This reverses the
  sentence that stood here, which read "Streaming *open worlds* remain out —
  admitting the world node is not admitting the 50M chunked ladder." That exclusion
  put this document in contradiction with the release-gate manifest, which requires
  the `open_world_proof` artifact group and the `streaming_corridor` and
  `city_flyover` benchmark lanes of **every** public-alpha candidate. Confirmed by
  running `check_renderer_release_gates.py --mode candidate` against the real
  manifest: an otherwise-complete bundle passes, and removing exactly those three
  produces exactly three failures and no others. **The gate was kept and the envelope
  widened**, not the reverse. The reasoning, the options weighed and the full cost are
  in [the ADR](../architecture/adr-alpha-envelope-widened-to-streaming.md). The 50M
  chunked ladder is therefore now an alpha item, not a v1.0 one.
- **Multi-node scenes remain out.** The widening moved streaming and nothing else.
- **TAA and FSR2 are IN.** This list was silent on the temporal stages, which
  left the #929 disposition undecidable. See the decision below for the rule it
  engages and the one exception to it.
- **Import preset and node quality pinned, not defaulted.** "Defaults"
  depends on the import route. **The module's import dialog** preselects the `desktop`
  preset (`editor/gaussian_import_dialog.cpp:973-976`): `max_splats = 750000`,
  `density_multiplier = 0.7` (`io/gaussian_import_preset.cpp:56-57`). A default
  `GaussianSplatNode3D` then caps rendering at 500,000 through its Balanced preset
  (`nodes/gaussian_splat_node_helpers.cpp:1682`). A visual pass at the dialog's
  defaults therefore signs off a scene thinned roughly fourfold. **Godot's automatic
  import** uses preset 0, which is Ultra (`max_splats = 0`, `density_multiplier = 1.0`,
  `io/gaussian_import_preset.cpp:10-19`), so no import cap or density reduction applies.
  The renderer then budgets for the asset's whole count rather than the node's
  `max_splat_count` (`renderer/gaussian_splat_renderer.cpp:127-134`, `:1617-1619`).
  Two passes at "defaults" can therefore render very different splat counts. The pass **must** state
  the import preset and node quality it ran at, or it proves nothing about the
  splat count it claims.

**Decided:** the alpha admits `GaussianSplatWorld3D`, so #862 is an alpha
blocker. Triage had classified it out-of-envelope on the assumption that the
world route was excluded; that assumption is now reversed, and the issue enters
the blocker set by this decision rather than by a change in its severity.
(#862 has since been **closed** — fixed on master by #1009.)

**Decided 2026-09-17 (#1016):** the alpha also admits **streaming open worlds**, for
the same kind of reason and with a larger consequence. Three gate requirements must now be
satisfied before a stable tag: the **benchmark lanes** `streaming_corridor` and
`city_flyover`, which since decision N12 must run and draw but claim no streaming, and the **artifact group**
`open_world_proof`, which is integrity-checked and, since #1046, content-checked — since
decision N12 against the Tier A fly-through on the HLOD route, see §9.1. Note the gate runs no lane
itself; it reads a supplied report. "Must run and pass" is a statement about the release
process, not about what the validator does. Every streaming defect becomes an alpha blocker under §4.1, moving #320,
#786, #883 and the 50M chunked asset out of the v1.0 list below. (#318 stood in that set
too and **closed on 2026-09-17**, so it moves nowhere.)

**Decided: TAA and FSR2 are in the alpha envelope** — relayed from the maintainer
through the #929 coordination thread and written down here so the rule below has
something to stand on. **The maintainer's own line on #929 or #1026 is the
authoritative record**; this paragraph is a transcription by an agent and should be
reconciled against it, not treated as the decision itself. MetalFX-temporal is
macOS-only and therefore outside the alpha's platforms (§2), not inside this
decision.

The rule this engages: **an in-envelope defect is a blocker and must be fixed; an
out-of-envelope one may be disclosed under §8.** The consequence for #929 was that
the unjittered-projection half was fixed rather than disclosed.

**The one exception, and its conditions.** An in-envelope defect may be disclosed
under §8.1 instead of blocking only when *all four* hold, and the §8.1 row says so:

1. the defect is a **residual** of something already fixed, i.e. the shipped
   behaviour is strictly better than before, not merely documented;
2. closing it requires work of a **higher risk class than the fix itself** — in
   practice R3 at the engine boundary, needing an ADR — so bundling it would trade
   a measured small change for an unreviewed large one;
3. a **workaround exists and is stated**, reachable from default settings; and
4. a **named human has accepted it as an alpha limitation**, recorded on the issue
   or the PR. Absent that acceptance the row is not valid and the defect stays in
   the §4 blocker query.

This exception is deliberately narrow. It is not "we ran out of time"; it is "the
remainder is a different, larger, riskier piece of work, the user has a way through
in the meantime, and a human said yes". A residual that meets 1-3 but not 4 is
still a blocker.

**Applied to #929:** conditions 1-3 hold — the static-camera swimming is fixed and
measured, the remainder (#1025) is *warranted* R3 and carries `needs-adr` (read condition 2
with the paragraph below it, not on its own), and the workaround is
Godot's own default settings. **Condition 4 was met on 2026-09-20**, by the maintainer,
recorded at
[#1025 comment 5752837553](https://github.com/klausi3D/godotGS/issues/1025#issuecomment-5752837553):
asked whether to accept the residual or keep it a blocker, they accepted it as a
disclosed alpha limitation. That comment is an agent's transcription of the
maintainer's instruction in session and says so; **the maintainer's own line, if they
add one, supersedes it**. Hold it to the same standard this section sets for the envelope
transcription above: it is the standing record and not the decision itself, so the §9
human sign-off — which already covers "the accuracy of the known-issue disclosure" — is
where a first-hand confirmation belongs if no maintainer-authored line appears before the
tag. **Confirmed there, not assumed there.** Note what the acceptance is *of*: it is a call
about this residual, which the envelope decision above was not — the two are separate calls and
both have now been made. The acceptance also rests on a measurement that postdates the
wording it replaced: the trail is **TAA-only and ≈1.5 px**, and under FSR2 there is no
ghosting at all.

All four conditions therefore hold, so the §8.1 `#929 residual` row is a **disclosure,
not a proposal**, and #1025 is **not** in the §4 blocker query. #929 is closed by hand
(§11 item 5); #1025 stays open as the tracking issue for the velocity write-back.

**One of the four is read, not self-evident, and it is named here rather than left to be
noticed.** Condition 2 says the remaining work must be of a *higher risk class than the fix
itself*, "in practice R3 at the engine boundary". The §8.1 row says the opposite-sounding
thing — that the velocity write-back is *not* an engine-boundary R3 change — and both are
true of different questions. `modules/gaussian_splatting/{renderer,shaders}/**` classifies
**R2** by path glob (`.agentic/policy.json`), and #1026's landed fix was R2 as well; what
makes the remainder higher is its *behaviour* — it writes an engine-owned render target that
engine stages consume — which is why #1025's own step plan classes it "R2 by path, treat as
R3", why it carries `needs-adr`, and why it would need two independent reviews and a
CODEOWNER. That is **class follows the design, not the cheaper glob**, the rule this
repository already applies in the other direction. Condition 2 is satisfied on that reading
and on no other: **if a maintainer reads "R3 at the engine boundary" literally, as requiring
an edit outside the module, condition 2 fails and #1025 must return to the §4 blocker query.**
Nothing here re-reads the condition to fit the instance; the two readings are written down so
the choice between them is visible.

> **Revoking this acceptance now costs an R3 edit, and that asymmetry is deliberate but
> must not be mistaken for the gate still being able to block.** Since #1038 put #1025 in
> `public_alpha_issue_ledger`, `_validate_candidate_issues` (`:1918`) uses the **manifest's**
> classification in preference to the bundle's, and the only earlier escape,
> `_candidate_issue_is_manifest_resolved` (`:1843-1848`), fires only for `status: "blocking"`.
> So a candidate bundle that classifies #1025 `blocking` — because a maintainer took the
> literal reading above, or simply withdrew the acceptance — **is ignored, and the gate
> passes anyway**. Putting #1025 back in the blocker set therefore means editing the ledger
> entry (two independent reviews plus CODEOWNER), not writing a different bundle. That is
> the correct place for the decision, and it means a withdrawal has to be executed in the
> manifest to take effect. Do not read a `blocking` classification in a bundle as having
> done it.

**And a §8.1 row is not by itself a machine-visible disclosure** — §9.1 sets out
what the gate actually requires (a label in `classification_labels_any`, a
`docs_path` equal to `known_limitations_page`, an entry in the manifest ledger, and
a snapshot the gate cannot verify is complete). Concretely for this row: #1025 carries
`priority:P1`, so the gate asks about it; it has the human acceptance, the `docs_path`, and
since **#1038** a `public_alpha_issue_ledger` entry. All three were needed. Until that entry
landed no candidate bundle could classify #1025 **either way** —
`accepted_alpha_limitation` failed on `check_renderer_release_gates.py:1921-1924` ("must be
tracked in `public_alpha_issue_ledger`") and `blocking` failed on `:1793-1800` — which was
the fail-closed direction, not a bug to route around. The entry is an **R3** edit to
`docs/reference/renderer_release_gate_manifest.json` (`.agentic/policy.json`, "Release /
security / CI workflow surface"), which is why it was not carried by the R0 documentation
change that recorded the acceptance. **What the entry buys is narrow**: the gate can now
resolve #1025, and nothing more. The snapshot it resolves against is still one the gate
cannot verify is complete, and the ledger is still hand-maintained (#963).

**And a caveat that is part of the decision, not a footnote.** (Since decision N12, approved 2026-12-24, the
`open_world_proof` artifact no longer comes from the corridor lane, see §9.1, and the other two lanes claim no streaming. Its world is still generated,
not captured, so the choice at the end of this section stays open.) All three lanes exist,
and none of them is release evidence today. `tests/fixtures/benchmark_asset_manifest.json`
classifies `streaming_corridor` and `city_flyover` as `lightweight_smoke` and says in its
own notes that each is "not representative chunked evidence"; it classifies
`open_world_corridor_proof` as `chunked_open_world_candidate`, "not yet promoted
real_chunked proof". Passing the three as currently classified would be a green gate over
evidence this repository says does not support the claim — the §4.2 shape, and what
`disallow_open_world_advisory_only: true` exists to forbid. **Before the alpha tag, either
the backing content is promoted to `real_chunked`, or the alpha's streaming promise is
explicitly bounded in words to what the lanes exercise.** That choice is open and is
tracked on #1016.

## 11. Work items this bar creates

Derived from the decisions above; each needs its own issue and none is closed by
this document.

**Blocking v1.0, from the full-scope envelope (§5):**

- #842 — no benchmark lane varies node count; the hundreds-of-nodes target is
  unproven, and GrandmasHouse was CPU-bound at 113 nodes. **Stays v1.0**: it is a
  multi-node item, and the #1016 widening moved streaming only.

> The streaming entries that stood here — #318, #320, #786, #883 and the 50M chunked
> open-world asset — left this list on 2026-09-17 (#1016). **Four of them moved to the
> Public Alpha list below**: #320, #786, #883 and the 50M asset. They are not resolved and
> nothing about them changed; the envelope moved underneath them. **#318 closed** the same
> day, so it moved nowhere.

**Blocking v1.0, from the bar itself:**

- Linux GPU lane, with the `qa` and `sorting` categories wired in (#596).
- Classify all 193 settings; guard that `publicness` is always set.
- Behavioural coverage for every setting classified `public`.
- Build the §9 fail-closed release gate; register it in the policy machinery
  list in the same change.
- Generated known-issue disclosure (§8).
- Peer-comparison harness and writeup (§3), out-of-band.
- Evidence-bundle format and location (§6).

**Blocking the Public Alpha:**

Derived by applying §4 to the open-issue set, scoped to §10.1, and verified
against this base. Ranked by user impact.

**Status: 13 identified, 12 fixed or closed, 1 accepted as a limitation, 0 open, 0 refuted**
(re-counted 2026-10-04: **#1077 fixed on master** by #1133 and #1145 (`0e78f528537`), and
the issue is closed — see item 11; that moves the count from 11/1/1 to 12/1/0. The four
streaming items admitted by #1016, listed after item 11, are outside this count and still
open. Re-counted before that on 2026-10-03: **#1077 added as an open alpha blocker** by maintainer decision,
[#1077 comment 5972710739](https://github.com/klausi3D/godotGS/issues/1077#issuecomment-5972710739)
— see item 11; that moves the count from 12 identified, 11/1/0, to 13 identified, 11/1/1.
Re-counted before that on 2026-10-01: **#851 fixed on master** by #1078 (`eed9879edb1`), and the issue
is closed — see item 8; that moves the count from 10/1/1 to 11/1/0. Re-counted before that
on 2026-09-30: **#833 fixed on master** by #1027, #1031 and #1032, confirmed at
run time on 2026-09-27, signed off by the maintainer on 2026-09-30, and re-confirmed on
the current template on 2026-10-03 — see item 9; that moves the count from 9/1/2 to 10/1/1, and the one
then still open was #851. Re-counted before that on 2026-09-25: **#54 accepted** by the maintainer as a disclosed public-alpha
limitation, [#54 comment 5838456717](https://github.com/klausi3D/godotGS/issues/54#issuecomment-5838456717).
It stays open as the tracking issue for the engineering fix, so it is counted as accepted
rather than folded into the closed column; that moves the count from 9/3 to 9/1/2. The two
then still open were #851 and #833. Re-counted before that on
2026-09-20: #862, #986 and #987 closed since this list was written, fixed on
master by #1009 and #999; **#930 closed FIXED by #999** on 2026-09-17, so it is no longer
"refuted" and sits in the fixed column; and **#929 closed by hand on 2026-09-20** — the
jitter half landed in #1026 and the disposition this line previously flagged as
outstanding was made, accepting the #1025 residual under the §10.1 exception, which is
what moves the count from 8/4 to 9/3; the three then still open were #851, #833 and #54.) **Plus four
streaming items admitted by the #1016 widening — see the table after item 10.** Several
were found
not by triage but by **verification conditions attached to a fix in flight** —
#980 by the tooling built to demonstrate #586's reload path, #985 by the
condition requiring #980's deferred triggers to be covered, and #986/#987 by the
reproduce-before-fixing condition on the composite track. None would have been
found by reading issues. That is the argument for keeping such conditions
attached to the remaining tracks, and the reason this list is treated as a floor
rather than a ceiling.

1. **#980** — **fixed on master** by #984 (`330a764fc14`). Calling the
   GDScript-bound
   `GaussianSplatRenderer.reload_gpu_sorting_config_from_project_settings()` at
   runtime, **with no configuration change at all**, left the instance
   depth-sort pipeline unable to build its uniform set (binding 6 invalid) on
   every subsequent frame; `visible_splats` dropped to 0 until the process
   exited. The published instance contract kept copies of freed sort-buffer
   RIDs, and on the resident route — the alpha's node route — nothing detected
   the change, because the contract's own generation was computed from the stale
   RIDs. Fixed by republishing at the single funnel, with a load-bearing
   `stale_sort_buffer_handles` diagnostic so a future path outside the funnel
   fails with a reason rather than a raw binding error.
2. **#985** — **fixed on master** by the same PR. Deferred rebuild triggers
   (`set_quality_preset`, the runtime sort-algorithm override) only armed a flag,
   and the refresh site sat *below* the branches gated on it, so on the node
   route a preset change was never serviced and the sort reported no visible
   splats for the session — **silently**, with no binding error at all.
3. **#586** — **fixed on master** by #976 (`af178febda3`), #977 (`54d49894fa4`)
   and #982 (`7dd6f9e6606`): an unsorted global composite is now rejected rather
   than presented, a missing tile sorter retries on the shared GPU-003 backoff
   instead of latching, and a failed grow keeps the working sorter. Retained
   here with its residual: the grow still retires the old sorter *before* the
   enlarged buffers are allocated, so a buffer-allocation failure during a grow
   still loses both, and the reduced-capacity fallback then churns per frame.
   That residual is pre-existing, narrower than what was fixed, and is a
   code-reading finding **not reproduced on NVIDIA** — unproven, not absent. It
   is disclosed under §8 rather than blocking.
4. **#862** — **fixed on master** by #1009, and the issue is closed.
   `GaussianSplatWorld3D` never resubmitted when the assigned world's parameters
   changed, so edits silently did not apply. It entered this set by the §10.1
   envelope decision, not by triage ranking, which had classified it
   out-of-envelope.
5. ~~**#929** — splats swim under FSR2~~ — the **static-camera** jitter defect, **fixed**
   in #1026; the residual that remains is **TAA-only** and FSR2 does not ghost at all.
   **Struck on 2026-09-20: closed by hand, with its residual accepted under the §10.1
   exception.** The entry is kept struck
   rather than deleted so the disposition it was waiting on stays readable. **Re-decided
   and split.** This entry
   previously read "Blocked on the #921 disposition"; that disposition was made
   and landed (Option B pre-upscale hook, #924), so the block no longer exists.
   Measurement then narrowed the claim: under **TAA** splats do not swim at all
   — they are bit-stable and simply never antialiased, because Godot's
   `taa_resolve.glsl` is never handed the jitter and only accumulates. Under
   **FSR2** they do swim, because FSR2 *is* handed the jitter and un-jitters an
   input that was never jittered. The cause is that the splat projection ignored
   `scene_data->taa_jitter`. **That half is fixed**, with a QA oracle that was
   red on the unfixed tree. The moving-camera half is **not** fixed, and is
   tracked as **#1025** — but #1025's own measurement narrowed it again: the trail
   is **TAA-only and ≈1.5 px**, and under FSR2 there is no ghosting at all. It
   needs a velocity write-back, which that investigation measured as module-side
   and near-free rather than the engine-boundary R3 change assumed here; what
   holds it out of the alpha is that a *wrong* velocity smears confidently. Same
   composite/temporal seam as #989 — which touches the very destination alpha that
   is silently feeding FSR2's reactive mask.

   **What happened.** The jitter fix merged as #1026 saying `Refs #929`, never a
   closing keyword, so nothing closed automatically. The disposition a human owed was
   the §10.1 condition-4 acceptance, and it was made on 2026-09-20: **accepted** —
   [#1025 comment 5752837553](https://github.com/klausi3D/godotGS/issues/1025#issuecomment-5752837553),
   with #929's own closing note at
   [#929 comment 5752839107](https://github.com/klausi3D/godotGS/issues/929#issuecomment-5752839107).
   The accepted branch's four consequences have all been carried out: #929 is closed by
   hand, this item is struck, the §8.1 `#929 residual` row has lost its *proposed*
   marker, the limitation is listed on the known-limitations page, and the status line
   above was re-counted to 9 fixed or closed / 3 open (since re-counted again for #54).

   The not-accepted branch — #1025 replacing #929 as item 5, the §8.1 row deleted, and a
   `priority:P0` / `priority:P1` / `release blocker` label applied to #929 — did not
   happen and is recorded only so the choice that was made is legible against the one
   that was not. #929 needed no label in the end, because it is closed; **#1025 carries
   `priority:P1` in its own right**, which is what makes the gate ask about it.
   The `public_alpha_issue_ledger` entry #1025 also needed (§9.1, §10.1) — an R3
   manifest edit — was added by **#1038**, so the disclosure is now machine-visible
   as well as human-visible.

   #929 itself carried no remaining work either way: the residual lives in
   #1025, which already carries `priority:P1`.
6. **#986** — **fixed on master** by #999, and the issue is closed. It was the
   painterly root cause: painterly's own viewport composite could never load (a
   malformed `#[vertex]` marker and a 36-vs-48 push-constant mismatch), so
   painterly fell through to the standard composite.
7. **#987** — **fixed on master** by the same PR, and the issue is closed.
   Painterly rendered nothing at the shipped `composite/depth_test = true`
   default. It was **downstream of #986, not independent:** the standard
   composite it fell through to demands `raster_output.depth`, which
   `render_painterly_stage` never assigned, so repairing #986 resolved it.
8. ~~**#851** — black contours and inert shadows with painterly enabled.~~ **Struck on
   2026-10-01: fixed on master** by #1078 (`eed9879edb1`), and the issue is closed. The
   painterly producer now writes the whole lighting family through the same applier as the
   baseline, which sets the per-splat `direct_lighting_mode = 1`
   (`interfaces/painterly_renderer.cpp:1765` at the time; that file was deleted with the
   screen-space painterly pass in #1611, and painterly is now refused), so painterly is lit by the scene and can no
   longer reach resolve-time mode 0. The re-test this entry asked for was made at the shipped
   `composite/depth_test=true` (real scan, NVIDIA only; the evidence is in #1078). Shadows now
   respond, and with stylization off painterly's tile output is bit-identical to the baseline,
   so the mode-0 contours cannot appear. The entry is kept struck rather than deleted so the
   disposition stays readable. **Still open, and not #851:** lit painterly changes the
   stylized look and keeps some dark specks from the stroke passes, which #1078 hands to the
   §10 real-scan visual pass.
9. ~~**#833** — starter-template overlay never updates.~~ **Struck on 2026-09-30: fixed on
   master** by #1027 (`511acdc0fc9`: the template's scripts parse and attach, plus the static
   `check_shipped_project_scripts.py` guard), #1031 (`e2f1c2f6850`: every displayed row reads
   a registered monitor or a `get_statistics()` key, and renders `n/a` where there is no
   producer) and #1032 (`bdabe6988fa`: README and GDScript reference). The entry is kept
   struck rather than deleted so the disposition stays readable.

   **Evidence:** a one-off runtime check, recorded in full at
   [#833 comment 5856499938](https://github.com/klausi3D/godotGS/issues/833#issuecomment-5856499938)
   (2026-09-27: probe script verbatim, the exact command, the binary and commit, raw
   per-run monitor tables) and **re-run on the current template on 2026-10-03**,
   [#833 comment 5970504694](https://github.com/klausi3D/godotGS/issues/833#issuecomment-5970504694).
   The re-run was needed because #1093 (`987661737d2`) changed the template's
   `project.godot` after the first runs (dev editor from `6f4552076c7`), so those no longer
   exercised the shipped configuration. The re-run uses a dev editor built clean at
   `eff00db450c`, the same probe (v2, same sha256) and the same command. Between
   `eff00db450c` and `64cb1fee056`, `templates/` and `performance_monitors.{h,cpp}` are
   unchanged. This is **not a lane**: the probe is an uncommitted scratch autoload, and the
   records are what make it reproducible. What they show:
   - **Before** (the tree just before #1027, same binary): two `Parse Error`s, a scene root
     with no script, 18 of the 57 monitor ids in the overlay source unregistered, and the
     panel reading `Initializing...` for the whole run.
   - **After** (five windowed runs at 1280×720, CI idle): no parse, load or missing-monitor
     errors; root, overlay, node and camera attached; 0 of 52 ids unregistered; 28–29
     distinct panel texts in ~32 refreshes; `cpu_setup_time_ms` at 82–91 distinct values
     per run; `aggregated_count` following a camera move (14,446 → 21,387).
   - **After, current template** (2026-10-03, three windowed runs at 1280×720, CI idle):
     the same result. No parse, load or missing-monitor errors; root, overlay, node and
     camera attached; 0 of 52 ids unregistered; 29–31 distinct panel texts;
     `cpu_setup_time_ms` at 68–87 distinct values per run; `aggregated_count` following
     the camera move (14,446 → 20,449–21,622).
   - In both sets of runs, `streaming_monitor_ready` read 0, so the LOD, streaming and streaming-VRAM blocks show
     `n/a` rather than their getters' `0` / `1` / `1.0`.

   **Signed off on 2026-09-30.** The maintainer gave the visual sign-off, on the runtime
   contact sheet from the 2026-09-27 runs
   ([record](https://github.com/klausi3D/godotGS/issues/833#issuecomment-5919843709)). It
   covers the overlay only, not the gaps listed next. It predated #1093, so **the maintainer
   re-confirmed it for the current template on 2026-10-03**, on the 2026-10-03 re-run
   ([record](https://github.com/klausi3D/godotGS/issues/833#issuecomment-5972710512)).

   **Not checked:** the streaming rows with a streaming system attached, and a second GPU
   vendor.

   **Seen, and not caused by this fix (#1077):** every run in both sets, the pre-fix one
   included, exited abnormally at shutdown, **after** the probe's checks had completed, with
   `RenderingDevice::free` called off the render thread under the template's
   `thread_model=2`. Both builds (`6f4552076c7`, `eff00db450c`) predate #1133. **The crash is
   fixed on master by #1133** (`4047cb4b091`). The independent review
   ([#1133 review](https://github.com/klausi3D/godotGS/pull/1133#pullrequestreview-5389066529))
   measured the base at `0xC0000409` in 3 of 3 windowed runs and #1133 at exit 0 in 3 of 3,
   with the `free` / `SafeRefCount` errors gone. What remained is item 11, now fixed by #1145. The
   #1030 polling crash was not observed.
10. ~~**#54** — dropped tiles when overlap-record demand outruns the allocated capacity~~
   (briefly after a sudden close-up at defaults; lastingly only above the configured
   cap, default 100M), on close-up dense scenes. **Struck on 2026-09-25: accepted as a
   disclosed public-alpha limitation**
   ([#54 comment 5838456717](https://github.com/klausi3D/godotGS/issues/54#issuecomment-5838456717)).
   #54 stays open as the tracking issue for the engineering fix. The entry is kept struck
   rather than deleted so the disposition it was waiting on stays readable. **Reproduced and characterised on hardware 2026-09-22** (see the §8.1
   row): the artifact is a hard horizontal boundary with background below it,
   stable frame to frame, with the surviving region pixel-identical to a clean
   render — a capacity-envelope defect, not a correctness one. The disclosure that
   was proposed here was accepted, so its three consequences have been carried out:
   the §8.1 `#54` row has lost its *proposed* marker, the user-facing entry has moved
   out of the known-limitations page's fenced "Proposed, not yet accepted" section
   into its accepted part, and this item is struck with the status line above
   re-counted. #54 also has a `public_alpha_issue_ledger` entry, so the gate resolves it
   as `accepted_alpha_limitation` whenever a candidate's issue snapshot contains it
   (§9.1). **The one thing that would undo
   this is a measurement of a default-configured in-envelope scene exceeding the 100M
   cap**: the acceptance lapses on it, and #54 returns to this list. The extrapolated
   cap is reached at ≈1.8M visible splats at 1080p. Whether a splat limit keeps a
   scene below that depends on the route: Godot's automatic (Ultra) import applies
   none, while the module's import dialog (`desktop`, 750,000) and the node's
   `max_splat_count` (500,000 on a default `GaussianSplatNode3D`, 1,000,000 on
   `GaussianSplatWorld3D`) do. That is an estimate, and whether real scenes reach
   it is unmeasured.

11. ~~**#1077** — the starter template prints `This function (finalize) can only be called
   from the render thread` once at quit, under its `thread_model=2`.~~ **Struck on
   2026-10-04: fixed on master** by #1133 (`4047cb4b091`, the module-side render-thread
   race and the shutdown crash, see item 9) and #1145 (`0e78f528537`). #1145 backports the
   open upstream fix godotengine/godot#123391: after the render thread is joined, the main
   `RenderingDevice` is made current on the main thread again, so `finalize()` runs instead
   of failing its thread guard (`rendering_device.cpp:7191`). The issue is closed. The entry
   is kept struck rather than deleted so the disposition stays readable. It was added on
   2026-10-03 by maintainer decision
   ([record](https://github.com/klausi3D/godotGS/issues/1077#issuecomment-5972710739)) and
   not ranked against items 1–10.

   **Correction.** This entry previously attributed the error, following the #1133 review's
   inference, to the GS manager destroying its local devices on the main thread. #1145's cdb
   trace refuted that: the failing call was the **main** device, freed by
   `~DisplayServerWindows` from `finalize_display` after the render thread had exited.

   **Evidence:** the [independent review of #1145](https://github.com/klausi3D/godotGS/pull/1145#pullrequestreview-5404840280)
   re-ran the base and fix binaries on 2026-10-04: windowed starter template,
   `thread_model=2`, 3 runs each, alternated, CI idle, under the heavy-work lock.
   - **Base:** the `finalize` error in 3 of 3 runs, `ObjectDB instances leaked` in 3 of 3,
     exits 0 / 139 / 0.
   - **Fix:** 0 of 3 and 0 of 3, exit 0 in all three. The only `ERROR` line left is the
     pre-existing `Can't create an accessibility driver`.
   - A cdb trace on the fix binary shows the main device's `finalize()` running with no guard
     error. With `--verbose`, the PR reports zero leaked RIDs.

   The intermittent base exit 139 is covered by the mechanism and the trace, not by three
   clean runs alone.

   **Not checked:** D3D12, AMD, Intel, Linux, macOS, release templates and exported builds
   (NVIDIA RTX 3090, Vulkan, Windows, `-O0` dev editor only). No automated lane asserts this
   yet; that is tracked as #1148. The backport is recorded in `ENGINE_PATCHES.md`, to be
   dropped once upstream merges an equivalent.

**Admitted by the #1016 widening (2026-09-17).** These are not new defects and were not
re-triaged; they were v1.0 items that the envelope change brought inside §4.1. They are
listed unranked, in a table rather than continuing the numbering above, because their
severity against items 1–10 has not been assessed — and because a continued ordered list
renumbers itself from 1 on the docs site.

| Item | What it is |
| --- | --- |
| **#320** | `O(total_chunks)` work in streaming visibility, LOD, eviction and atlas registry. |
| **#786** | `qa_stream_visual_smoke` never reaches visual readiness on a real GPU (luma variance 0.00009 against a 0.0002 gate, reproducibly). The scene is quarantined. |
| **#883** | GPU streaming stress `frame_p95_to_avg_ratio` 3.69 on an idle runner. |
| *(no issue)* | The **50M chunked open-world asset** must become a passing lane, not a contract. |

**Streaming's QA coverage is entirely switched off.** All four streaming QA scenes are
quarantined at `tests/examples/godot/test_project/scripts/qa_test_runner.gd:51-84`:
`qa_stream_visual_smoke` (#786), `qa_stream_multi_asset` ("until the runtime surface can
prove true resident/streaming coexistence"), `qa_stream_chunk_loading` and
`qa_stream_eviction_churn` (both "streaming monitors not populated"). The last three carry
no issue number. **Un-quarantining them is now alpha work rather than v1.0 work.**

Recording them as accepted alpha limitations under §8 is **not** an equivalent route, and
an earlier revision of this section wrongly offered it as one. A switched-off scene is a
coverage gap, not a user-facing defect: it has no symptom a user can hit and no workaround,
and it cannot satisfy the limitations page's fifth admission bullet — evidence that the
limitation does not hide a renderer correctness failure — because a disabled scene is
exactly the thing that could be hiding one. The three unnumbered entries need issues first.

**#928 is closed** by #988. What remains of its symptom is upstream and
disclosed as #989 (§8.1).

**#930 is closed FIXED** by #999 (2026-09-17). This paragraph used to read "#930 is
refuted only while #986 stands … whoever fixes #986 must land the decode with it". That
prediction was correct and has been discharged: the #986 repair landed the sRGB decode
with it, so painterly is no longer decoded by accident through the standard composite's
fallthrough. Recorded rather than deleted, because the mechanism is the reason the
condition was attached to the fix in the first place.

**Painterly's defects are one class, not four.** `render_painterly_stage` does
not populate fields `render_baseline_stage` does — `raster_output.depth` (#987)
and `lighting_mode` (#851) are the two found so far, and there is no reason to
believe they are the only two — and there were not: #1018 (frozen per-node wind) and
#1001 (`blend_strength` a hard-wired no-op) have since been found in the same class, after
#986 landed. The enumeration this paragraph demanded — **every field the baseline stage
assigns, verified present in painterly** — was **not** done by the #986 repair and is
still outstanding. A secondary consequence already noted: invalid
`raster_output.depth` makes the pipeline invalidate its cached render every
frame, so painterly permanently defeats cached-render reuse — a silent cost, not
a correctness defect, and it belongs with the same repair.

**Do not "constrain painterly to `depth_test=false`".** Before #999 it appeared to work
there only because two defects cancelled: #986 removed painterly's composite, and at that
setting the missing-scene-depth check collapsed so the fallthrough proceeded. Both are
repaired now, which is precisely why the constraint must not be reintroduced — it would
bake in an accident that no longer exists.

Plus the real-scan visual pass on the §10.1 envelope, which is the gate itself.

**#921 / GPU-001 is not in this list.** The code fix landed in #924
(`873025f5783`), an ancestor of this base: the composite now runs at the
pre-upscale seam before the FSR2/TAA block
(`servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:2658-2683`),
and #965 added a blocking QA scene covering depth-test-on at scale 1.0 and 0.75.
What remains open on #921 is the **human visual disposition** requested
2026-08-23, plus one coverage gap: FSR2 has only a source-order guard and no
pixel lane, so the production-defaults QA scene needs an FSR2 row. An earlier
draft of this document described #921 as a live "splats absent" defect. That was
wrong at this base, and is recorded here rather than silently corrected —
under §8 a doc asserting behaviour the code no longer has is itself a defect.

**Newly identified, not previously tracked:**

- `enable_direct_lighting` is the true master gate for the lighting path
  (`shaders/tile_binning.glsl:1306`), but it is hardcoded `true` at
  `renderer/render_pipeline_stages.cpp:2253` and
  `renderer/tile_renderer.cpp:1494` and is exposed by no project setting; only a
  unit test sets it false (`tests/tile_renderer_regression_test.cpp:945`). A game
  shipping plain splat rendering with no lights cannot skip that path. Needs an
  issue.
- Docs asserting behaviour the code contradicts (§8). Two confirmed at the base
  commit: `docs/performance/gs_quantization_tradeoff.md:63` still calls quantized
  assets "effectively unlit", a symptom fixed in #510; and
  `renderer/sh_config.h:33` documents SH band 3 as "16 coefficients = 48 values"
  while `PackedSphericalHarmonics::MAX_ENCODED_COEFFICIENTS` is 12
  (`renderer/gaussian_gpu_layout.h:239`), so three band-3 coefficients are
  silently dropped even at full quality. A sweep for further instances is itself
  a work item.
