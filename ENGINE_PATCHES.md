# Engine Patches — GodotGS Fork Delta

This document lists every modification made to the Godot Engine source tree
at repository root by the GodotGS project. These changes are required for the
Gaussian Splatting module to integrate with Godot's rendering pipeline.

The upstream engine is no longer nested under `godot-source/`. In this fork,
engine files live at repository root and `modules/gaussian_splatting/` is the
authoritative in-tree module path.

**Base version:** Godot 4.5.0-rc @ `2dd26a027a99` (see `GODOT_VERSION`)
**Patch file:** `engine_modifications.patch` (2,348 lines, 38 files, +1,267 / −194)

---

## Summary

| Category | Files | Purpose |
|---|---|---|
| Rendering pipeline plumbing | 17 | Register `INSTANCE_GAUSSIAN_SPLAT` as a first-class instance type |
| New engine files | 3 | Storage class + tests (don't exist upstream) |
| Alpha blending pipeline | 3 | Compositing splat output onto the framebuffer |
| Backend stubs (GLES3/Dummy) | 4 | Interface compliance for backends that don't support splats |
| Editor integration | 2 | Drag-and-drop `.ply` → Gaussian Splat node |
| GPU resource management | 2 | Buffer validity checking and device instance tracking |
| Build/tooling | 3 | GLSL sanitization, Vulkan include path, test registration |
| Engine core / minor | 4 | Validation layer setter, CLI flag, minor refactors |

---

## Tier 1 — Rendering Pipeline (Critical)

These register Gaussian Splats as a new rendering instance type, the same pattern
Godot uses for meshes, particles, and fog volumes. **Without these, the module
cannot function.**

### `servers/rendering_server.h` (+9 / −1)
Added `INSTANCE_GAUSSIAN_SPLAT` to the `InstanceType` enum between
`INSTANCE_FOG_VOLUME` and `INSTANCE_MAX`.

### `servers/rendering/renderer_scene_cull.h` (+70 / −~20)
- Added `InstanceGaussianSplatData` struct
- Added `HiddenVisibilityIndexingPolicy` enum
- Added `allow_hidden_visibility_indexing` flag on instances
- Added `PagedArray<RID> gaussian_splats` to scene cull data
- Added `allows_hidden_visibility_indexing()` / `should_skip_visibility_indexing()`

### `servers/rendering/renderer_scene_cull.cpp` (+224 / −~40)
Implementation of the above — instance creation, culling logic, visibility
indexing for gaussian splat instances.

One-route PR-5b (#1599), +12 lines inside the existing
`#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED` block of `_render_scene()` that
precedes the shadow-map setup: the directional cascades the cull has just formed
(`_light_instance_setup_directional_shadow`: projection, transform and texel size
of each `cull.shadows[i].cascades[j]`, keyed by the light's scene instance and
cascade index) are handed to `GaussianSplatStorage::gaussian_prepare_light_views()`
before any shadow pass runs. Each HLOD world commits its light-view world cuts
from exactly the frusta the passes use in this frame (no frame lag). Godot's
cascade math is reused, not copied; nothing upstream changes when the module is
disabled.

### `servers/rendering/renderer_scene_render.h` (+2 / −1)
Added `const PagedArray<RID> &p_gaussian_splats` parameter to the virtual
`render_scene()` signature.

### `servers/rendering/renderer_rd/renderer_scene_render_rd.h` (+14 / −~5)
Added `render_gaussian_splats_forward()` and `commit_gaussian_splats()` method
declarations.

### `servers/rendering/renderer_rd/renderer_scene_render_rd.cpp` (+128 / −~10)
Implementation of gaussian splat forward rendering and commit logic within the
RD (RenderingDevice) renderer. The post-`_render_scene` composite hook is the
**legacy phase**: since the GPU-001 Option B fix (refs #921) it is gated on
`!render_data.gaussian_composite_pre_upscale` and only serves renderers without
the pre-upscale seam (forward mobile), multiview, and reflection probes; the
forward-clustered single-view path composites pre-upscale instead (see
`render_forward_clustered.cpp` below).

#1859: `_render_buffers_copy_screen_texture()` has an optional source texture. Materials
in front of the splats read the opaque scene with the splats, which is in no engine
texture. Without the argument the function does what upstream does.

### `servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp` (+253 / −~5)
~200+ lines of Gaussian shadow rendering infrastructure: shadow atlas helpers,
directional/omni/spot shadow dispatch structs. This is the largest single change.
Since #1095 slice 1 (refs #1089) the dispatch is fail-closed: `_gaussian_shadow_submit`
reports whether any renderer wrote splat depth, and the omni-cube finalize re-copies the
shared cubemap into a light's atlas rect only when a splat was written for that light.

Additionally (GPU-001 Option B fix, refs #921): the "Gaussian Splats
Pre-Upscale" block called from `_render_scene` runs the splat render+composite into
the internal scene color buffer at the pre-upscale seam — after MSAA resolve
and the SSIL framebuffer copy, before FSR2/MetalFX-temporal/TAA consume that
buffer and before tonemap. Single-view, non-probe only; sets
`RenderDataRD::gaussian_composite_pre_upscale`. Contract documented in
`docs/architecture/render-pipeline.md` ("Composite Binding Contract"); ordering
guarded by `tests/ci/check_gs_pre_upscale_hook.py`.

Transparent objects over splats (#1859, about +310 lines, all inside
`#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED`): the block is now in the helper
`_composite_gaussian_splats_in_scene()`, and the transparent pass first asks
`_render_transparents_around_gaussian_splats()`, which draws the alpha render list in
ranges (behind the splats, around them, in front of them) with the composite in between.
It returns false, and the engine's own call draws the list as before, when there is no
splat or no transparent object that is not wholly behind the splats. The scene depth
buffer never gets the depth of a splat. The fix has to be here: only the renderer can
draw a part of its alpha list, and a `CompositorEffect` cannot run between two
transparent objects. While no object needs that,
`_prepare_transparents_around_gaussian_splats()` has the shaders and pipelines made, but no
textures. The geometry (`renderer/transparent_order.h`) and the full-screen
passes (`renderer/splat_scene_depth_pass.h`) are in the module.

### `servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.h` (+23)
#1859: the names of five textures, the declarations of the four helpers, the time of the last
texture that could not be created (per view), and the pointer
to the full-screen passes. The textures exist only in a viewport that needed them.

**Mobile parity delta (named, not yet implemented):** the equivalent pre-tonemap
hook in `servers/rendering/renderer_rd/forward_mobile/render_forward_mobile.cpp`
(its post-process pass around the `_render_buffers_post_process_and_tonemap`
call) is NOT part of the fork delta; forward mobile keeps the legacy post-scene
composite path and therefore keeps the pre-fix behavior under scaling. Tracked
as follow-up on #921.

### `servers/rendering/renderer_compositor.h` (+11 / −~3)
Added `virtual RendererRD::GaussianSplatStorage *get_gaussian_storage() = 0` to
the base compositor interface.

### `servers/rendering/renderer_rd/renderer_compositor_rd.h` (+25 / −~5)
Added `gaussian_storage` member, accessor method.

### `servers/rendering/renderer_rd/renderer_compositor_rd.cpp` (+18 / −~5)
Creates `GaussianSplatStorage` in constructor, deletes in destructor, returns
from `get_gaussian_storage()`.

### `servers/rendering/renderer_rd/storage_rd/render_data_rd.h` (+20 / −~5)
Added `const PagedArray<RID> *gaussian_splats` pointer and
`LocalVector<Ref<GaussianSplatRenderer>> gaussian_splat_renderers` to `RenderDataRD`.
Also carries `bool gaussian_composite_pre_upscale` (GPU-001 Option B, refs
#921): set by the forward-clustered pre-upscale hook, consumed by the legacy
hook gate and by the module's `OutputCompositor` phase/target/encoding
selection.

#1859: `gaussian_composite_target`, `gaussian_scene_depth` and
`gaussian_splat_depth_framebuffer`, where the module composites to, which depth it tests
against and where it writes the depth of the splats when they go between transparent
objects; `gaussian_splats_composited`, its answer whether it drew anything;
`gaussian_splat_depth_prepare_format`, for which the module makes its pipeline early;
`gaussian_ssil_copy_made`, whether the copy for SSIL exists already.

### `servers/rendering/renderer_rd/storage_rd/utilities.cpp` (+25 / −~5)
Added `INSTANCE_GAUSSIAN_SPLAT` case to `get_base_type()` and `free()` methods
in the RD utility storage.

### `servers/rendering/rendering_server_globals.h` (+11 / −~3)
Added `static RendererRD::GaussianSplatStorage *gaussian_storage` global pointer.

### `servers/rendering/rendering_server_globals.cpp` (+1)
Initialize the gaussian_storage global.

### `servers/rendering/rendering_server_default.cpp` (+9 / −~3)
Wires `gaussian_storage` into global initialization path.

Also (GS #1077): `RenderingServerDefault::finish()` calls
`RenderingDevice::get_singleton()->make_current()` after the render thread has
stopped. This backports upstream godotengine/godot#123391 (for
godotengine/godot#119000). Under `thread_model=2`, `_assign_mt_ids()` makes the
main device current on the render thread. Without the hand-back,
`DisplayServer` deletes the device on the main thread, and
`RenderingDevice::finalize()` fails its render-thread guard and never runs. The
error is printed on every windowed exit, and the never-destroyed VkDevice can
fault in the driver after exit. Drop this patch when upstream merges an
equivalent.

### `servers/rendering/renderer_viewport.cpp` (+4)
Commented-out debug logging (no functional change, could be removed).

### `servers/rendering/renderer_rd/storage_rd/light_storage.h` (+2)
Added `get_omni_light_count()` and `get_spot_light_count()` public getters
(used by the gaussian shadow dispatch code).

---

## Tier 2 — New Engine Files (Critical)

These files are entirely new — they don't exist in upstream Godot.

### `servers/rendering/renderer_rd/storage_rd/gaussian_splat_storage.h` (+76, new)
RID-based storage class for Gaussian Splat renderer references and AABBs.
Follows the same pattern as `mesh_storage.h`, `particle_storage.h`, etc.

Threading contract ([#1161](https://github.com/klausi3D/godotGS/issues/1161)):
`gaussian_owner` is a thread-safe `RID_Owner<GaussianSplat, true>`, because
slots are allocated on the scene thread and read and freed on the render thread
under `thread_model=2`. A storage-wide `slot_mutex` guards every field read and
write and the free, so a scene-thread setter cannot tear the `Ref` that
`RendererSceneRenderRD::render_scene()` copies. A replaced or freed renderer
`Ref` is dropped after the lock is released. Callers release a slot in the order
`instance_set_base(instance, RID())`, then `gaussian_set_renderer(slot, null)`,
then `RenderingServer::free(slot)`. The free is queued behind the unset and
reaches `gaussian_free()` through `RendererRD::Utilities::free()`. Calling
`gaussian_free()` directly from the scene thread bypasses that ordering.

### `servers/rendering/renderer_rd/storage_rd/gaussian_splat_storage.cpp` (+94, new)
Implementation of the above.

#1859: a slot also has `world_margin`, how far wind and effectors can move a splat out of its
world bounds; `gaussian_get_drawn_world_aabb()` returns the bounds with it. The transparent
pass sorts against that box.

### `tests/servers/rendering/test_renderer_scene_cull.h` (+131, new)
Unit tests for the visibility policy and scene cull additions.

---

## Tier 3 — Alpha Blending Pipeline (Required)

### `servers/rendering/renderer_rd/effects/copy_effects.h` (+23 / −~5)
Added `COPY_TO_FB_PIPELINE_ALPHA` and `COPY_TO_FB_PIPELINE_PREMULT_ALPHA`
pipeline variants. Added `p_enable_blend` / `p_use_premultiplied_alpha` params.

### `servers/rendering/renderer_rd/effects/copy_effects.cpp` (+87 / −~15)
Pipeline creation for alpha and premultiplied-alpha blend modes. Modified
`copy_to_fb_rect()` to support blending for gaussian splat compositing.

### `servers/rendering/renderer_rd/effects/SCsub` (+1)
Added `#thirdparty/vulkan/include` to the include path.

---

## Tier 4 — Backend Stubs (Required for Compilation)

These ensure non-RD backends (GLES3, Dummy) still compile after the interface
changes. The implementations are no-ops.

### `drivers/gles3/rasterizer_gles3.h` (+9 / −~3)
`get_gaussian_storage()` returns `nullptr`.

### `drivers/gles3/rasterizer_scene_gles3.h` (+2 / −1)
Updated `render_scene()` signature (parameter unused).

### `drivers/gles3/rasterizer_scene_gles3.cpp` (+2 / −1)
Updated `render_scene()` signature (parameter unused).

### `servers/rendering/dummy/rasterizer_dummy.h` (+7 / −~3)
`get_gaussian_storage()` returns `nullptr`.

### `servers/rendering/dummy/rasterizer_scene_dummy.h` (+2 / −1)
Updated `render_scene()` signature.

---

## Tier 5 — Editor Integration (Optional)

### `editor/docks/scene_tree_dock.cpp` (+76 / −~5)
Added `_perform_create_gaussian_splats()` — handles drag-and-drop of `.ply`
files into the scene tree, creating a `GaussianSplatNode3D`. Guarded by
`#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED`.

### `editor/docks/scene_tree_dock.h` (+3)
Declaration for the above.

---

## Tier 6 — GPU Resource Management (Helpful)

### `servers/rendering/rendering_device.h` (+21 / −~5)
- Added `buffer_is_valid()` for checking RID validity across all buffer pools
- Added `device_instance_counter` / `device_instance_id` / `get_device_instance_id()`
  for multi-device tracking
- Added `is_local_device_submission_pending()` — a const accessor for the existing
  private `local_device_processing` flag (GS #685). Purely additive and inert for
  upstream: it exposes the one bit that distinguishes a local device in a legal
  recording state from one between `submit()` and `sync()`, where a second
  `submit()`, a synchronous `buffer_get_data()`/`texture_get_data()`, or any
  further command recording is illegal. `gs_device_utils` (module
  `interfaces/sync_policy.h`) reads it to keep that state unobservable; the CI
  guard `tests/ci/check_device_submission_contract.py` fails if the accessor is
  removed.
- Enhanced invalid-free error diagnostics with sampling

### `servers/rendering/rendering_device.cpp` (+45 / −~10)
Implementation of the above.

---

## Tier 7 — Build & Tooling

### `glsl_builders.py` (+21)
Added `_sanitize_glsl_lines()` to strip `#extension GL_KHR_vulkan_glsl` and
`GL_GOOGLE_include_directive` directives from GLSL before feeding them to
Godot's RenderingDevice shader compiler.

### `tests/test_main.cpp` (+3)
Added `#include "tests/servers/rendering/test_renderer_scene_cull.h"`.

---

## Tier 8 — Minor / Quality-of-Life

### `core/config/engine.h` (+11 / −~3) and `core/config/engine.cpp` (+4)
Added `set_validation_layers_enabled(bool)` method (setter complement to the
existing getter).

### `main/main.cpp` (+12 / −~5)
Added `--diagnose-gaussian-rendering` CLI option. Minor refactoring of
process exit handling (named bool for return value).

### `platform/windows/os_windows.cpp` (+5 / −~3)
Minor refactoring: `Main::iteration()` return stored in named `exit_requested`
variable (no functional change).

### `core/io/file_access_pack.h` (+4) and `core/io/file_access_pack.cpp` (+5)
#1632: added the read-only query `PackedData::is_path_encrypted(path)`. Opening an
encrypted PCK entry decrypts the whole file into memory (`FileAccessEncrypted`), and
the V4 paged world reader reopens its package for node reads, so it refuses an
encrypted entry (`v4_encrypted_pack_unsupported`) instead of loading the whole file
on every read. Nothing upstream calls the query; pack loading is unchanged.

### `core/object/worker_thread_pool.cpp` (+11)
#1648 (PR-Q3, design record #1656): `_process_task()` decrements `pump_task_count`
under `task_mutex` when a pump task completes. Upstream only increments it
(godotengine/godot#108697). A process that creates and finishes several threaded
RenderingServers therefore kept counting the finished ones. On a 4-thread pool the
fifth one hit `CRASH_COND` "Reserve trick for worker thread pool failed" in
`_add_task()`, and the process then hung. The five `[RenderThread]` doctest cases
reach this point. Games and the editor create their pump tasks once per process, so
only shutdown sees the change. Drop this patch when upstream fixes the count.

---

## Applying the Patch

These changes now live directly in the fork root. `engine_modifications.patch`
is retained as a maintenance aid for rebases and delta review.

To apply the documented engine-only delta to a fresh Godot 4.5 checkout:

```bash
# 1. Clone Godot at the base commit
git clone https://github.com/godotengine/godot.git godotgs
cd godotgs
git checkout 2dd26a027a99633231184616d4dd287bbdd1c0a3

# 2. Apply the patch from the checkout root
git apply /path/to/engine_modifications.patch

# 3. Build from repository root
scons platform=windows target=editor dev_build=yes -j10
```

## Rebasing to a New Godot Version

1. Create a branch from the new Godot version
2. Replay the GodotGS engine changes directly in the fork root
3. Resolve conflicts (most likely in `renderer_scene_cull` and `render_forward_clustered`)
4. Update `GODOT_VERSION` with the new base commit
5. Regenerate `engine_modifications.patch` so its paths are rooted at repository root and exclude the in-tree module directory
