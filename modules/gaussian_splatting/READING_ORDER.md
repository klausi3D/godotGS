# Recommended Reading Order

Related docs: [ARCHITECTURE](ARCHITECTURE.md), [ABBREVIATIONS](ABBREVIATIONS.md), [README](README.md)

For new contributors to understand the Gaussian Splatting module.

> **Map, not checklist.** Several entries are 3,000–5,000-line sources. For a task,
> open only the entries it touches. In large files, search for the symbol and read
> the surrounding range rather than the whole file.

## Level 1: Core Concepts (Start Here)
1. `README.md` - Overview and runtime data flow
2. `core/gaussian_data.h` - Data structures (Gaussian, PackedGaussian)
3. `nodes/gaussian_splat_node_3d.h` - Main node API

## Level 2: Rendering Pipeline
4. `renderer/gaussian_splat_renderer.h` - Renderer interface (implements `IRenderer`)
5. `renderer/render_pipeline_stages.cpp` - Cull -> Sort -> Raster -> Composite
6. `renderer/tile_renderer.cpp` - Tile-based rasterization
7. `renderer/tile_render_resources.h` - Owns the graphics raster pipeline (pre-created at module init, PR #345)
8. `interfaces/output_compositor.cpp` - Scratch-copy composite path. Read the comments around `copy_to_render_target` and the `u_destination_scratch` binding before touching the compute path - the workgroup R/W hazard that motivated this design (#256, fixed by #332) will silently recur if the destination is sampled in-place.
9. `shaders/viewport_blit.glsl` - Companion shader; note `u_destination_image` is `writeonly` and reads go through `u_destination_scratch` (binding 4).

## Level 3: Streaming System
10. `renderer/hlod_node_streamer.h` - Loads the nodes of a streamed world on demand
11. `lod/hlod_node_residency.h` - Which nodes stay in memory
12. `io/gaussian_splat_world_paged.h` - The paged package the nodes are read from
13. `MEMORY_SUBSYSTEM.md` - Memory owners and budget flow

## Level 4: GPU Sorting
14. `renderer/gpu_sorter.h` - Sorter interface
15. `renderer/gpu_sorting_constants.h` - Algorithm thresholds
16. `renderer/gpu_sorter.cpp` - Bitonic, Radix, OneSweep implementations

## Level 5: Shader Compilation and Diagnostics
17. `renderer/shader_compilation_helper.cpp` - Entry point for compiling module shaders
18. `renderer/spirv_disk_cache.h` - Persistent SPIR-V cache; read the comments on `try_load`/`store` taking `RenderingDevice` to understand the per-device-dir invariant (PR #343)
19. `logger/startup_trace.h` - `GS_STARTUP_SCOPE(name)` instrumentation; read this before adding new init-time work, so the new phase shows up in `[StartupTrace]` lines (PR #342)

## Level 6: Advanced Topics
20. `interfaces/` - Dependency-inverted interfaces (see `renderer_interfaces.h` for `IRenderer`, `output_compositor_interfaces.h` for the compositor contract)
21. `lod/` - Level-of-detail management
22. `painterly/` - `PainterlyMaterial` resource (per-splat stylisation data; the screen-space painterly pass is deleted and painterly is refused, OD-4a)
23. [`docs/architecture/renderer-lifetime-ownership.md`](../../docs/architecture/renderer-lifetime-ownership.md) - Per-owner GPU resource lifetime contract (create/destroy/idempotency/threading) at file:line precision. Read before changing any teardown path (work package #352).

If you are investigating refactor outcomes, scan `render_*_orchestrator.*` (T9) after Level 2 to see where long-method responsibilities were split.
