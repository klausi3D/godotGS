# Render Pipeline Architecture

This document describes the runtime render pipeline in detail: frame entry, route selection, stage execution, and fallback behavior.

## Canonical Pipeline Entry Points

- Frame entry: [../../modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp](../../modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp) (`render_scene_instance`)
- Streaming path orchestration: [../../modules/gaussian_splatting/renderer/render_streaming_orchestrator.cpp](../../modules/gaussian_splatting/renderer/render_streaming_orchestrator.cpp)
- Instancing execution mode decisions: [../../modules/gaussian_splatting/renderer/render_instancing_orchestrator.cpp](../../modules/gaussian_splatting/renderer/render_instancing_orchestrator.cpp)
- Stage runner interface: [../../modules/gaussian_splatting/renderer/render_pipeline_stages.h](../../modules/gaussian_splatting/renderer/render_pipeline_stages.h)
- Stage implementations: [../../modules/gaussian_splatting/renderer/render_pipeline_stages.cpp](../../modules/gaussian_splatting/renderer/render_pipeline_stages.cpp)
- Tile raster/resolve backend: [../../modules/gaussian_splatting/renderer/tile_render_stages.cpp](../../modules/gaussian_splatting/renderer/tile_render_stages.cpp)

## Frame Execution Flow

### Route Decisions

The renderer tests resident preference first. Only its **No** branch continues to the second decision.

<figure class="gs-flow" markdown="1">
  <ol class="gs-flow__steps" aria-label="Backend decisions in priority order">
    <li>
      <strong>Prefer resident?</strong>
      <ul class="gs-flow__branches">
        <li><small>Yes: resident attempt<br>Accepted: shared stages<br>Rejected: typed skip</small></li>
        <li><small>No: check the streaming request</small></li>
      </ul>
    </li>
    <li>
      <strong>Streaming requested?</strong>
      <ul class="gs-flow__branches">
        <li><small>Yes: streaming readiness<br>Ready: shared stages<br>Not ready: typed skip</small></li>
        <li><small>No: explicit resident attempt<br>Accepted: shared stages<br>Rejected: no frame, no typed skip</small></li>
      </ul>
    </li>
  </ol>
  <figcaption>A rejected preferred-resident attempt or an unavailable/rejected streaming path ends this frame. Neither falls back to the other backend in the same frame. See <a href="#execution-details">Execution Details</a> for the calls and diagnostics.</figcaption>
</figure>

### Shared Stages

<figure class="gs-flow" markdown="1">
  <ol class="gs-flow__steps" aria-label="Common stage order">
    <li><strong><a href="#cull-stage">Cull</a></strong><small>Determine visible splats</small></li>
    <li><strong><a href="#sort-stage">Sort</a></strong><small>Prepare sorted indices</small></li>
    <li><strong><a href="#raster-and-composite">Raster / composite</a></strong><small>Prepare and integrate output</small></li>
  </ol>
  <figcaption>Stage order, not a guarantee of dispatch or completed output: individual stages can skip or reject work. Resident execution drives the sequence per instance pass; streaming uses one frame entry.</figcaption>
</figure>

### Execution Details

1. `GaussianSplatRenderer::render_scene_instance` initializes per-frame state and camera/view context.
2. The renderer builds the frame's backend plan (`build_frame_backend_plan`) and picks exactly one route:
   - **Resident, tried first** when `FrameBackendPlan::prefer_resident_backend` is set. `_try_render_resident_frame` publishes the resident instance contract (`_publish_resident_direct_data_contract`, backed by `ResidentInstanceContractPublisher`), then calls `render_instanced`. If the contract cannot be published, the frame is skipped with a typed `resident_not_feasible` route. Streaming is not tried on the same frame.
   - **Streaming** when streaming is requested and ready. `RenderStreamingOrchestrator::render_streaming_frame` publishes the streaming instance contract, checks readiness, and then runs `_run_cull_sort_pipeline_frame`, which enters `RenderPipelineStages::execute_frame_entry`. If streaming was requested but is not ready, or the orchestrator rejects the frame, the frame is skipped with a typed streaming-not-ready route. It never falls through to the resident route.
   - **Resident, explicit policy**: if streaming was not requested at all, the renderer calls `_render_resident_frame`, which runs the same resident attempt but discards its result. If that attempt fails, the frame is not rendered, but no typed skip route is published: there is no route decision, no `publish_route_skip_stage_metrics` call, and `route_uid` stays at the frame-start `COMMON.UNSET.ROUTE`. Only a failed contract publish records a reason, through the instance-backend diagnostics.
