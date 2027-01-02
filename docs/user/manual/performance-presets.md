# Performance Presets

Select a `GaussianSplatNode3D` and open **Quality → Preset** in the Inspector.
Start with **Balanced**. Compare the same camera movement and lighting before
and after each change. Look at nearby detail, distant edges and frame time.

## Available Presets

These are the values the node requests before project limits apply.

| Preset | Max Splat Count | LOD Bias | When to try it |
| --- | ---: | ---: | --- |
| Performance | 200,000 | 2.0 | Frame time is too high. |
| Balanced | 4,000,000 | 1.0 | First comparison. |
| Quality | 4,000,000 | 0.75 | Fine detail is missing and there is GPU headroom. |
| Custom | Current value | Current value | Tune one control at a time. |

The count is a limit that all splat objects in a view share. By default the renderer
keeps full object detail. It tries the largest objects on screen first and skips
each object that does not fit in full. Each skipped node shows a warning in the
scene tree with the numbers and the node that sets the limit. The Output panel
names each skipped node once. The preset does not set
**Max Render Distance** or guarantee a particular frame rate or memory use.

## Automatic object detail

If splat objects exceed the shared splat limit, try enabling
`rendering/gaussian_splatting/lod/automatic_object_detail` in Project Settings.
This option is off by default and requires LOD on the renderer.

When packing the atlas, the renderer can merge nearby splats into a coarser
representation of the entire object. Each registered instance sharing that atlas
counts toward the limit, including copies outside the camera view. All cameras
and shadows use the same level for each asset, so moving the camera closer
will not restore fine detail. The renderer reserves enough splats for the
world's coarsest complete view. It still skips an object if no complete level
fits or if memory or tile overlap records run short.

The setting reaches every object, also imports with the default preset Ultra and
data from `set_splat_data()`. To keep one object at its original resolution,
turn off **Enable LOD** in its import settings. 2D splats are never merged.
Reducing the number of copies or raising the shared limit can restore detail.
Repacking takes CPU time and can delay a frame, also each time a script changes
the splats of an object. The source asset on disk and in the editor stays intact.

In render stats, compare `hlod_instance_source_row_splats` with
`hlod_instance_packed_row_splats`. Both count copies. The divisor
`hlod_instance_detail_divisor` is the same for all objects: the smallest power
of two that fits, from 2 up to 65,536. Objects look soft from about 8 on and
lose their shape at much higher values, so check it. An object scanned together
with wide surroundings in one file loses most of its detail already at 2. It is a target:
a spatial merge may produce fewer splats. `hlod_instance_reduced_rows`
counts affected copies. `hlod_instance_unmerged_chunks` counts chunks that
could not be reduced, for example when their labels cannot be combined.
Check the image and the refusal counters separately.

## Adding, hiding and showing objects

Hiding a splat object, showing it again, taking it out of the tree, moving it beyond
**Max Render Distance** or switching its shadow does not pack any splats again.
The splats of a hidden object stay in video memory, so that it can return at
once. They go when hidden objects take more than an eighth of the memory limit,
when a view or a new object lacks memory, or when a streamed world is built anew
for a new object. In a scene without a splat world, hiding the last visible splat object frees all
splats at once.

A new or edited asset packs only its own splats. The frame it appears in takes
longer with the splats of that asset, not with those of the other objects. The
other splats are copied on the graphics card. For a few frames this needs video
memory for a second copy of all packed splats. If the memory limit has no room
for it, all objects are packed again, and that delays the frame much more. The
same happens when `hlod_instance_detail_divisor` changes. In render stats, see
`hlod_instance_unused_assets`, `hlod_instance_unused_records`,
`hlod_instance_region_keeps` and `hlod_instance_region_extensions`. `hlod_instance_assets` and
`hlod_instance_region_records` count all that is packed, hidden objects included.

## When to Use Custom

Select **Custom** before editing **LOD Bias** or **Max Splat Count**. The other
presets reapply their own values. The Inspector also hides both controls when
the node shares a renderer with other splat content. There is no independent
budget for each object on a shared renderer.

If the count changes after you set it, check `rendering/gaussian_splatting/quality/tier_preset`
in [Project Settings](../../reference/project-settings.md). With
`tier_apply_streaming_budgets` enabled, a project tier can lower the count
and write the lower value back to the node. Check the Output panel for a
tier warning.

## Tuning a world

A `GaussianSplatWorld3D` has its own **Quality** controls. For a world with
hierarchical level of detail (HLOD), start with `quality/hlod_tau_px`. Zero
uses the project threshold. The renderer multiplies the threshold by LOD Bias.
A larger threshold allows coarser detail. A smaller one asks for finer detail,
subject to the available budget.

If a lower splat budget cannot fit even the coarsest complete view of a world,
the renderer can refuse the change and keep the previous limit.
See [Large Worlds](../../features/large-worlds.md) for how detail and memory
limits interact.

## When VRAM Is the Limit

The project setting `rendering/gaussian_splatting/compression/per_chunk_quantization`
can reduce the size of splat records at the cost of extra GPU work. Measure
device memory and frame time together. Read [Per-chunk quantization](../../performance/gs_quantization_tradeoff.md)
before enabling it.

## Validate Changes

- [Runtime behavior and performance overlay](runtime-behavior.md)
- [Build / Test / CI Command Reference](../../reference/build-test-ci.md)
