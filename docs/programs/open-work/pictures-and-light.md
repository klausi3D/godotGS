# Pictures and light

What a player sees: splats that are missing, wrong in colour, or wrongly lit and moved.

Read [the list of open work](README.md) first. `gs/` stands for `modules/gaussian_splatting/`. Paths and lines are from master `b1b97fc8ce`; search for the symbol if a line has moved.

## PIC-01 Close walls become see-through

P1, size M. Needs: decision of the owner, real GPU, real scan. Issues: #1554, #538.

### Splat walls and floors become see-through when the camera is close

- **You notice:** When the player stands close to a splat wall or floor, whatever is behind it shines through.
- **Where:** `gs/shaders/includes/gs_eigen_binning.glsl:100`, `gs/shaders/tile_binning.glsl:1396`, `gs/shaders/tile_binning.glsl:1237`, `docs/architecture/adr-reference-quality-contract.md:203`
- **Today:** compute_eigen() limits both screen axes of a splat to 100 px standard deviation, and nothing makes up for the lost coverage, so neighbouring splats stop overlapping. By calculation, a splat with 10 cm standard deviation reaches the limit at about 0.7 m at 1080p with a 75 degree view, and twice as far away at 4K. PR #1879 lists its room check wall_close as a known failure: from 0.3 m, 11 percent of what is behind the wall shines through.
- **Do:** Remove the 100 px limit, the size fade (line 1396) and the lens fade (next entry) in one change, because the lens fade becomes visible once the limit is gone. The ADR plans separate steps in another order (CLN-RQ04, then CLN-RQ03; CLN-RQ06 after CLN-RQ05), so ask the owner to approve one joint change. Keep the clamp that only bounds a splat to the size of the viewport, and decide whether the aspect clamp (max_conic_aspect, default 10) goes off here or in a second PR. The ADR also lets this work wait for the tolerance values of the owner. Measure frame time and overlap records in close-ups.
- **Done when:** The GS-ROOM-1 check wall_close (from PR #1879) passes with its entry removed from gs_room_1_known_failures.json; today it fails.
- **Mind:** PR #1879 adds the room check. PRs #1887 and #1888 and PR #1894 also edit tile_binning.glsl.

### Changing the far plane of the camera changes the opacity of close, large splats

- **You notice:** A developer who changes Camera3D.far can see large splats near the camera get more or less transparent.
- **Where:** `gs/shaders/tile_binning.glsl:1431`, `gs/shaders/tile_binning.glsl:758`, `docs/architecture/adr-reference-quality-contract.md:206`
- **Today:** The lens fade compares depth divided by (far - near) with the fixed limits 0.006 and 0.03, so its zone is 24 to 120 m deep at far = 4000 and much shorter with a small far plane. Because of the 100 px size limit it is almost never reached today: by calculation up to 16 percent at 960x540, 0.1 percent at 720p and nothing at 1080p. Not rendered.
- **Do:** Remove the lens fade in the same PR as the 100 px size limit. If a fade near the camera must stay, make it an opt-in setting in metres of view depth and never drop a splat because of it.
- **Done when:** The same close view of a large splat at 960x540 gives the same pixels with far = 100 and far = 4000; by calculation they differ today.
- **Mind:** Must go in together with the 100 px size limit: lifting that limit alone makes this fade visible.

## PIC-02 Colours of scripted splats and of editor previews

P1, size M. Needs: real GPU. Issues: #1056, #1891.

### Colours passed to set_splat_data() are drawn wrong: black becomes mid grey, white becomes 0.85

- **You notice:** A game that builds splats from a script gets washed-out colours that do not match the colours it passed.
- **Where:** `gs/nodes/gaussian_splat_node_3d.cpp:1135`, `gs/core/gaussian_data.cpp:912`, `gs/core/gaussian_data.cpp:558`, `gs/shaders/includes/gs_sh_binning.glsl:83`, `docs/architecture/adr-splat-colour-encoding.md:207`
- **Today:** _apply_optional_splat_arrays() copies the display colour straight into the base colour coefficients. Neither it nor resize() nor set_spherical_harmonics() sets the colour encoding tag, so the shader uses the old curve 1.5 * sigmoid(x) - 0.25. Measured with a software renderer: black came out as 0.498 and 0.5 as 0.682.
- **Do:** As the accepted ADR says, store colour minus 0.5 for the colours array and tag every splat as GAUSSIAN_DC_ENCODING_LINEAR_RGB, also in resize() (white becomes 0.5) and set_spherical_harmonics(). Document that the latter takes coefficients, not colours. Convert the users of the colour on the processor in the same PR, as slice 2 of the ADR asks: brush, runtime recolour, colour bake, animated colour and PLY export. Include GaussianSplatAsset.set_colors() (#1891). Leave the file format part of the ADR out, and say in the changelog that scripted splats change their look.
- **Done when:** A render test without lights passes black, 0.5 grey, white and red opaque splats to set_splat_data() and gets the same colours back within a small tolerance; today black is drawn near 0.5.
- **Mind:** PR #1888 changes the default normal in GaussianData::resize(), next to the default colour.

### Editor thumbnails and previews show splat colours too dark

- **You notice:** Thumbnails and the asset preview of splat files look darker than the splats in the scene.
- **Where:** `gs/editor/gaussian_thumbnail_generator.cpp:308`, `gs/editor/gaussian_asset_preview_control.cpp:316`, `gs/editor/gaussian_splat_gizmo_plugin.cpp:441`, `docs/architecture/adr-splat-colour-encoding.md:373`
- **Today:** The stored colour of a loaded file is centred on 0, and the renderer adds 0.5 to it. The thumbnail, the asset preview and the gizmo heatmap use the stored value as if it were the shown colour, so they are 0.5 too dark. The ADR calls this open; it was read in the code, not checked in a picture.
- **Do:** Convert the stored colour in all three places with one shared helper, as slice 3 of the ADR plans. Thumbnails are stored at import, so make sure that old ones are built again.
- **Done when:** A test makes the colour thumbnail of a mid-grey splat file and gets mid-grey; by reading the code it is black today.
- **Mind:** PR #1888 edits the normals thumbnail in the same file.

## PIC-03 Gaps in far, flat ground

P1, size M. Needs: real GPU, real scan, decision of the owner. Issues: #1450, #1554.

### Black strips stay in flat splat ground seen at a low angle from middle height

- **You notice:** Flying over a splat world, thin black gaps show in the ground next to walls and buildings.
- **Where:** `gs/shaders/tile_binning.glsl:1324`, `gs/shaders/tile_binning.glsl:1366`, `gs/compute/depth_compute.glsl:298`, `docs/architecture/adr-hlod-streaming.md:669`
- **Today:** The binning pass compares only the smaller axis of a projected splat with tiny_splat_screen_radius (0.3 px), for world splats too, so flat ground seen at a low angle is dropped. PR #1743 removed the size tests of the depth pass for world splats, but not this one. The issue measured 2.3 percent black ground at 47 m, and none with this test off.
- **Do:** Follow one of the two ideas in the last comment of the issue: spare world splats from this test, or test a size that uses both axes. Measure picture and GPU time of both; sparing them cost about 10 ms more in the 50 m view of a large world.
- **Done when:** The 47 m view of the generated world has no black ground where the reference has ground, within a GPU time stated in the PR; today 2.3 percent are black.
- **Mind:** PRs #1887 and #1888 and PR #1894 edit other parts of tile_binning.glsl.

### Thin discs of splat objects disappear when seen almost edge-on

- **You notice:** Flat floors, leaves and other thin surfaces of splat objects can lose splats when the camera looks along them.
- **Where:** `gs/shaders/tile_binning.glsl:1321`, `gs/shaders/tile_binning.glsl:1366`, `gs/interfaces/gpu_culler.h:107`, `docs/architecture/adr-reference-quality-contract.md:205`
- **Today:** The size test uses only the smaller screen radius against 0.3 px and never looks at the larger one. By calculation, an opaque, very thin disc with 1 px standard deviation is dropped below about 5 degrees to its plane, although it still covers several pixels. This is the same test as in #1450, seen on placed objects.
- **Do:** Fix it together with #1450: drop a splat by projected area times opacity, or by its larger radius, and keep the lower exit limit that prevents flicker. The test exists to keep tiles from overflowing, so compare overlap records before and after. The ADR lets this wait for the owner's tolerance values, so ask first.
- **Done when:** A flat opaque sheet of thin discs seen at 3 degrees covers as many pixels as with cull/tiny_splat_screen_radius = 0; by calculation it has holes today.

## PIC-04 Shadow under a sky turns black

P1, size M. Needs: real GPU, real scan. Issues: #1061, #1055.

**Splats in shadow turn dark when the ambient light comes from the sky.**

- **You notice:** Outdoors with a normal sky, a shadowed part of a splat object is nearly black, while a mesh in the same shadow stays lit by the sky.
- **Where:** `gs/shaders/tile_binning.glsl:1837`, `gs/shaders/tile_binning.glsl:1849`, `gs/shaders/tile_binning.glsl:1809`, `servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.cpp:177`
- **Today:** The binning shader uses only the flat colour ambient_light_color_energy. Its own comment says that this colour is black by default when the ambient light comes from the sky, so a shadowed splat goes dark. The branch for smooth shadow edges at line 1809 reads the same flat colour.
- **Do:** Compute one average sky colour, or a few low-order terms, once per sky change and hand it to the binning pass, weighted like the ambient term of today. That avoids binding a cubemap in this hot pass. Cover both branches.
- **Done when:** A runtime test with a ProceduralSkyMaterial and a directional light shows a shadowed splat within a stated range of a grey mesh in the same shadow; today the splat is nearly black.
- **Mind:** PR #1887 and PR #1894 change the same lines; start after both.

## PIC-05 Mirrored splat objects

P1, size M. Needs: real GPU. Issues: none.

**A mirrored splat node is drawn turned around instead of mirrored, without a warning.**

- **You notice:** A level designer flips a splat object with scale (-1, 1, 1) and gets it rotated by 180 degrees instead of its mirror image.
- **Where:** `gs/core/gaussian_splat_scene_director.cpp:2413`, `gs/nodes/gaussian_splat_node_3d.cpp:2091`, `gs/renderer/hlod_world_placement.h:49`, `gs/core/gaussian_splat_merge_utils.cpp:405`
- **Today:** _fill_instance_row() stores the absolute scale and a rotation quaternion, and a quaternion cannot hold a mirroring. The scale warning of the node compares absolute values, so (-1, 1, 1) gives no warning. A picture from a software renderer matched a 180 degree rotation. A mirrored GaussianSplatWorld3D does not pass transform_supported(), which needs a positive determinant.
- **Do:** First add a configuration warning when the determinant of the node's global basis is negative. Real support is a second PR: carry a mirror flag in the instance row and apply it to position, covariance, normal and view direction; core/gs_world_transform_bake.cpp shows the maths. Check the merge helper too, which also reduces the basis to a quaternion.
- **Done when:** A test sets scale (-1, 1, 1) on a GaussianSplatNode3D and get_configuration_warnings() names the mirroring; today it does not.
- **Mind:** PR #1888 edits gaussian_splat_merge_utils.cpp.

## PIC-06 Effectors push splats unevenly or not at all

P1, size M. Needs: real GPU, decision of the owner. Issues: none.

### Sphere effectors do not push the splats of a world unless the wind mode is changed

- **You notice:** A developer turns on effectors for a scanned meadow, walks through it, and the grass does not move.
- **Where:** `gs/shaders/includes/gs_deformation.glsl:245`, `gs/shaders/includes/gs_deformation.glsl:97`, `gs/nodes/gaussian_splat_world_3d.cpp:43`, `gs/doc_classes/GaussianSplatWorld3D.xml:299`, `gs/renderer/gs_wind_bounds.h:36`
- **Today:** The shader multiplies the push by the wind weight of the splat. In the default WIND_MODE_AUTO that weight is 0 for splats without region or wind data, although the class reference calls effectors_enabled independent of wind_mode. Opacity effects are not multiplied. Read from code, not run.
- **Do:** Give effectors their own weight that does not depend on the wind mode; main view and shadow casters share the function. Change the CPU bound (gs_wind_bounds.h, used by lod/hlod_view_set.cpp) and tests/deformation_cpu_mirror.h with it, or pushed splats can be culled too early. Until then, wind_mode OFF or ON should help for worlds without region data.
- **Done when:** A test with a world without region data, wind_mode AUTO, effectors_enabled on and one world-scope effector shows moved splats; by reading the code nothing moves today.

### The strength of a sphere effector depends on how transparent a splat is and on its wind data

- **You notice:** When a character pushes a splat bush, the faint fringe moves far while the solid part moves only a fifth as far.
- **Where:** `gs/shaders/includes/gs_deformation.glsl:87`, `gs/shaders/includes/gs_deformation.glsl:94`, `gs/core/gaussian_splat_bake_semantics.cpp:170`, `gs/core/scene_director_sphere_effectors.cpp:352`, `gs/shaders/includes/gs_region_override.glsl:28`
- **Today:** The weight of a splat without region data is 0.2 + 0.8 * (1 - opacity), so an opaque splat gets 20 percent of the set strength. After a bake with region or wind volumes the splats carry wind data, and where nothing set a wind value the weight is 0, so effectors move nothing there. position_active in the debug state ignores both. Read from code, not run.
- **Do:** Use one weight of its own for effectors, for example 1.0 for all splats, and keep the wind weight for wind. Opaque splats would then move up to five times as far, so ask the owner for the rule and write it into the changelog. Also decide whether a region with wind switched off should still block effectors, as it does today.
- **Done when:** A test with one opaque and one faint splat at the same distance from an effector measures the same push for both; by reading the code the opaque one gets about a fifth today.

## PIC-07 Strength of lamps on splats

P1, size S. Needs: decision of the owner, real GPU, real scan. Issues: #1861.

**Lamps and their shadows are half as strong on splats as on meshes.**

- **You notice:** In a room of splats and meshes, the same lamp lights the splat wall less, and the shadow of a character on it is half as dark.
- **Where:** `docs/architecture/lighting-system.md`, `tests/runtime/gs_room_1_known_failures.json`
- **Today:** direct_light_scale is 0.5 by default. On master the room check character_shadow still passes; the difference shows once PR #1894 is merged. In the old light maths other errors hid that. With PR #1894 the maths is that of a mesh, and the half shows: measured in GS-ROOM-1 with a software renderer, the check lamp_like_mesh gives 0.114 (limit 0.05) and character_shadow 0.670 (limit 0.5). With 1.0 both pass, at 0.015 and 0.310. No real scan was tried.
- **Do:** The owner decides the default by looking at the room and at one real scan with both values: 0.5 suits scans that already contain light, 1.0 matches meshes. Do not raise the limits of the room checks instead.
- **Done when:** The owner has written down the value, and the room checks lamp_like_mesh and character_shadow pass with it or have an entry with the issue and the word of the owner.
- **Mind:** Do this together with PR #1894, or that PR turns the nightly room check of PR #1879 red.

## PIC-08 Very flat splats are missing

P2, size M. Needs: real GPU. Issues: #1227.

**Very flat splats are never drawn, and neither are very large ones.**

- **You notice:** In scans trained with gsplat a few percent of the splats are missing, which leaves small thin or see-through spots.
- **Where:** `gs/shaders/tile_binning.glsl:650`, `gs/shaders/gs_shadow_caster.glsl:255`, `gs/core/gaussian_splat_ray_query.cpp:138`, `gs/core/gaussian_splat_collision_voxels.h:42`
- **Today:** project_gaussian_2d() drops a splat when any axis, after the node scale, is below 1e-6 or above 100 units, although a flat disc is a normal splat. #1227 measured 2.4 to 4.7 percent of splats lost in gsplat-trained scans, with holes in 0.12 to 0.9 percent of the pixels. The shadow shader applies the limits before the node scale, so the two disagree on scaled nodes.
- **Do:** Raise a small axis to a floor instead of dropping the splat, and raise or remove the upper limit; still drop NaN and infinite values. Make the same change in the shadow shader, the ray query and the collision builder, always with the scale after the node scale.
- **Done when:** Four face-on discs with opacity 0.9 and a third axis of 1e-8, 1e-7, 5e-7 and 2e-6 reach the same peak alpha; today the first three are not drawn.
- **Mind:** PRs #1887 and #1888 and PR #1894 edit other parts of tile_binning.glsl.

## PIC-09 Effector slots and scope

P2, size M. Needs: nothing special. Issues: none.

### Only four sphere effectors work in a whole level, and they are not chosen by distance

- **You notice:** In a level with five or more equal effectors, the later ones do nothing, even when the player stands beside them.
- **Where:** `gs/core/scene_director_sphere_effectors.cpp:186`, `gs/shaders/includes/gs_instance_layout.glsl:41`, `docs/api/effector_system_consumer_guide.md:142`, `docs/api/effector_system_consumer_guide.md:451`, `gs/nodes/sphere_effector_3d.cpp:357`
- **Today:** The scene director sorts all enabled effectors of the 3D world by priority, scope and registration order and keeps the first four. It does not look at distance, camera view, layer mask or whether any object matches. The guide speaks of more than four matching one node, which hides that the limit is for the whole level, and the node gives no warning.
- **Do:** First PR: correct the guide and show a configuration warning when an enabled effector gets no slot. Second PR: drop effectors that match nothing, then prefer those near the camera or the drawn content. With several cameras the choice must be stable, or a push will pop on and off.
- **Done when:** A test with four far effectors and a fifth beside the only splat object, all with equal priority, binds the fifth; today it does not.

### A sphere effector with default settings never affects a splat world, and nothing says so

- **You notice:** A developer puts an effector beside a splat world as the guide shows for objects, and nothing happens and no warning appears.
- **Where:** `gs/core/gaussian_splat_scene_director.cpp:2308`, `gs/nodes/sphere_effector_3d.h:41`, `gs/nodes/sphere_effector_3d.cpp:357`, `docs/api/sphere_effector_workflow.md:94`
- **Today:** The row of a world accepts only effectors with world scope, while a new SphereEffector3D has subtree scope. The warnings of the effector do not mention worlds. The class reference of GaussianSplatWorld3D says world-scope, but the workflow guide speaks only of splat nodes.
- **Do:** Let subtree and explicit-root scope match a world node inside that scope, as for objects; this needs the parent chain of the world in its submission. If that is too large, warn on the effector when its scope contains a GaussianSplatWorld3D, and add a section on worlds to the workflow guide.
- **Done when:** An effector with default scope beside a GaussianSplatWorld3D with effectors_enabled is in the world's effector mask or gives a configuration warning; today neither happens.
- **Mind:** PR #1774 edits gaussian_splat_world_3d.cpp and .h. Even with a matching scope nothing moves at the default wind mode until the wind mode entry is fixed.

## PIC-10 Light and shadow masks

P2, size M. Needs: real GPU. Issues: #1095.

### A light cannot be told to leave splats alone

- **You notice:** A lamp that is meant only for the player's character also lights every splat around it.
- **Where:** `gs/renderer/render_pipeline_stages.cpp:256`, `gs/shaders/includes/gs_lighting_common.glsl:73`, `gs/shaders/includes/gs_lighting_common.glsl:117`, `gs/nodes/gaussian_splat_node_3d.h:84`
- **Today:** The shader tests light_cull_mask against the visible layers of the camera, while meshes are tested against their own layers. The splat nodes have no render layers property, so a user cannot exclude them. Measured with a software renderer: with light_cull_mask on layer 2, a mesh on layer 1 went dark and the splat stayed lit.
- **Do:** Add a render layers property to both splat nodes (default layer 1), carry it in the per-object row (InstanceDataGPU and gs_instance_layout.glsl, kept in step by tests/ci/check_gaussian_layout_sync.py), and test the light mask against it. Lighting per pixel in tile_resolve.glsl does not know the object, but no drawing path uses it today. Until then, add the limit to the known-limitations page.
- **Done when:** A picture test with a light whose light_cull_mask excludes layer 1 shows a splat object on layer 1 as dark as a mesh on layer 1; today it stays lit.
- **Mind:** PR #1887 and PR #1894 change gs_lighting_common.glsl; start after them.

### The shadow caster mask of a light has no effect on splat shadows

- **You notice:** A light that is set to ignore an object still shows the shadow of that splat object.
- **Where:** `servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:218`, `servers/rendering/renderer_scene_cull.cpp:2506`, `gs/renderer/render_pipeline_stages.cpp:675`
- **Today:** The engine filters mesh casters by the shadow_caster_mask of the light. _gaussian_shadow_submit() hands every splat renderer to every shadow view without such a test, and the module uses the mask only to notice changes of a light. It matters only with cast_shadow on, which is off by default. Read from code, not run.
- **Do:** Do it after the splat nodes have render layers (previous entry). Pass the mask of the light to render_shadow_depth_map() and skip object rows whose layers do not match. Keep the change in servers/ to one more argument; that folder needs maintainer review.
- **Done when:** A runtime test finds no splat shadow on the floor when shadow_caster_mask excludes the layer of the object, and finds it with the default mask; today the shadow is there in both cases by reading the code.
- **Mind:** The PR #1895 edits render_forward_clustered.cpp in other places.

## PIC-11 Copies of one asset disturb each other

P2, size M. Needs: real GPU. Issues: #1245.

### Copies of one splat asset show each other's view-dependent colour

- **You notice:** With several copies of the same object and a named quality tier, highlights can look wrong or jump while the camera moves.
- **Where:** `gs/shaders/tile_binning.glsl:1624`, `gs/shaders/tile_binning.glsl:1644`, `gs/core/quality_tier_config.cpp:43`, `gs/renderer/tile_render_stages.cpp:338`
- **Today:** The colour cache has one slot per splat of the asset, and all copies of the asset share it. On its update frame each copy overwrites the slot with the colour for its own view direction, and on other frames every copy reads what was written last. All named tiers turn the cache on; the default tier custom does not. Read from code, not rendered.
- **Do:** Do not use the cache for splats that more than one instance references, for example with a flag in the instance row that the CPU sets. One slot per instance also works but needs more memory.
- **Done when:** Two nodes with one asset (SH degree 1 or higher), turned differently, tier high and a moving camera match a render with the cache off on every frame; by reading the code they differ between updates today.

### Tiny splats of repeated assets may flicker in motion because the copies share one visibility memory

- **You notice:** Fine detail on several copies of the same object may shimmer more in motion than on a single copy.
- **Where:** `gs/shaders/tile_binning.glsl:1344`, `gs/shaders/tile_binning.glsl:1385`
- **Today:** To avoid flicker at the size limit, a visible splat stays visible until it is clearly smaller. That memory has one slot per splat of the asset, so all copies write the same slot and only the last writer keeps the protection. The shader comment calls this a known limitation. The flicker itself was not measured.
- **Do:** Give the memory one slot per instance and splat, for example a hashed table sized for the visible list, or use one fixed limit for splats that more than one instance references. Decide on one scheme for this and for the colour cache. #1245 covers only the colour cache, so widen it or open an issue.
- **Done when:** In a slow camera move over splats near the size limit, each of four copies of one asset changes between visible and hidden as often as a single copy; by reading the code only one of the four keeps the protection today.

## PIC-12 Trails under TAA: depth and motion vectors

P2, size L. Needs: decision of the owner, real GPU, real scan. Issues: #1025.

**With TAA on, splats trail by about 1.5 pixels while the camera or an object moves.**

- **You notice:** Fine splat detail smears slightly in motion when a project turns TAA on; TAA is off by default and FSR2 is not affected.
- **Where:** `gs/shaders/viewport_blit.glsl:215`, `servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:2714`, `servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:2743`, `docs/development/known-public-alpha-limitations.md:123`
- **Today:** The final copy of the splats writes colour and alpha only, no depth and no motion vectors, so TAA treats moving splats as if they stood still. FSR2 shows no trail because the written alpha acts as its reactive mask. The trail was measured on a real scan, and the owner accepted it as a known alpha limitation on 2026-09-20.
- **Do:** A short design decision comes first, because splat depth in the scene depth buffer changes what every later effect sees. After that, depth first and motion vectors second. Correct the title of the issue now, which still names FSR2.
- **Done when:** The moving-camera measurement from the issue shows a splat trail under TAA no larger than that of a mesh in the same picture; today it is about 1.5 px.
- **Mind:** The PR #1895 moves the splat composite between the transparent objects and keeps splat depth out of the scene depth buffer; read it first.

## PIC-13 The picture changes while nothing moves

P2, size L. Needs: real GPU, Windows. Issues: #1820.

**The picture of a splat world changes from frame to frame although camera and world stand still.**

- **You notice:** In a heavy 4K view a few thousand pixels, mostly near the horizon, change slightly between frames while nothing moves.
- **Where:** `gs/shaders/tile_binning.glsl:1337`, `gs/shaders/tile_binning.glsl:1577`, `gs/compute/depth_compute.glsl:293`
- **Today:** The issue measured several image states at rest, with up to 3455 pixels different by at most 8 of 255; about 1 in 6 frames differs. The selected nodes and all logged CPU inputs are the same, and extra GPU writes seem to hide the effect. The cause is not known, and no fix is in the history.
- **Do:** Continue with the two steps in the last comment: first the ring variants that name the pass involved, then one CPU log line per frame of the state taken over from earlier GPU results, without GPU waits or probes. Fix only once the input that differs is named, not with a barrier that happens to help.
- **Done when:** A GPU test renders a fixed view of the heavy scene for a stated number of frames and requires identical images; today it fails in some runs, and a missing frame must count as a failure.

## PIC-14 Full screen tiles drop splats

P2, size L. Needs: decision of the owner, real GPU, real scan. Issues: #1541, #1461.

**Very full screen tiles drop splats while the camera moves through a dense world.**

- **You notice:** In motion, small square areas of a dense world can lose splats for a moment.
- **Where:** `gs/renderer/gpu_sorting_config.cpp:548`, `gs/renderer/tile_render_types.h:580`, `gs/lod/hlod_runtime_selection.cpp:827`
- **Today:** The cap is 24,576 records per tile, and the detail selection does not know how full a tile is. The issue lists up to 45,049 records in one tile and 72 and 219 drop events in 2,520 frames on two real captures. #1461 was reopened on 2026-12-25 with new drops in motion and while a view settles, none in a settled view.
- **Do:** First make a picture of a dropping frame next to the same frame without the cap, to see whether a player notices. Then the owner chooses: accept it, or let the selection pick a coarser level where tiles are already full. Do not raise the cap without the owner's word.
- **Done when:** A check that counts raster_tile_cap_drop_events during movement reports 0 on the same flight, or the owner has accepted the drops in writing; today the weekly flight counts them only at stops.

## PIC-15 Objects missing in a second view

P2, size M. Needs: real GPU. Issues: none.

**A splat object is hidden or shown for all views by what one camera sees.**

- **You notice:** In split screen, on a minimap or on a security camera, splat objects can be missing when the main camera is far away or looks elsewhere.
- **Where:** `gs/nodes/gaussian_splat_node_3d.cpp:2362`, `gs/nodes/gaussian_splat_node_3d.cpp:2382`, `gs/nodes/gaussian_splat_node_3d.cpp:3030`, `gs/core/gaussian_splat_scene_director.cpp:2718`, `gs/doc_classes/GaussianSplatNode3D.xml:657`
- **Today:** _update_visibility() tests distance and view frustum only against the camera of the node's own viewport and hides the shared render instance for every view. In the shared object list the HLOD route ignores the frustum result, but it drops objects past max_render_distance (default 1000 m) for all views. The class docs do not say this. Read from code, not run with two views.
- **Do:** First write the limit into the class docs of quality/max_render_distance and rendering/frustum_culling. The real fix is to decide distance and frustum per view when the renderer builds the list for that view, and to keep the visibility of the node only for its signal.
- **Done when:** A render test with a second camera in a SubViewport that shares the World3D shows an object that only this camera can see; by reading the code it is missing today, so write the test first.

## PIC-16 Transparent objects that reach through splats

P2, size M. Needs: decision of the owner, real GPU. Issues: #1859.

**Smoke, water and glass that reach through splats are only roughly right.**

- **You notice:** Smoke around a statue or water with a tree in it shows a thin outline of splat colour.
- **Where:** `docs/architecture/adr-reference-quality-contract.md`
- **Today:** The PR #1895 (Forward+) sorts objects that are wholly in front of or behind the splats exactly. An object whose bounds reach through the splats is sorted by one depth per pixel, so it stays wrong where splats cover less than half of a pixel. The ordering rule in the ADR is marked PROPOSED.
- **Do:** First the owner accepts or changes the rule in the ADR. If the outline is not acceptable, the exact way is to blend such objects inside the splat raster, which is a design task of its own.
- **Done when:** The rule is marked accepted, and a picture of smoke around a splat statue is accepted by the owner or the outline is gone.
- **Mind:** Start after PR #1895.

## PIC-17 Early stop in the raster

P2, size S. Needs: decision of the owner, real GPU. Issues: none.

### A very bright light behind a solid splat wall shines through a little

- **You notice:** A sun disc or a strongly glowing mesh behind a solid splat wall can show as a faint bright spot.
- **Where:** `gs/shaders/includes/tile_raster_common.glsl:862`, `gs/shaders/includes/tile_raster_common.glsl:533`, `gs/shaders/viewport_blit.glsl:188`
- **Today:** The raster stops adding splats at alpha 0.995, or 0.99 with the group vote, and does not raise the alpha to 1. The composite then adds background * (1 - alpha), so 0.5 to 1 percent of the background stays. By calculation a background of brightness 100 adds 0.5 to 1.0; this was not rendered.
- **Do:** When the early stop fires, set alpha to 1 and scale the colour by the same factor. The other way is to stop later, for example at 0.9999, which costs raster time. Solve it together with the group vote entry, which is the same code.
- **Done when:** A solid splat wall in front of a mesh with emission 100 is at most 0.01 brighter than the same wall in front of black; by calculation it is 0.5 or more today.
- **Mind:** PRs #1895 and #1894 also edit tile_raster_common.glsl.

### The final opacity of a pixel depends on how the graphics driver groups pixels

- **You notice:** Players see nothing, but exact picture comparisons between drivers can differ by 1 to 2 steps of 255.
- **Where:** `gs/shaders/includes/tile_raster_common.glsl:877`, `gs/shaders/includes/tile_raster_common.glsl:543`, `gs/shaders/includes/platform_compat.glsl:224`, `gs/renderer/tile_renderer.cpp:2692`
- **Today:** The vote stops a whole group when all its pixels have alpha 0.99, and in a fragment shader the driver chooses the groups. So a pixel stops at 0.99 or goes on to 0.995 depending on its neighbours. The vote is on for every device that reports the needed subgroup features. Read from code, not measured.
- **Do:** Drop the vote in the fragment path, or let it fire only at the limit that a single pixel has anyway, so that it cannot change the result. Measure raster time in a dense view. The ADR lets this wait for the owner's tolerance values, so ask first.
- **Done when:** The same view rendered with subgroups on and off gives identical pixels; by reading the code they can differ by up to 1 percent of the background today.
- **Mind:** PRs #1895 and #1894 also edit tile_raster_common.glsl.

## PIC-18 Exact exponential

P2, size S. Needs: decision of the owner, real GPU. Issues: #526, #1554.

**The fast exponential makes splats about 4 percent denser than the reference.**

- **You notice:** Half-transparent splat content looks slightly denser than in the tools that trained the scan.
- **Where:** `gs/shaders/includes/platform_compat.glsl:105`, `gs/shaders/includes/platform_compat.glsl:129`, `gs/shaders/tile_binning.glsl:1553`, `docs/architecture/adr-reference-quality-contract.md:205`
- **Today:** gs_exp_fast() is on by default and is never below the true value. By calculation the error is at most +6.15 percent and on average +4.07 percent, while the comment says about 2 percent. The ADR already plans exp() instead.
- **Do:** Use exp() by default if the measured cost is acceptable, else shift the constant so that the error is centred on zero. Then adjust the safety factor 1.0625 in tile_binning.glsl, correct the comment and compile the exact variant in CI, which #526 asks for. The ADR lets this wait for the owner's tolerance values, so ask first.
- **Done when:** A test in tests/ci/test_shader_host_numerics.py finds the mean error of the raster's exponential over [-5.5, 0] within 0.5 percent; today it is about 4 percent.
- **Mind:** The PR #1894 edits test_shader_host_numerics.py.

## PIC-19 Sorter on devices with small limits

P2, size S. Needs: real GPU. Issues: #707.

### On GPUs with a small dispatch limit, dense views ask for a sort buffer the device can never sort

- **You notice:** On such a GPU a very dense view can stay coarse or lose splats, and nothing on screen names the device limit as the reason.
- **Where:** `gs/renderer/tile_renderer.cpp:4201`, `gs/renderer/gpu_sorter.cpp:2850`, `gs/renderer/tile_render_resources.cpp:1407`, `gs/renderer/gpu_sorting_config.cpp:468`
- **Today:** The requested capacity is limited only by the configured maximum (100 million in the high preset), while the sorter refuses a capacity that needs more workgroups than the device allows. With 65535 groups that is 33.5 million records at a workgroup size of 512 and 8.4 million at 128, below the 10 million of the low preset. Read from code, not seen on such a device.
- **Do:** Include the device limit (maximum groups times the workgroup size the sorter really uses) in clamp_hlod_overlap_records() and in the cap in tile_render_resources.cpp, so that growth stops at the largest size that works. Report once that the device limit was reached.
- **Done when:** A GPU test with the existing test override for the group count asks for more records than fit and gets the largest capacity that fits; today the growth is refused.

### The fallback sorter assumes a subgroup layout that not every GPU has

- **You notice:** On a GPU with an unusual subgroup layout splats could be drawn in the wrong order or twice; no such device is known.
- **Where:** `gs/renderer/gpu_sorter.cpp:2329`, `gs/renderer/gpu_sorter.cpp:1582`, `gs/renderer/gpu_sorter.cpp:2867`, `gs/renderer/gpu_radix_block_sort.cpp:39`
- **Today:** With subgroups of 32 or more, the older scatter kernel takes lid / gl_SubgroupSize as the subgroup number, which Vulkan does not promise. The newer block sort tests the layout on the device and refuses if it does not fit. The older kernels have no such test and run until the answer is in, and for good where the block sort is refused.
- **Do:** Use the existing branch without subgroups until the layout test has passed, and keep it where the test failed. The test covers a group of 256 threads, so make sure its answer also holds for the group size of the older kernel. The subgroup flag is part of the key by which sorters share kernels.
- **Done when:** With the test override that reports a bad layout, a test finds the scatter kernel built without subgroups and a correctly sorted result; today the kernel ignores the answer.

## PIC-20 Forward Mobile, VR and reflection probes

P3, size M. Needs: decision of the owner, real GPU. Issues: #1859, #942, #1160.

### Glass and particles in front of splats will still vanish outside Forward+ after the fix for #1859

- **You notice:** With the Mobile renderer, in VR and in reflection probes, glass or particles in front of splats are painted over.
- **Where:** `servers/rendering/renderer_rd/renderer_scene_render_rd.cpp:1572`, `servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:2710`
- **Today:** The Mobile renderer, views with several eyes and reflection probes draw the splats in a step after the whole scene, so transparent objects are always painted over. The PR #1895 changes the order for Forward+ with a single view only. Read from code, not rendered on these paths.
- **Do:** Ask the owner whether v1.0 needs this. If yes, decide the order for Forward Mobile first (#942). If no, keep it on the known-limitations page, where PR #1895 lists it.
- **Done when:** The owner's decision is written down, and if a path is to be fixed, the picture test of the #1859 fix passes on it; today no decision exists.
- **Mind:** Start after PR #1895.

### Decide about reflection probes, then remove the old drawing step after the scene

- **You notice:** Splats in reflection probes, on the Mobile renderer and in VR views depend on this step today.
- **Where:** `servers/rendering/renderer_rd/renderer_scene_render_rd.cpp:1565`, `servers/rendering/renderer_rd/renderer_scene_render_rd.cpp:1572`, `servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:2710`, `docs/architecture/adr-one-route-many-producers.md:1001`
- **Today:** The comment in the engine file says this step is still the active path for the Mobile renderer, for views with several eyes and for reflection probes. The plan leaves the question of reflection probes open.
- **Do:** Ask the owner whether probes show splats, get their own path, or refuse by name, and settle Mobile and VR in the same question. Then delete the step with a small change in the engine files, which need a maintainer's review.
- **Done when:** The owner's answer is in the plan, the step is gone, and a test scene with a reflection probe behaves as decided; today the question is open.
- **Mind:** The PR #1895 edits both engine files but keeps this step.

## PIC-21 2x MSAA on devices without it

P3, size S. Needs: nothing special. Issues: none.

**Meshes in front of splats disappear with 2x MSAA on a device without 2x MSAA.**

- **You notice:** With software rendering and the settings of the starter template, meshes in front of splats are painted over.
- **Where:** `servers/rendering/renderer_rd/shaders/effects/resolve.glsl:45`, `servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:2673`, `drivers/vulkan/rendering_device_driver_vulkan.cpp:1819`, `templates/gaussian_splat_template/project.godot:59`
- **Today:** The Vulkan driver lowers an unsupported sample count silently, on llvmpipe from 2 to 1. The depth resolve still averages the 2 samples that were asked for and writes a wrong depth. The defect was seen in pictures; the cause was read in the code and not proven with a fix. Devices with 2x MSAA should not be affected, which was not checked.
- **Do:** Resolve with the sample count that the buffer really has, or say loudly that another count is used. Both places are engine code: keep the change small and check whether upstream Godot has fixed it.
- **Done when:** On llvmpipe with 2x MSAA a mesh in front of splats is visible, and pictures on a device with 2x MSAA do not change; today the mesh is painted over.
- **Mind:** The PR #1895 edits render_forward_clustered.cpp in other places.

## PIC-22 Splat projection maths

P3, size M. Needs: real GPU. Issues: none.

### The short radius of a large, thin splat is computed too roughly

- **You notice:** Close, long and very thin splats may appear or vanish a little too early while the camera turns.
- **Where:** `gs/shaders/tile_binning.glsl:855`, `gs/shaders/tile_binning.glsl:864`, `gs/shaders/gs_shadow_caster.glsl:356`
- **Today:** The code subtracts two nearly equal 32-bit numbers and compares the result with the size limit. By calculation in 32-bit, a splat 300 px long and 0.09 px short gives 0.063 to 0.108 px depending on the angle. The determinant formula of the shadow shader scattered as much in that calculation. No flicker was seen in a picture.
- **Do:** Compute the determinant without the subtraction: take the two screen rows of J * R * diag(scale) as vectors u and v, use the squared length of cross(u, v), and divide by the large eigenvalue. Do it on top of the shared projection include (next entry).
- **Done when:** A test in tests/ci/test_shader_host_numerics.py runs the shader function in 32-bit for a 300 px by 0.09 px splat at many angles and gets the short radius within 2 percent; today the error is up to about 30 percent.

### Colour and shadow shaders each have their own copy of the splat projection maths

- **You notice:** Nobody notices this directly, but a fix made in one shader is missing in the other, so shadows and pictures can disagree.
- **Where:** `gs/shaders/gs_shadow_caster.glsl:255`, `gs/shaders/gs_shadow_caster.glsl:311`, `gs/shaders/tile_binning.glsl:650`, `gs/shaders/tile_binning.glsl:861`, `gs/shaders/includes/gs_eigen_binning.glsl:62`
- **Today:** Rotation matrix, covariance, eigenvalues and scale limits exist in both shaders. They have already drifted: the shadow shader tests the scale before the node scale and the colour shader after it, and only the shadow shader has the more careful eigenvalue formula.
- **Do:** Move the scale check, covariance and eigenvalue functions into one include used by both shaders, without changing the picture. Run the include in tests/ci/test_shader_host_numerics.py. Do this before the short radius and the flat splat entries.
- **Done when:** Both shaders include the same file for these functions, a test fails if one of them defines its own copy again, and pictures before and after are identical.
- **Mind:** PRs #1887 and #1888 and PR #1894 edit tile_binning.glsl; start after them.

## PIC-23 Colour grading bake

P3, size S. Needs: nothing special. Issues: #1124, #1129.

**Baking the colour grading changes the picture, even with neutral settings.**

- **You notice:** A developer bakes a colour grade that looked right, and all dark splats turn lighter.
- **Where:** `gs/core/gaussian_data_color_grading.cpp:35`, `gs/core/gaussian_data_color_grading.cpp:103`, `gs/nodes/gaussian_splat_node_3d.cpp:3529`
- **Today:** The bake grades the stored colour value, which is centred on 0, so in splats with the linear encoding every colour below mid-grey is negative. apply_color_grading_cpu() cuts negatives off and turns the contrast around 0.5, while the live grade works on the shown colour. Only nodes filled with set_splat_data() can bake; nodes with only a splat_asset refuse it.
- **Do:** Convert the stored value to the shown colour, grade it, and convert it back. Handle both colour encodings, or refuse the bake for the one that is not handled. Document that only the base colour is baked, not the view-dependent part.
- **Done when:** A unit test with a stored value of -0.3 in the linear encoding and an enabled but neutral grade leaves the value unchanged; today it becomes 0.
- **Mind:** Today this shows only with negative spherical harmonics values passed to set_splat_data(). Once PIC-02 is done it affects every scripted splat, so do it in the same PR.

## PIC-24 Orthographic picture test

P3, size S. Needs: real GPU. Issues: #1156.

**Orthographic cameras: the splat size is fixed in the shader, only a picture test is missing.**

- **You notice:** Splats in the editor's top, front and side views should now have the right size at every distance, but no test proves it.
- **Where:** `gs/shaders/tile_binning.glsl:737`, `gs/shaders/tile_binning.glsl:762`, `gs/tests/test_view_transform.h:636`, `tests/runtime/test_hlod_resident_main_view.gd:202`
- **Today:** project_gaussian_2d() has an orthographic branch without division by depth. The CPU test says that the rendered size still needs a GPU check. The runtime test for an orthographic view only asks that some pixels are black and some are not.
- **Do:** Add one GPU case: two equal splats at depth 20 and 40 under an orthographic camera, drawn at two zoom levels, one of them with a view height above 1080 units. Then close the issue.
- **Done when:** A test finds that both splats cover the same number of pixels within a small tolerance and that the large zoom level is not empty, and it fails when the orthographic branch is switched off; no such test exists today.

## PIC-25 Debug views and counters that say nothing

P3, size S. Needs: real GPU. Issues: #1646.

### The depth debug view shows almost one flat colour

- **You notice:** A developer who turns on the depth preview to look at sorting or occlusion sees no usable depth.
- **Where:** `gs/shaders/includes/tile_raster_common.glsl:977`, `gs/shaders/tile_rasterizer_compute.glsl:377`, `gs/shaders/tile_binning.glsl:759`
- **Today:** The stored depth is already scaled to 0..1 between near and far. Both debug branches subtract near and divide by (far - near) again, so with far = 4000 the result is at most about 0.00025. Read from code, not rendered.
- **Do:** Use depth_out directly in both shaders. With a far plane of 4000 m near content still looks flat, so consider a logarithmic scale or the depth range of the visible splats.
- **Done when:** With DEBUG_PREVIEW_DEPTH, near = 0.1 and far = 100, splats at 10 m and 80 m have clearly different colours; by calculation they look the same today.
- **Mind:** The PR #1895 edits both raster shader files.

### A published error counter is always zero because nothing ever counts

- **You notice:** A developer reads raster_reject_gaussian_idx_oob = 0 as no bad index, but it means not checked.
- **Where:** `gs/shaders/includes/tile_raster_common.glsl:899`, `gs/shaders/includes/tile_raster_common.glsl:322`, `gs/renderer/render_diagnostics_orchestrator.cpp:760`, `gs/tests/tile_renderer_regression_test.cpp:518`, `tests/examples/godot/test_project/scripts/benchmark_metrics.gd:90`
- **Today:** The shaders only add a local count that no line increases. The value is still published in the render statistics, and a regression test checks that it is 0, which cannot fail.
- **Do:** Remove the counter from the statistics, the tests and the benchmark script; if the layout of the shader block should stay, rename the field to unused. The other choice is to restore the bound check in the statistics build. Write the choice into #1646.
- **Done when:** The key is gone from the render statistics, or a test that feeds a bad index sees the counter rise; neither is true today.
- **Mind:** PR #1774 also edits render_diagnostics_orchestrator.cpp.

## PIC-26 GPU binding sets built every frame

P3, size M. Needs: real GPU. Issues: #1184.

**The renderer creates and frees the same GPU binding sets in every frame.**

- **You notice:** It costs a little CPU time in every frame; on a weak CPU it may add small frame time jumps.
- **Where:** `gs/renderer/gpu_sorter.cpp:3244`, `gs/renderer/gpu_sorter.cpp:3269`, `gs/interfaces/gpu_sorting_pipeline.cpp:1919`, `gs/renderer/tile_render_resolve.cpp:597`, `gs/renderer/tile_render_prefix_scan.cpp:819`
- **Today:** Every indirect sort builds the sets for the older kernels and one for the dispatch, and on the newer path eight more, about 15 in all. The older sets are built even when the newer path is taken. #1184 estimated 0.3 to 0.8 ms per frame before the newer sort existed; the cost today is not measured.
- **Do:** Keep the sets and rebuild them only when one of their buffers changes or the device changes. Build the older sets only when the older path runs. Update the list in #1184.
- **Done when:** A test counts the uniform_set_create calls of the sorter over ten frames without a reallocation and finds 0 after warm-up; today it is about 15 per sort.

## PIC-27 Leftovers in the engine shadow code

P3, size S. Needs: real GPU. Issues: #827.

### An unused shadow path for lamps is still in Godot's renderer file

- **You notice:** Nobody notices this in a game; it makes merging new Godot versions harder and misleads readers of the shadow code.
- **Where:** `servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:1811`, `servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:233`, `servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:214`, `gs/renderer/gaussian_splat_renderer.cpp:2549`, `gs/renderer/gaussian_splat_renderer.cpp:1736`
- **Today:** The block at line 1811 calls only renderers off the HLOD route, and for those render_shadow_depth_map() writes nothing outside a test switch. _gaussian_shadow_finalize_omni_cube() has this block as its only caller. _blit_shadow_depth() is called only from that test switch but is in every build.
- **Do:** Remove the block, the CANONICAL value and the finalize function, and check that refused cube lamps are still counted in shadow_route_not_hlod_passes. Put the body of the blit under TESTS_ENABLED or remove it with its test in tests/test_shadow_pass_isolation.h. Do not put class members in gaussian_splat_renderer.h behind TESTS_ENABLED, because files in servers/ see that header with another setting (#827).
- **Done when:** A search for CANONICAL in render_forward_clustered.cpp finds nothing (today it finds two places), and tests/runtime/test_splat_omni_shadow_faces.gd still passes on a GPU.
- **Mind:** The PR #1895 edits render_forward_clustered.cpp elsewhere; PR #1884 edits gaussian_splat_renderer.h.

### A leftover shadow debug line is printed as a warning in every build

- **You notice:** Every game in which a splat casts a shadow logs one warning with internal numbers that names no problem.
- **Where:** `servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp:1776`
- **Today:** The shadow code calls WARN_PRINT_ONCE with [GS Shadow Diag] and four counters as soon as there is a splat shadow caster. It is not limited to debug builds.
- **Do:** Delete the statement.
- **Done when:** A search for GS Shadow Diag in servers/ finds nothing, and a run with a splat shadow prints no such warning; today it does.
- **Mind:** The PR #1895 edits the same file elsewhere and keeps this line.

## PIC-28 Second lighting mode that nothing uses

P3, size S. Needs: decision of the owner. Issues: #531, #1083.

**The second lighting mode for splats cannot be reached by any drawing path.**

- **You notice:** Nobody notices today; the unused shader code can rot unseen.
- **Where:** `gs/renderer/tile_render_types.h:998`, `gs/renderer/tile_render_types.h:830`, `gs/shaders/tile_resolve.glsl:267`, `gs/renderer/render_pipeline_stages.cpp:2384`
- **Today:** apply_lighting_to_render_params() always sets mode 1, and no drawing path uses mode 0. Mode 0 has known faults (dark outlines, no shadow bias) and is kept only for the evaluation in #1083.
- **Do:** Ask the owner once: delete mode 0, or keep it for the evaluation in #1083. Do not add a user setting for a mode with known wrong pictures. Ask the owner to close #531 in favour of #1083.
- **Done when:** Only one issue about the lighting modes is open, and either mode 0 is gone from tile_resolve.glsl with unchanged pictures or a test draws with it; today two issues are open and no path draws with it.
- **Mind:** PR #1887 and PR #1894 edit tile_resolve.glsl.