3. `RenderPipelineStages` runs the same stage sequence on both routes: cull (`execute_cull_stage`), sort (`execute_sort_stage`), then raster/composite (`render_sorted_splats_with_context`). The resident route drives it per instance pass from `RenderInstancingOrchestrator::render_instanced`. The streaming route drives it once from `execute_frame_entry`.
4. Output and diagnostics are finalized.

## Backend (resident)

There is one route, and no project setting chooses it. `GaussianSplatRenderer::render_scene_instance` builds the frame's plan with
`build_frame_backend_plan`; worlds and `GaussianSplatNode3D` both publish a resident hint. If the backend is not feasible, the
frame is skipped with a typed reason and nothing else is tried in the same frame (`single_route_per_frame`). The code of the
older chunk-streaming route is still in the tree, but nothing starts it; it goes in a later change.

Related sources:

- [../../modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp](../../modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp) (`build_frame_backend_plan`)
- [../../modules/gaussian_splatting/renderer/render_streaming_orchestrator.cpp](../../modules/gaussian_splatting/renderer/render_streaming_orchestrator.cpp)

## Stage Contracts

### Cull Stage

- Inputs: view transform/projection + viewport + frame/provider context
- Output: visible count and visible-domain information
- Contract owner: `RenderPipelineStages::CullStage`

### Sort Stage

- Inputs: world-to-camera transform + cull outputs
- Output: sorted indices and output-domain metadata
- Contract owner: `RenderPipelineStages::SortStage`

### Raster and Composite

- `RenderPipelineStages::render_sorted_splats_with_context` prepares raster/composite inputs
- `TileRenderer` performs tile pipeline and resolve passes
- Output compositor handles final target/viewport handoff

## Composite Binding Contract (GPU-001, Option B: pre-tonemap/pre-upscale)

