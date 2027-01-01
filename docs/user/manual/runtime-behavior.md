# User Manual: Runtime Behavior

This page explains what artists usually observe while navigating a splat scene, and which controls are safest to touch first.

## What You Should Expect Visually

- The first view can take longer while the renderer prepares GPU resources.
- As you move, a world with hierarchical level of detail (HLOD) switches between coarse groups and finer splats. The switch can be visible. In a paged world, detail can arrive as more pages load.
- A world and individual objects can appear together. If the world vanishes when a splat object comes into view, check the world node's configuration warning and [how a world gets onto the HLOD route](../../features/large-worlds.md#how-a-world-gets-onto-the-hlod-route).
- Transparent splat content can shift slightly as sort order updates.
- In Forward+, glass, water and particles in front of splats blend over them, and splats blend over those behind them. An object that reaches around soft splats is only approximately right ([limits](../../development/known-public-alpha-limitations.md#rendering)).

## The Performance Overlay

The sample project's main scene and scenes made from the project template include a
`GaussianSplatPerformanceOverlay` node. It shows frame timing, GPU pass times,
visibility, device memory and the splat node or world selected in **Target Path**.
Press F3 to hide it. In the Inspector, use **Hide Key** to change the shortcut
and **Sections** to choose what to display.

In **GPU PASSES**, `n/a` means a timing is unavailable. A measured zero is valid.
Each row shows the latest valid sample for that pass, so rows can come from
different frames. Use **Pass total (same-frame timestamps)** for the combined
time of one frame. **Frame total age** tells you how many frames behind it is.

<figure markdown="1">
![The performance overlay over a captured scene of a white bicycle leaning on a park bench. Left column: FRAME (FPS 25.2), CAMERA, GPU PASSES (overlap sort 22.556 ms, rasterize 8.798 ms, pass total 36.340 ms) and HOST STAGES. Right column: VISIBILITY, DEVICE VRAM (6909.6 MB), LOD, STREAMING, NODE (total splats 6.08M) and MANAGER. The footer reads F3: hide.](../../assets/images/screenshots/runtime-overlay-bicycle.webp){ .gs-shot width="1280" height="720" loading="lazy" }
<figcaption markdown="span">The overlay at runtime, cropped from a 1920×1080 frame: the Mip-NeRF 360 "bicycle" scene, 6.08M splats, on an RTX 3090 (godotGS built from [PR #1226](https://github.com/klausi3D/godotGS/pull/1226)). Most of the 36 ms GPU time goes to the overlap sort. Known bug: the VISIBILITY section's "Total splats (source): 0" line is wrong on this route; the NODE section shows the real count ([#1215](https://github.com/klausi3D/godotGS/issues/1215)). Scan: Barron et al., [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/), trained with gsplat by the godotGS project. Not the default settings: black background, scene lighting off, tile cap 65,536, Custom quality. See [Image credits](../../reference/index.md#image-credits).</figcaption>
</figure>

## Common Confusion Points

- **Different colours across scenes.** Compare lighting and exposure first.
- **Missing objects or distant detail.** Check Max Render Distance and the splat budget. Look for configuration warnings before raising the budget.
- **The picture stops when an object appears or disappears.** In a scene with many different splat objects, showing or hiding one can take more than a second ([details](../../development/known-public-alpha-limitations.md#gaussiansplatnode3d)).
- **Stutter at scene start.** Repeat the same camera movement to distinguish warmup from a recurring slow frame.
- **Different images in the editor and play mode.** Check camera and post-processing settings in both views.

## Which Setting Knobs Are Safe to Tweak First

1. On a `GaussianSplatNode3D`, start with the Balanced preset. On a `GaussianSplatWorld3D`, check the HLOD pixel threshold (`quality/hlod_tau_px`).
2. Check Max Render Distance. Zero disables this limit.
3. Adjust the splat budget and repeat the same view. For manual control on an object, choose Custom. A shared renderer can hide the count control.

Quick references:
- [Performance presets](performance-presets.md)
- [Workflow details](../index.md#workflow-details)

## When to Use Troubleshooting Docs

Use troubleshooting pages when behavior is persistent, not a one-time warmup:

- repeated heavy flicker or mis-ordered transparency
- splats consistently fail to appear
- shader/pipeline errors, or runtime starts with no visible result

Start here:
- [Recurring issues](../../troubleshooting/recurring-issues.md)

## Deeper Architecture (Engineers)

For internals and stage-level details:
- [Render pipeline architecture](../../architecture/render-pipeline.md)
- [Architecture overview](../../architecture/overview.md)
