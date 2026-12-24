# ADR: v1.0 scope for splat animation and collision (decision D-6)

- **Status:** Accepted — decided by the owner on 2026-11-10. The owner's confirming comment on the PR that adds this ADR and its merge confirm that the recorded text matches the decision (see **Confirmation** under each decision below).
  **The animation part (D-6a) was replaced by the owner on 2026-12-24**, see
  [Animation, revised](#animation-revised-d-6a-2026-12-24). The collision part (D-6b) is unchanged.
- **Date:** 2026-11-10.
- **Risk:** this document is R0 (`docs/**`). It changes no code. The work it schedules is R3:
  animation in the render path touches the instance buffer, sort input, HLOD and
  persistence; collision proxies add an import output, and a cache version bump if the
  proxies go through the PLY import cache.
- **Refs:** decision D-6 of the 2026-11 codebase audit; finding I-13 (issue #1186); the
  audit capability rows "Keyframe / 4D animation" and "Collision / raycast proxies".
- **Related ADRs:** [One route, many demand producers](adr-one-route-many-producers.md)
  (decision 1: static, movable and interactive objects in one frame);
  [Hierarchical LOD for streamed splat worlds](adr-hlod-streaming.md).
- **Paths** are relative to `modules/gaussian_splatting/`. Each claim below was re-read at
  `b58bbe35d1f`.

This record makes two separate decisions, animation and collision. Each has its own options
and its own entry under [Owner decision](#owner-decision).

## 1. Problem

### 1.1 Animation has no render consumer

`GaussianAnimationStateMachine` is a registered class (`animation/animation_state_machine.cpp`,
1,119 lines, plus `animation/keyframe_interpolator.cpp`, 360 lines, and
`core/gaussian_data_animation.cpp`). `GaussianData` binds `set_animation_state_machine`,
`update_animation` and the `get_animated_*` samplers, so scripts can sample it. No part of the
renderer, the nodes or the shaders reads it; [Animation](../features/animation.md) states
that nothing renders it. Two engine paths read it only to refuse an animated source:

- the HLOD runtime cut (`lod/hlod_runtime_cut.cpp`): "Source animation and runtime overlays
  are unsupported";
- the HLOD snapshot capture in `GaussianSplatWorld` (`core/gaussian_splat_world.cpp`): a
  source with an animation makes the snapshot invalid, and capture fails with
  `hlod_payload_layout_or_deformation_unsupported`, or with
  `hlod_source_changed_during_capture` if the animation appears during capture.

Two persistence paths read and write it. The scene serializer writes and reads an
`ANIMATION_DATA` chunk (`persistence/gaussian_scene_serializer.cpp`). The incremental saver
(`persistence/incremental_saver.cpp`) records animation changes. Its bound
`load_and_apply_changes` method applies recorded animation deltas to a
`GaussianAnimationStateMachine`. Its bound `create_baseline` method serializes the supplied
animation into a full baseline through the scene serializer.

What moves on screen today is node transforms, a project-wide wind field and at most
`GS_MAX_SPHERE_EFFECTORS` (4) sphere effectors per renderer. There is no keyframed or
skinned splat animation (I-13).

### 1.2 There is no collision proxy

No code in the module generates collision or raycast geometry from splats, and no page under
`docs/features/` or `docs/user/` describes one. Splats are not physics geometry. A
first-person exploration game needs walkable surfaces on a scanned house.

## 2. Options

### 2.1 Animation

- **Option A1: consume the state machine in the render path.**
  - Cost: an R3 project. A design ADR for rigid-part versus skinned animation, GPU sampling,
    the sort input, HLOD integration, persistence versioning and a per-frame byte budget,
    then several R3 slices.
  - Enables: keyframed and 4D splat animation in games; the existing 1,500 lines gain a
    consumer.
  - Limits: the HLOD refusals of animated sources must be lifted for animated objects to
    share a frame with a streamed world.
- **Option A2: remove the machinery until a game needs it.**
  - Cost: a staged removal of a public class, its `GaussianData` bindings, its persistence
    chunk, tests and docs.
  - Enables: less unreachable code; the HLOD refusal clause goes away.
  - Limits: no splat animation in v1.0; re-adding it later starts from a design, not from
    this code.

**Audit recommendation: A2**, remove the unused animation machinery.

### 2.2 Collision

- **Option C1: bake mesh collision proxies at import.**
  - Cost: an R3 project: proxy kind, storage format, importer option, cache version,
    per-chunk proxies for streamed worlds.
  - Enables: walkable scanned scenes without manual work per level.
  - Limits: proxy quality depends on the bake; thin or noisy scan regions need a fallback.
- **Option C2: level designers author collision by hand.**
  - Cost: no engine work; manual work in every scene.
  - Enables: exact control where it matters.
  - Limits: does not scale to large scanned worlds.

**Audit recommendation: C1**, because baking is cheaper than hand authoring for a scanned
house.

## Owner decision

### Animation (D-6a)

- **Option chosen:** **A1, keep animation and wire it into the render path.**
- **Decided by:** the owner, 2026-11-10.
- **Recorded in:** the owner's answer in the 2026-11-10 session, recorded in this ADR.
- **Confirmation:** the pull request that adds this ADR, [#1399](https://github.com/klausi3D/godotGS/pull/1399), was opened from the owner's
  account (`klausi3D`), as every agent PR here is, and GitHub does not let a PR's author
  approve it (see "Require review from Code Owners" in
  [GitHub settings](../governance/github-settings.md)), so an approving review cannot be
  obtained. The confirmation is the one practised for the owner's OK
  ([Review and merge policy as practised](adr-review-merge-policy.md)): a
  [comment on #1399](https://github.com/klausi3D/godotGS/pull/1399#issuecomment-6778694507), posted from `klausi3D` on 2026-11-10 by
  the coordinating agent, quotes the owner's OK given in the coordination session that day
  (“ja ich stimme den adrs zu. so machen wir es erstmal.”) and states that the owner confirms the recorded text of decisions D-1 to D-8
  matches the decisions; `klausi3D` then merged #1399 (`821c17e4e6c`).
- **Rejected:** A2, the audit recommendation. Removal would have deleted about 1,500 lines
  with no consumer and the HLOD refusal clause, at the price of no splat animation in v1.0.
  The owner keeps animation in v1.0 and accepts the R3 render work it needs.
- **Follow-up:** CLN-SH06 (epic). CLN-SH06-1 writes the animation render ADR first, then
  CLN-SH06-2 to CLN-SH06-5 implement it.

### Animation, revised (D-6a, 2026-12-24)

- **Option chosen:** **`AnimationPlayer` is the only way to animate splats.** It animates the
  properties of the nodes: the transform, and with #1782 colour, glow and the regions of a
  `GaussianSplatNode3D`. This replaces A1, and it is not A2 either: nothing is removed.
- **`GaussianAnimationStateMachine` is deprecated.** The class, its `GaussianData` bindings and
  the `ANIMATION_DATA` chunk stay, so projects and files that contain one still load. No renderer
  will read it, and it gets no new features.
- **Decided by:** the owner, 2026-12-24, in the coordination session of that day.
- **Reason:** `AnimationPlayer` has an editor, blending and method tracks, and animates splats
  together with everything else in the scene. Keyframes for each splat would need a second path
  through the instance buffer, the sort input, HLOD and persistence.
- **Given up:** keyframed (4D) motion of single splats in v1.0.

### Collision (D-6b)

- **Option chosen:** **C1, bake collision proxies at import.**
- **Decided by:** the owner, 2026-11-10.
- **Recorded in:** the owner's answer in the 2026-11-10 session, recorded in this ADR.
- **Confirmation:** the pull request that adds this ADR, [#1399](https://github.com/klausi3D/godotGS/pull/1399), was opened from the owner's
  account (`klausi3D`), as every agent PR here is, and GitHub does not let a PR's author
  approve it (see "Require review from Code Owners" in
  [GitHub settings](../governance/github-settings.md)), so an approving review cannot be
  obtained. The confirmation is the one practised for the owner's OK
  ([Review and merge policy as practised](adr-review-merge-policy.md)): a
  [comment on #1399](https://github.com/klausi3D/godotGS/pull/1399#issuecomment-6778694507), posted from `klausi3D` on 2026-11-10 by
  the coordinating agent, quotes the owner's OK given in the coordination session that day
  (“ja ich stimme den adrs zu. so machen wir es erstmal.”) and states that the owner confirms the recorded text of decisions D-1 to D-8
  matches the decisions; `klausi3D` then merged #1399 (`821c17e4e6c`).
- **Rejected:** C2. Hand authoring needs no engine work but does not scale to scanned
  worlds.
- **Follow-up:** CLN-SH04 (epic). CLN-SH04-1 is the collision-proxy bake ADR,
  [Collision shapes baked from splats](adr-collision-proxies.md), which the owner accepted on
  2026-12-24: automatically baked meshes, off by default at import. CLN-SH04-2 to CLN-SH04-4
  implement it.

## 3. Consequences

### 3.1 For the codebase

- `GaussianAnimationStateMachine`, its `GaussianData` bindings and the `ANIMATION_DATA`
  persistence chunk stay loadable. Since 2026-12-24 they are deprecated; nothing is removed.
- The HLOD refusals of sources with such an animation stay (until 2026-12-24 they were work
  items of the animation track, CLN-SH06): the runtime cut (`lod/hlod_runtime_cut.cpp`) and the
  world's HLOD snapshot capture (`core/gaussian_splat_world.cpp`).
- Collision proxies become an import output. If the proxies are stored in, or produced by,
  the PLY import cache path, `PLY_CACHE_VERSION` (`io/ply_loader.cpp`) must be bumped, so
  that caches written before the bake are re-parsed rather than served without proxies. The
  precedents are versions 3 and 4, recorded in the comment above that constant: neither was
  a layout change; each was bumped because an existing cache would have loaded with stale or
  missing content. The collision-proxy ADR (CLN-SH04-1) chooses the storage and states
  whether this applies.

### 3.2 For the cleanup plan

| Task | Effect |
| --- | --- |
| CLN-SH06 and children | Confirmed on 2026-11-10. Since 2026-12-24 only the animation of node properties; rendering the state machine is dropped. |
| CLN-SH04 and children | Confirmed. |
| CLN-AR09-6, CLN-AR09-7, CLN-AR09-8 (animation removal) | Void. Deprecated is not removed; a removal needs its own owner decision. |
| Finding I-13 | Moves from CLN-AR09 to CLN-SH06: since 2026-12-24 it is closed by the deprecation: the class is documented as not rendered. |

## 4. Out of scope

- Any code, shader, format or test change. Each follow-up task cites this ADR.
- The animation render design: rigid-part or skinned, where sampling runs, how animated
  sources join the HLOD route, the persistence version and the byte budget (CLN-SH06-1).
- The collision proxy design: mesh or other proxy kind, storage, per-chunk proxies, size
  budget (CLN-SH04-1).
- The other slices of the CLN-AR09 dead-code epic (CLN-AR09-1 to CLN-AR09-5).
