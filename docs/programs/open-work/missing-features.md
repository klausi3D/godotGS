# Missing features and large projects

What a finished renderer would have and this one does not. Most entries need a decision of the owner first, and at most one large project (size L) is open at a time.

Read [the list of open work](README.md) first. `gs/` stands for `modules/gaussian_splatting/`. Paths and lines are from master `b1b97fc8ce`; search for the symbol if a line has moved.

## BIG-01 Painterly look per splat

P1, size L. Needs: decision of the owner, real GPU. Issues: none.

**The painterly look per splat does not exist.**

- **You notice:** The painted look the project is meant for cannot be switched on.
- **Where:** `docs/architecture/adr-painterly-direction.md:127`, `docs/architecture/adr-painterly-direction.md:129`, `scripts/tools/painterly_reference/capture_plates.py:2`, `scripts/tools/painterly_reference/set_v1.json:1`, `gs/renderer/painterly_refusal.h:7`
- **Today:** The old screen effect is deleted and the painterly settings change nothing. The ADR chose a look per splat and allows no shader work before the owner has signed reference images. A tool for plain, unstylised pictures of the chosen scenes exists already, but no signed reference images are in the repository.
- **Do:** An agent can prepare: run the existing tool capture_plates.py on a GPU machine and make painted candidates from its pictures. The owner chooses and signs. Then comes the design ADR, then the first small slice.
- **Done when:** The signed images, or a record of them, are in the repository, and the design ADR says how strokes stay stable while the camera moves and while detail levels change.
- **Mind:** Counts as a large project. #1079 is about the deleted effect, not about this.

## BIG-02 A real scan in the nightly check

P1, size M. Needs: decision of the owner, real scan, real GPU. Issues: #1012, #1741.

**No large real scan is checked automatically.**

- **You notice:** Defects that only real scans show, such as dark far levels or thin ground, are found by chance.
- **Where:** `docs/governance/real-scan-visual-pass.md:11`, `tests/runtime/README.md:1`, `.github/workflows/beyond_vram_flythrough.yml:872`
- **Today:** On master the scheduled picture tests use generated splats; a job with a real scan exists only for a start by hand, and it compares files, not looks. Open PR #1879 adds a nightly room check with one real scan placed in a generated room; a missing scan ends as NOT RUN. The PR says that the origin and licence of that scan are not recorded, and it does not look at a large streamed world.
- **Do:** After PR #1879 the owner names an indoor scan with a known licence and decides if its pictures may be public. Then add one large scanned world with near and far views as a second pass of the nightly check, and record a checksum for each scan.
- **Done when:** The nightly run checks near and far pictures of a named large scan, and a missing or changed scan file makes that pass red.
- **Mind:** Start after PR #1879. Do not publish pictures of a scan without the word of the owner.

## BIG-03 Splats brighter than white

P2, size L. Needs: decision of the owner, real GPU. Issues: none.

**Splats cannot be brighter than white.**

- **You notice:** A splat lamp cannot glow like a bright mesh lamp, and splats in strong light can turn flat white.
- **Where:** `gs/renderer/render_pipeline_stages.cpp:401`, `gs/renderer/render_pipeline_stages.cpp:2302`, `gs/shaders/tile_rasterizer_compute.glsl:415`, `gs/shaders/includes/tile_raster_common.glsl:1028`
- **Today:** _resolve_compute_friendly_raster_format() turns every requested format into 8 bits per channel, and both raster shaders clamp the finished colour to 1.0. The result is then drawn into the engine's 16-bit scene picture. The difference to a mesh was read in the code, not measured.
- **Do:** Write a short ADR first: a 16-bit float target, its memory at 4K, and how the colours of a scan map to linear light. Then change the target, both raster shaders and the composite.
- **Done when:** In a test scene with glow on, a splat and a mesh with the same lit colour above 1.0 give the same picture within a stated tolerance; today the splat stops at 1.0.
- **Mind:** Start after PR #1894 (light in linear colour). Counts as a large project.

## BIG-04 Fog and global light on splats

P2, size M. Needs: decision of the owner, real GPU. Issues: #1555.