Where the splat composite lands in the engine frame is a **contract**, decided
by the maintainer on 2026-08-16 (Phase-2 decision memo, Option B; refs #921).

**Ordering.** On the forward-clustered renderer, single view, non-probe, the
engine runs the Gaussian render+composite *inside* `_render_scene`, at the
pre-upscale seam: after the MSAA resolve and the SSIL framebuffer copy, before
the FSR2/MetalFX-temporal/TAA block and before
`_render_buffers_post_process_and_tonemap` (see the "Gaussian Splats
Pre-Upscale" block in
[`render_forward_clustered.cpp`](../../servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp),
`RenderForwardClustered::_render_scene`). This places the write before *every*
consumer of the internal color texture — FSR2 reads it as `params.color`,
TAA processes it, tonemap consumes it last — which is what fixes
GS-AUDIT-GPU-001 (the legacy post-scene hook wrote the internal texture after
those consumers, so splats were absent on every scaled/temporal viewport at the
shipped default `composite/depth_test=true`).

**Transparent objects (#1859).** The block above runs after Godot's transparent pass, so on
its own it paints splats over every transparent object in front of them. When a view has a
transparent object that is not wholly behind its splats,
`RenderForwardClustered::_render_transparents_around_gaussian_splats` takes the place of the
transparent pass. It keeps the order of Godot's list and cuts it in three:

1. Objects behind the splats, then the objects that are neither behind nor in front, are drawn as
   always. `gs_transparent_order::SplatBounds` decides that from world-space bounds, grown by how far
   wind and effectors can move a splat (`gaussian_get_drawn_world_aabb`): one box is behind another if a plane separates them and the camera is on the side of the other. Bounds that
   say nothing (smoke around a statue, water with a tree in it) count as neither.
2. The splats are composited into a layer of their own, and the layer is blended over the scene.
   With MSAA it is blended into every sample, so the samples of a mesh edge keep their colors.
3. The objects that are neither are drawn once more through a depth buffer of their own
   (`GsSplatSceneDepthPass`). It passes a fragment only where the splats cover at least half of the
   pixel and the fragment is in front of their depth. That depth is where the front-to-back
   coverage reaches one half (the alpha of the raster's normal texture): a faint splat floating in
   front does not count, nor do splats far behind a nearly solid surface.
4. The objects in front of the splats are drawn as always.

What follows from that:

- An object behind or in front is exact at any coverage. One that is neither is an approximation
  where the splats are half transparent; the
  [accepted contract](adr-reference-quality-contract.md#transparency-ordering-with-godot-transparents)
  lists the errors.
- An object with `depth_test_disabled` or an inverted depth test counts as in front. One with a
  stencil or without a depth test in the middle of the list is drawn before the splats only.
- `hint_screen_texture` and `hint_depth_texture` see the splats in materials of objects that are not
  behind them. The normal-roughness texture does not have them.
- SSIL never sees the splats. It reads a copy of the last picture, and that copy is made before the
  splats in either order. When the splats come between the transparent objects, the objects wholly in
  front of the splats and the result of compositor effects at `POST_TRANSPARENT` are missing in it.
- Compositor effects at `POST_TRANSPARENT` run before the splats when every transparent object is behind
  them (or there is none), and after them otherwise. So the result of such an effect can change when a
  pane of glass comes into view. SSR runs before all transparent objects and is not affected.
- The scene depth buffer never contains splats, so TAA, FSR2 and depth of field see what they see
  without a transparent object.
- The composite and the clip of the splats use the opaque depth, also if a transparent object
  writes depth.
- Without a composite (all splat objects hidden, nothing loaded) the transparent objects are drawn
  as always, and nothing is blended.
- An object whose mesh is moved outside its bounds by a shader can be taken for behind or in front;
  `custom_aabb` corrects that.

The splats are rastered into a part of a larger grid when the view is smaller than the one before it (#1873).
The depth pass reads only that part: `drawn_width` and `drawn_height` of `GsSplatSceneDepthPush`.

If the per-pixel sorting cannot run, the splats are drawn over the objects around them, as before #1859, and
`get_render_stats()` says so: `transparent_order_fallbacks_total`, `transparent_order_fallbacks_by_reason` and
`transparent_order_last_fallback_reason`. That is also so, from the same picture on, if one of the textures for the
sorting cannot be created (`texture_not_created`): the view keeps none of them and tries again after a minute, or when
its buffers are made anew. `transparent_order_texture_failures_total` counts the tries.

The textures take 20 bytes per pixel of the view without MSAA, and more if a material reads the screen or a transparent object
writes depth. A view makes them for the first object that needs them and keeps them until its buffers are made anew, for example
at another size, or until the memory budget needs the room. The shaders and pipelines are made before, in the first two
pictures with splats.

The textures belong to the memory budget of the splats (`rendering/gaussian_splatting/hlod/route_vram_budget_mb`): they are
the source `transparent_order` in `hlod_route_live_bytes_by_source` and a term of the frame class. The world, the views and
the objects come first. If the textures do not fit beside a streamed world, a smaller pool is built beside the drawing one,
and the old order stays until its bytes are free (`route_budget_waits`). If no smaller pool makes the room, or both pools do
not fit for a moment, the old order stays (`route_budget_refused`) and the view asks again after a minute, or when its size,
the budget or the world changes. The reserve stays for a minute after the last transparent object that needed it, so that
an object that comes and goes does not rebuild the pool. When a world, a view or an object is refused for memory, the
textures are freed first.

`transparent_order_sorted_views_total`,
`transparent_order_between_views_total` and `transparent_order_between_objects_last` count the views that were
sorted and the surfaces drawn twice. All of them are for the whole process, not for one renderer. Forward Mobile
does not count: it never asks. The GPU times are `splat_depth` and `transparent_order` in `gpu_pass_timing`
([timing reference](../timing_metrics_reference.md#gpu-timing-completeness-bv-04b)).

Multiview, reflection probes and Forward Mobile composite after the scene (below) and still
paint splats over transparent objects.

**Target.** In the pre-upscale phase the composite destination is pinned to the
internal scene color buffer; the historical present-target redirect and the
present-framebuffer graphics blend are disabled for this phase
(`OutputCompositor::integrate_final_output`, `pre_upscale_phase` in
[`output_compositor.cpp`](../../modules/gaussian_splatting/interfaces/output_compositor.cpp)).
Depth compare runs at internal resolution on both sides, so no rescaled depth
sampling is needed.

**Source encoding.** The splat raster output is treated as premultiplied,
display-referred, sRGB-encoded LDR — the raster target format is coerced to
RGBA8 UNORM by `_resolve_compute_friendly_raster_format`
([`render_pipeline_stages.cpp`](../../modules/gaussian_splatting/renderer/render_pipeline_stages.cpp)).
Ground truth for that definition is the shipped legacy composite: it wrote the
raster bytes *unconverted* into the presented target (whose content is
sRGB-encoded). The binning and raster shaders decode only to add light and
always write encoded colors
([#1861](https://github.com/klausi3D/godotGS/issues/1861)), so the
definition holds uniformly for every asset source (PLY
SH-DC and SPZ direct color alike) — whatever appearance a source had under the
legacy present-target composite is exactly the appearance the decode preserves.
The pre-upscale destination is the *linear* pre-tonemap scene buffer, so the
compute blit decodes the source sRGB→linear on straight (un-premultiplied)
color before blending (`source_decode_srgb` in
[`viewport_blit.glsl`](../../modules/gaussian_splatting/shaders/viewport_blit.glsl)
and its host mirror `ViewportBlitPushConstant`). Splats therefore pass through
the same tonemap/exposure as meshes. If the compute composite cannot run, the
graphics fallback composites *without* the decode and reports
`source_decode_honored=false`, which the compositor surfaces as a degraded copy
(never a clean success).

**Destination alpha.** The two phases have *different* destination-alpha
contracts, and the compute blit is told which one applies via
`destination_has_alpha` (`viewport_blit.glsl` and its host mirror). The legacy
destination is Godot's post-tonemap framebuffer, whose alpha channel is
undefined — sky, meshes and background are all opaque content — so that phase
writes a fully opaque result, as it always has. The pre-upscale destination is
the internal scene buffer, whose alpha *is* meaningful: a `transparent_bg`
viewport clears it to 0 and the tonemapper passes sampled alpha through
unchanged, so that phase blends alpha with straight source-over
(`out.a = src.a + dst.a * (1 - src.a)`), matching the premultiplied source-over
already applied to colour. Forcing 1.0 on the pre-upscale destination flattens
splat coverage: every splat-touched texel becomes fully opaque, the silhouette
turns hard-edged, and the premultiplied fringe reads dark because the consumer
un-premultiplies by 1.0 instead of by the real coverage (#928). This is
invisible to opaque-viewport oracles, so it is covered by a dedicated GPU case
rather than by the six-config visual matrix.

**Scoping (documented fallbacks).**

- **Multiview/XR is excluded from this contract**: the compute blit's
  `sampler2D`/`image2D` bindings cannot address the multiview 2D-array internal
  color (`_copy_final_output_compute`'s scratch-fill exclusion in
  `output_compositor.cpp`), so `view_count > 1` keeps the legacy post-scene
  hook. Since #1160 (step 1) `GaussianSplatRenderer::render_scene_instance()`
  refuses such a frame before any GPU work: one `WARN_PRINT_ONCE` naming the
  view count, route `COMMON.SKIP.MULTIVIEW_UNSUPPORTED` (stage metrics
  `skip_cause_stage = "view_count"`), no splats, meshes unaffected. Per-eye
  rendering is #1160 step 2.
- **Forward mobile** has no pre-upscale hook yet; it keeps the legacy
  post-scene path (mobile-parity delta tracked as follow-up work on #921). It draws opaque
  objects, sky and transparent objects in one render pass, so the order of #1859 would need
  that pass to be split.
- **Reflection probes** never run post-process and keep the legacy path.
- The legacy hook in `RendererSceneRenderRD::render_scene` is gated on
  `render_data.gaussian_composite_pre_upscale` so the two phases can never
  double-composite.

**What splats supply to the temporal stages.** `render_forward_clustered.cpp`
feeds FSR2 four inputs — colour, depth, velocity, reactive mask — and TAA three.
Splats supply **colour only**.

- **Jitter — supplied since #929.** The projection uploaded to the splat pipeline
  is built by `GaussianSplatRenderer::build_render_projection()`, which applies
  `flip_y` *and* the engine's `scene_data->taa_jitter`.
  The jitter term is the engine's exactly — the same left-multiplied translation
  `RenderSceneDataRD::get_cam_projection()` gives ordinary geometry, for every
  projection type, because it depends only on the matrix's w row. Since #1159
  the *flip* is the engine's too: `GaussianSplatRenderer::apply_flip_y()` builds
  `correction * projection` with `set_depth_correction(flip_y, false, false)`,
  negating the whole clip-Y row, for the render, cull and shadow projections
  alike. (Before #1159 GS negated only `columns[1][1]`, which coincides for a
  symmetric perspective but displaced splats against meshes and mirrored the
  cull frustum for an off-axis frustum offset or a shifted orthographic matrix.)
  Before #929 it applied the flip only, so FSR2 — which un-jitters its input by
  exactly that vector — reconstructed the splat layer displaced by +jitter every
  frame and it visibly swam against the meshes beside it. The value must come
  from `scene_data` verbatim: the composite depth test compares GS depth against
  the engine's (jittered) scene depth, so a rescaled or negated jitter would
  misregister silhouettes rather than fix them. It is self-gating — `taa_jitter`
  is exactly `(0,0)` unless a temporal stage is active — and the reuse key in
  `OutputCompositor::can_reuse_cached_render()` carries the GPU projection so a
  static camera cannot re-composite one frozen jitter phase forever.

  **Consequence for the static-camera render cache, stated because it is not
  free everywhere.** Under any temporal stage the Halton phase changes the GPU
  projection every frame, so the reuse key changes every frame and the raster
  re-runs: **static-camera render reuse is unavailable while TAA or FSR2 is on.**
  At shipped defaults this costs nothing, because `per_splat_depth_clip`
  defaults `true` and `RasterStage::try_reuse_cached_render()` already refuses
  reuse outright for non-painterly frames with a valid scene depth
  (`render_pipeline_stages.cpp`) — measured, every capture in the #929 evidence
  reported `raster_path = "other"`, never `cached`. It costs something only in
  the configuration that turns the relief valve off, and that cost is measured:
  on a 31,208-splat real scan at 960×540 with a static camera
  (`optimize=speed_trace`, RTX 3090, vsync off, 240 timed frames per config, six
  samples per side on an otherwise-idle machine), `per_splat_depth_clip = false`
  under FSR2 @1.0 goes from **0.905 ms/frame mean with `cached` sampled 30/30**
  (range 0.759–1.176; a sub-millisecond path, so noisy) to **2.772 ms/frame with
  `cached` 0/30** (range 2.735–2.881) — **+1.87 ms**.
  The cached figure is not a baseline to regret: it was the raster never re-running
  while the Halton phase advanced, i.e. one frozen jitter phase re-composited every
  frame. And it is not a new cost — the same scene at shipped defaults measures
  2.758 ms (before) and 2.760 ms (after), within 0.5% of the figure above, so that
  configuration now simply performs as the default already does. With no temporal
  stage both binaries stay `cached` 30/30 and their frame times are
  indistinguishable.
  Painterly frames never bake the clip and keep reuse, so they are unaffected
  either way. The alternative — leaving the jitter out of the key — is not a
  cheaper cache, it is a wrong image: the same frozen jitter phase re-composited
  every frame, which is the defect #929 fixed.
- **The reactive mask IS already fed — implicitly, and nobody wrote it down until
  #1025 measured the moving-camera case.** An earlier revision of this bullet said
  splats publish "no FSR2 reactive-mask contribution". **That was false**, and it is
  the single most load-bearing thing on this seam. Godot has no dedicated reactive
  texture: `params.reactive` is an *alpha-swizzled view of the internal colour
  buffer* (set in the FSR2 block of `RenderForwardClustered::_render_scene` from
  `RenderSceneBuffersRD::get_internal_texture_reactive()`, which sets all four
  swizzles to `TEXTURE_SWIZZLE_A`). On the upscaling path the engine zeroes that alpha
  everywhere it draws, reserving the channel for coverage. The Gaussian composite
  then writes splat coverage into exactly that channel —
  the `result_color.a` source-over write in `shaders/viewport_blit.glsl`, gated on
  `params.destination_has_alpha`, which `OutputCompositor::integrate_final_output()`
  sets from `pre_upscale_phase` and `OutputCompositor::_copy_final_output_compute()`
  uploads — i.e. true on precisely the path FSR2 reads. (The painterly composite,
  which did the same, was deleted with the screen-space painterly pass in #1611.)
  FSR2 clamps it to 0.9, so
  a fully covered splat texel gets roughly a tenth of the normal history
  accumulation.

  **Consequence, and the warning:** this is why splats measure **zero** ghosting
  under FSR2, and it very likely explains the residual static-camera displacement
  the jitter fix left behind — FSR2 is deliberately not accumulating those pixels.
  **Anyone changing that destination alpha changes FSR2 behaviour silently**, with
  no test naming the coupling. #989 (`transparent_bg` under TAA/FSR2) touches
  exactly this channel. Treat the alpha as a temporal-stage input, not just a
  compositing detail.

- **Residual risk (named, not covered by the six-config oracle).** Splats publish
  no motion vectors and no depth write-back (`viewport_blit.glsl` writes colour and
  coverage-alpha only; the depth of #1859 is in a buffer of its own). Measured on a real scan with a moving camera (#1025):
  **under FSR2 this costs nothing** — 0.000 frames of staleness at scale 1.0 on
  both a 15°/s and a 56°/s pan, because FSR2 detects the `(-1,-1)` velocity
  sentinel and derives a camera motion vector from depth, and because the reactive
  coupling above suppresses history anyway. **Under TAA it costs ≈1.5 px of trail**
  (0.27–0.87 frames stale, 6–26× an in-frame control), because
  `temporal_antialiasing()` in `taa_resolve.glsl` reprojects with `velocity == 0`
  and the variance clip in `clip_history_3x3()` *widens* when velocity reads zero
  (`box_size` grows as `length(velocity_closest)` falls to 0). The trail does not grow with camera
  speed, because the clip box is computed from the current frame. Disclosed under
  §8.1 of the release acceptance bar and tracked as #1025.

  Note that `raster_output.depth` is the tile rasterizer's *GS-internal* depth
  texture (`render_pipeline_stages.cpp` → `get_painterly_depth_texture()`); it is
  what the composite tests against the scene depth and is **not** written back into
  `rb->get_depth_texture()`, so FSR2 never sees it. Writing it back cannot be done
  with one more `imageStore`: with MSAA off, `RB_TEX_DEPTH` is created with
  `SAMPLING | DEPTH_STENCIL_ATTACHMENT` and **no `STORAGE` bit**
  (`render_scene_buffers_rd.cpp`, `get_depth_usage_bits()` — only the resolve
  target may be storage). It needs a separate depth-only raster pass.

The ordering, phase gating, and encoding mirror are guarded by
[`tests/ci/check_gs_pre_upscale_hook.py`](../../tests/ci/check_gs_pre_upscale_hook.py)
in the `--guard-only` lane.

## Fallback and Failure Semantics

When prerequisites are missing (device, buffers, or readiness invariants), the renderer records explicit readiness state and avoids publishing invalid stage results.

Relevant code:

- [../../modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp](../../modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp)
- [../../modules/gaussian_splatting/renderer/render_pipeline_stages.cpp](../../modules/gaussian_splatting/renderer/render_pipeline_stages.cpp)
- [../../modules/gaussian_splatting/renderer/render_diagnostics_orchestrator.cpp](../../modules/gaussian_splatting/renderer/render_diagnostics_orchestrator.cpp)

## Related Docs

- [Architecture overview](overview.md)
- [Lighting details](lighting-system.md)
- [Memory and residency design](../../modules/gaussian_splatting/MEMORY_SUBSYSTEM.md)

## Raster publication result

Compute and fragment raster stages report successful command recording or failed
recording explicitly. The executor treats an empty scene as a separate clear-only
result. Recording does not certify GPU completion. Missing resources, wrong
device generation or list creation failure reject the frame before resolve and
publication. The previous output texture cannot become a new valid frame.
Path counters increment only for recorded raster work. CPU dispatch timing
includes failed attempts; GPU timestamps describe recorded work only.