**Fog, global light and reflection probes do not reach splats.**

- **You notice:** Fog covers the meshes of a scene and leaves the splats clear, so a splat world looks cut out.
- **Where:** `gs/shaders/tile_binning.glsl:1837`, `gs/shaders/tile_binning.glsl:1849`
- **Today:** The shader adds only the flat ambient colour of the engine to a splat. The splat shaders do not read depth fog, height fog, SDFGI, VoxelGI, lightmaps or reflection probes.
- **Do:** Fog first, because it is the most visible part: apply the depth and height fog of the engine per splat, as for a mesh at the same place. Decide about global light after that.
- **Done when:** In a picture test, a mesh and a splat with the same colour at the same distance fade the same way in fog; today the splat does not fade.
- **Mind:** Volumetric fog and depth of field also need splat depth, see #1025.

## BIG-05 The kitchen as the test room

P2, size L. Needs: decision of the owner, real GPU. Issues: none.

**The test room is made of plain generated shapes.**

- **You notice:** The room test cannot show whether a complete scanned room looks good.
- **Where:** `tests/runtime/README.md:1`
- **Today:** The test room GS-ROOM-1 is not on master yet; it comes with open PR #1879. There the room itself is generated, and one real scan can be placed in it. The plan for a modelled kitchen that is trained to splats is not written down in the repository.
- **Do:** The owner makes the room. Then load it in the room tool of PR #1879, place the cameras for each check again, and set each limit from a measured good and a measured broken picture.
- **Done when:** The room check runs with the kitchen, and each check turns red when its defect is put back in.
- **Mind:** Start after PR #1879. Keep the generated room for machines without the file.

## BIG-06 AMD

P2, size S. Needs: decision of the owner. Issues: #1557.

**AMD is a goal of v1.0, and nobody can test it.**

- **You notice:** A player with an AMD card may get wrong pictures, and nobody has checked.
- **Where:** `docs/architecture/adr-v1-platform-targets.md:82`, `docs/architecture/adr-v1-platform-targets.md:121`, `docs/governance/release-acceptance-bar.md:33`, `docs/governance/release-acceptance-bar.md:46`
- **Today:** The ADR and the acceptance bar promise Windows and Linux on NVIDIA and AMD, and make an AMD test machine a v1.0 requirement. Issue #1557 records the owner's statement of 2026-11-25 that only NVIDIA cards are there. No workflow uses an AMD machine.
- **Do:** Ask the owner: buy or borrow a card, or take AMD out of the promise. Then change the platform ADR, the acceptance bar and the compatibility page together, and keep the date of the decision. #1557 also asks to settle the 8 GB card in docs/architecture/adr-dynamics-on-hlod.md (O6).
- **Done when:** The ADR, the acceptance bar and the compatibility page make the same statement about AMD; today they promise a check that cannot be done.

## BIG-07 Comparison with another renderer

P2, size M. Needs: real GPU, real scan. Issues: #1191.

**No measured comparison with another splat renderer.**

- **You notice:** Nobody can say whether GodotGS is fast or slow compared with other splat renderers.
- **Where:** `docs/governance/release-acceptance-bar.md:56`, `docs/governance/release-acceptance-bar.md:67`, `docs/performance/index.md:3`
- **Today:** The acceptance bar asks for a comparison on the same splat files for v1.0. No such measurement was found in the repository. The published numbers are from July 2026, use generated splats and are older than the current route.
- **Do:** Follow #1191: the same public scans, camera, resolution and card for each renderer. Turn extras off by building the scene without them, not by setting their strength to zero. Publish times and pictures of all of them.
- **Done when:** A page exists with the numbers of GodotGS and at least one other renderer, the commands to repeat them and the commit.
- **Mind:** Use an optimized build and the default route (HLOD).

## BIG-08 Compute raster against hardware blending

P2, size M. Needs: real GPU, real scan. Issues: #1191.

**The tile raster was never compared fairly with sorted quads and hardware blending.**

- **You notice:** Close views of dense worlds are the slow case, and nobody knows whether the other way to draw is faster there.
- **Where:** `gs/interfaces/tile_rasterizer.cpp:144`, `gs/renderer/tile_render_rasterizer_stage.cpp:350`, `gs/shaders/tile_rasterizer.glsl:1`, `gs/shaders/tile_rasterizer_compute.glsl:1`
- **Today:** The module cuts the screen into tiles, and a shader walks the sorted splats of each tile for every pixel; there is a compute and a fragment version. It has no path that draws one quad per splat with hardware blending, as other renderers do. No measurement of both on the same content and card was found.
- **Do:** Measure only, change nothing in the product: one dense close view, one far view and one room, both ways, with the times of sorting, binning and drawing apart. The quad version can be a throwaway test or another renderer.
- **Done when:** One table has times and pictures for the three views, and a sentence says what follows from it.
- **Mind:** Do it together with the comparison of #1191; scans and machine are the same.

## BIG-09 Smaller splat record

P2, size L. Needs: decision of the owner, real GPU, real scan. Issues: #1255.

**A splat takes 176 bytes on the GPU, whatever its colour degree.**

- **You notice:** A world without high colour detail uses as much graphics memory per splat as one with it, so less detail fits on small cards.
- **Where:** `gs/renderer/gaussian_gpu_layout.h:405`, `gs/renderer/gaussian_gpu_layout.h:456`
- **Today:** Every record has room for colour degree 4, also when the scan has a lower degree. The quantized record takes 160 bytes and saves only 9 percent. How much detail this costs on an 8 GB card was not measured.
- **Do:** Measure first, as #1255 asks. Then choose the record by the degree of the world. This changes shaders, page files and their checks together.
- **Done when:** A world of degree 3 or lower takes the stated smaller number of bytes per splat, and its picture does not change.
- **Mind:** Counts as a large project.

## BIG-10 Move to Godot 4.7

P2, size L. Needs: decision of the owner, real GPU, Windows. Issues: #946.

**The fork is based on Godot 4.5.**

- **You notice:** Developers miss the engine fixes of the versions after 4.5, and each month makes the move harder.
- **Where:** `docs/architecture/adr-upstream-strategy.md:49`, `docs/architecture/adr-upstream-strategy.md:74`, `GODOT_VERSION:12`, `ENGINE_PATCHES.md:12`
- **Today:** The base is a commit shortly before 4.5 stable. The ADR decides to go straight to 4.7. #946 is the open issue for it; #947 (engine hooks) was closed on 2026-12-24 in favour of #946.
- **Do:** First make the record of our engine changes correct (see the entry in the nodes and files page). Then rewrite #946: its text still starts from a 4.6 step that the ADR dropped, and it leaves out the engine hooks it now has to cover. Then do the move as that issue says.
- **Done when:** GODOT_VERSION names the commit of a Godot 4.7 stable tag, and the editor and all required CI jobs pass on that base.
- **Mind:** Counts as a large project. Not while the removal of the chunk route is open.

## BIG-11 Skip splats behind walls

P3, size L. Needs: decision of the owner, real GPU. Issues: none.

**Splats behind walls are processed, too.**

- **You notice:** A house of splats may cost as much as all its rooms, not as much as the room you see.
- **Where:** `gs/lod/hlod_view_set.cpp:102`, `gs/compute/frustum_cull.glsl:1`, `gs/shaders/includes/tile_raster_common.glsl:64`, `gs/nodes/gaussian_splat_node_3d.h:206`
- **Today:** No test against the depth of the scene or against other splats was found in the choice of detail, the cull shaders or the binning. Splats behind a mesh are cut only per pixel in the last raster step. The node has a setter for occlusion culling, but it is kept for old files only and has no effect. The cost was not measured.
- **Do:** Measure first how much a house of rooms would gain. Then test tree nodes against the depth of the last frame, with a safe answer after a camera cut.
- **Done when:** In a scene with a solid wall in front of a dense room the GPU time falls by a stated amount, and no picture of a moving camera loses splats.
- **Mind:** This is new work on scale: not before the P0 bugs and release blockers are done.
