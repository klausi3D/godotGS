# Lighting System Architecture

This document explains how lighting and shadow controls flow from settings and node state into GPU parameters and shader execution.

## Canonical Sources

- Lighting defaults and renderer integration: [../../modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp](../../modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp)
- Lighting/shadow parameter assembly in stage setup: [../../modules/gaussian_splatting/renderer/render_pipeline_stages.cpp](../../modules/gaussian_splatting/renderer/render_pipeline_stages.cpp)
- GPU param packing (`TileRenderParamsGPU`): [../../modules/gaussian_splatting/renderer/tile_render_stages.cpp](../../modules/gaussian_splatting/renderer/tile_render_stages.cpp)
- GPU param layout contract: [../../modules/gaussian_splatting/renderer/gaussian_gpu_layout.h](../../modules/gaussian_splatting/renderer/gaussian_gpu_layout.h)
- Lighting bridge and shadow sampling shaders: [../../modules/gaussian_splatting/shaders/includes/gs_lighting_bridge.glsl](../../modules/gaussian_splatting/shaders/includes/gs_lighting_bridge.glsl), [../../modules/gaussian_splatting/shaders/includes/gs_lighting_common.glsl](../../modules/gaussian_splatting/shaders/includes/gs_lighting_common.glsl), [../../modules/gaussian_splatting/shaders/includes/gs_directional_shadow.glsl](../../modules/gaussian_splatting/shaders/includes/gs_directional_shadow.glsl)
- Resolve pass shader: [../../modules/gaussian_splatting/shaders/tile_resolve.glsl](../../modules/gaussian_splatting/shaders/tile_resolve.glsl)

## Control Surfaces

### Project Settings (Global)

Primary global lighting controls are initialized under `rendering/gaussian_splatting/lighting/*`:

- `direct_light_scale`
- `indirect_sh_scale`
- `shadow_strength`
- `shadow_receiver_bias_scale`
- `shadow_receiver_bias_min`
- `shadow_receiver_bias_max`

`GaussianSplatManager::initialize_module()` registers all six defaults before a renderer is needed. The values are read through `gs::settings::get_lighting_settings()` in [gs_project_settings.h](../../modules/gaussian_splatting/core/gs_project_settings.h).

### Node Controls (Per-Node)

Node-level controls that directly affect lighting/shadow-related behavior:

- `rendering/cast_shadow`
- `rendering/color_grading`
- `rendering/wind_*` override controls for animation deformation inputs

Source: [../../modules/gaussian_splatting/nodes/gaussian_splat_node_3d.cpp](../../modules/gaussian_splatting/nodes/gaussian_splat_node_3d.cpp)

## Data Flow: CPU to GPU

1. The raster stage in `render_pipeline_stages.cpp` (`RenderPipelineStages::RasterStage`) fills the lighting, shadow and cluster fields of `TileRenderParams` through the shared applier `apply_lighting_to_render_params()` in [tile_render_types.h](../../modules/gaussian_splatting/renderer/tile_render_types.h). It takes the settings from `gs::settings::get_lighting_settings()` plus the gathered scene-lighting inputs (#851).
2. `tile_render_stages.cpp` packs these values into `TileRenderParamsGPU`.
3. `gaussian_gpu_layout.h` defines the authoritative memory layout and semantic fields: `lighting_config`, `shadow_strength`, `shadow_bias_config`, `lighting_mode`, and `light_counts`.
4. The binning and resolve shaders consume these fields.

## Direct Lighting Path

Production direct lighting is per splat and runs in the binning pass,
[tile_binning.glsl](../../modules/gaussian_splatting/shaders/tile_binning.glsl). Each splat is lit
at its own position, using scene data, light buffers, shadow helpers and a radius-scaled receiver
bias. The result is baked into the splat colour before resolve.

The shading normal of a splat is its stored normal, in object space, turned by the instance only. A zero normal means that
the source has none; the pass then takes the splat's thinnest axis, turned by the splat and the instance. A round splat has
no thinnest axis and takes Y, so a light from above reaches it and a light from the side does not. Loaders must
store zero, never a constant direction, for a source without normals (#1862).

`lighting_mode.x` (`direct_lighting_mode`) selects which pass adds direct light. The two passes
own disjoint modes, and there is no "both" mode:

- `1`: per-splat. The binning pass bakes direct light and the resolve pass adds none. This is the
  only mode any route uses: `apply_lighting_to_render_params()` always writes
  `direct_lighting_mode = 1`. One dormant caller does not call the applier:
  `TileRasterizer::render` leaves the struct default `0`. It has no caller: its only caller,
  `PainterlyRenderer::render`, was deleted with the screen-space painterly pass (#1611).
  Painterly is refused and draws through the raster stage above.
- `0`: resolve-time. [tile_resolve.glsl](../../modules/gaussian_splatting/shaders/tile_resolve.glsl)
  adds direct light per pixel and binning bakes none. No route selects this mode since #1078, and
  it has known defects. It lights at the blended depth and normal, which gives black silhouette
  contours, it has no shadow input because its receiver bias is fixed at 0, and it still adds linear
  light to the display-encoded colour (#1861 fixed only mode 1). It is kept only
  for evaluation against mode 1 (#1083). `0` is also the struct default of
  `TileRenderParams::direct_lighting_mode`, which is why the applier writes the mode explicitly.

Field semantics are defined on `TileRenderParamsGPU::lighting_mode` in
[gaussian_gpu_layout.h](../../modules/gaussian_splatting/renderer/gaussian_gpu_layout.h), and
mirrored in `shaders/includes/gs_render_params.glsl`. The
[resolve-mode lighting redesign spec](resolve_lighting_redesign_spec.md) targets mode 0, which
production does not run.

## Light in linear space

A splat's colour is display-encoded (sRGB), because the training blends splats like that, and they keep blending like that. Light
is linear. Since [#1861](https://github.com/klausi3D/godotGS/issues/1861) the binning pass brings the two together the way a
mesh material does (`gs_light_splat()` in `tile_binning.glsl`):

```text
own colour = indirect_sh_scale * graded and tinted colour                        (encoded)
albedo     = to_linear(graded and tinted colour, clamped to 0..1)
light      = direct_light_scale * direct(albedo) + ambient * albedo * weight + to_linear(region emission)
result     = to_encoded(to_linear(own colour) * (1 - removed by shadows) + light)
```

- **A splat that gets no light and no shadow skips this.** Its colour keeps every bit, so an unlit scene looks exactly as before.
- **Compared with a mesh.** With `direct_light_scale` 1 and `indirect_sh_scale` 0 a splat wall shows the light alone. It agrees
  with a matt mesh (no specular) of the same colour within 4/255 per channel, for a sun, omni and spot lamps and flat ambient
  light, from energy 0.25 until white. `tests/runtime/test_splat_light_linear.gd` measures it.
  Splats have no specular highlight; on a mesh with roughness 1 and Godot's default specular it is up to 2 % of the picture
  value. A splat has one light for its whole area, the light of its centre.
- **The defaults add the whole light.** `direct_light_scale` and `indirect_sh_scale` are 1, so a splat shows its captured colour
  plus what a mesh would get. Up to #1861 `direct_light_scale` was 0.5. In the test room GS-ROOM-1 the light of a lamp on a splat
  wall and the shadow of a character match the mesh with 1 and miss the limits of the room with 0.5. A scan already contains the
  light of its capture; set a lower value if your lights make it too bright.

| Captured colour | Facing a sun of energy 0.5 | 1 | 2 | White from energy |
| --- | --- | --- | --- | --- |
| 0.5 | 0.60 (was 0.63) | 0.69 (was 0.75) | 0.82 (was 1) | 3.7 (was 2) |
| 0.8 | 0.96 (was 1) | 1 (was 1) | 1 (was 1) | 0.66 (was 0.5) |

"Was" is the picture before #1861 with its default of 0.5.

- **The captured colour is not an albedo.** It is the albedo times the light of the capture, seen from the current direction.
  The shader has nothing better, so it takes that colour as the albedo. A part of the scan that was in shade gets less added
  light than its material would, and a coloured light of the capture stays in the added light. The error is as large as the
  light of the capture was uneven; an overcast capture suits relighting best.
- **Order.** Colour grading and tint act first, on the encoded colour, so lights shine on the graded colour. `indirect_sh_scale`
  scales the encoded colour, too: 0.5 leaves about a fifth of the light. Both are unchanged, because they also shape unlit
  scenes.
- **Region emission** (`set_emissive()`) is a colour like the emission of a mesh material: it is decoded to linear and added last. On
  a black splat the picture shows exactly that colour. On other splats it adds less than before, when it was added to the
  encoded colour.
- **Large splats** take the sun's shadow per pixel. The two end colours are stored in linear light, and the raster encodes
  their mix, so the soft edge of a shadow follows the same rule as light and shadow around it.

### Splats stop at white

One splat may be brighter than 1, up to the limit of its packed colour. The picture of all splats may not: the raster writes
RGBA8, and the composite decodes that to at most 1.0 in the scene buffer. A mesh writes to the same RGBA16F scene buffer without
that limit. With the linear tonemapper both end at white. With another tonemapper a mesh above 1.0 still gets brighter: under a
sun of energy 8 and the Filmic tonemapper with white 6, the mesh of the test reaches 0.99 and the splats stay at 0.83. For the
same reason glow finds more in the mesh. Raising the limit needs an RGBA16F raster and resolve target (8 instead of 4 bytes per
pixel), a second variant of the compute raster, which writes only RGBA8, and a composite that decodes above 1. That is a
change of its own.

## Clustered vs Unclustered Lights

Cluster usage is determined by cluster buffer/config availability and `light_counts.z` semantics in GPU params.

- Cluster decision helper in shader: `gs_use_clustered_lights()` in [../../modules/gaussian_splatting/shaders/includes/gs_lighting_common.glsl](../../modules/gaussian_splatting/shaders/includes/gs_lighting_common.glsl)
- Debug override (force unclustered): [../../modules/gaussian_splatting/renderer/gpu_debug_utils.h](../../modules/gaussian_splatting/renderer/gpu_debug_utils.h)

## Shadow System

### Runtime Shadow Sampling

Shadow factors are computed per light type in [../../modules/gaussian_splatting/shaders/includes/gs_directional_shadow.glsl](../../modules/gaussian_splatting/shaders/includes/gs_directional_shadow.glsl):

- directional: `gs_directional_shadow`
- omni: `gs_omni_shadow_factor`
- spot: `gs_spot_shadow_factor`

A `SubViewport` has a shadow map of 2048 for omni and spot lights by default and the main window one of 4096, so the edges
of lamp shadows can differ a little between them, on splats as on meshes, until `positional_shadow_atlas_size` is the same.

### Shadows on the captured colour

A splat already carries the light of its capture in its colour. A shadow in the scene therefore has to do two things: hold
back the light that Godot adds, and take away the part of the captured colour that stands for the same light. How large that
part is, nobody knows: a scan does not say how much of its light came from the sun. The shader uses this model
([#1860](https://github.com/klausi3D/godotGS/issues/1860)):

```text
light share   = clamp(strongest channel of (linear light colour * energy) / 0.5, 0, 1)
removed       = shadow_strength * max over all lights of (shadow * attenuation * light share)
captured part = captured colour * (1 - removed)      (in linear light)
```

`light share` is `gs_captured_light_share()`, and `shadow` is 0 in the light and 1 in full shadow, times the light's shadow
opacity. In words:

- **Energy 0.5 is the reference** (`GS_CAPTURED_LIGHT_REFERENCE_ENERGY`). From there on, a full shadow of a white sun removes
  all captured colour. Below it, the shadow gets lighter in proportion: half at energy 0.25, a fifth at 0.1, nothing at 0. There
  is no step. The number is a choice and not a measurement: 0.5 is the weakest sun that the project's own shadow tests are
  set up with. The quick-start scene has Godot's default of 1 and the starter template 2, so all of them look as they did
  before this rule.
- **Energy means brightness on screen.** The value is the light's colour times its energy as Godot hands it to the shaders:
  after the camera's exposure and the light's distance fade. With physical light units it is the exposed brightness of a white
  surface that faces the light. Godot's default sun of 100,000 lux has 1.04 there with the default physical camera.
- **Colour counts by its strongest channel, in linear light.** A warm sun with one channel at 1 counts like a white one. A
  darker colour counts like less energy, and by more than its value in the inspector suggests: grey 0.8 counts as 0.6 and grey
  0.5 as 0.21. A sun of energy 0.5 and grey 0.8 therefore removes 60 %, and one of energy 1 still removes everything. A black
  light removes nothing.
- **Lamps** also lose their share with distance, and spot lights towards their rim. Above the reference their reach does not
  grow.
- **Several lights do not add up.** The light that would remove the most decides. A weaker light in the same place changes
  nothing, and no combination removes more than the captured colour. Two lights of energy 0.25 in the same place remove
  half, not everything.
- **A negative light** was not in the capture. It darkens where it shines, and its shadow removes nothing.
- `direct_light_scale` scales only the light that Godot adds, not the share. With `direct_light_scale` at 0 a sun
  still puts shadows on a scan, without lighting it a second time.

What a shadow removes of the captured colour is replaced by the environment's flat ambient colour, with the same weight
([#1055](https://github.com/klausi3D/godotGS/issues/1055); sky ambient is open in
[#1061](https://github.com/klausi3D/godotGS/issues/1061)). Large splats take the shadow of a single sun per pixel, between a
lit and a dark colour. Both follow the same rule: the lit one with the lamps alone, the dark one with the full shadow of the
sun as well. So a lamp never switches the per-pixel shadow on or off, and the edge of the sun's shadow does not jump when a
lamp beside it fades to 0. Since #1861 the removal works in linear light: half of a captured 0.7 shows as 0.51 and not as 0.35.

When the sun does not use the grid, large flat world splats can use it for one OmniLight3D shadow. Among the
shadow-casting omni lights reaching each splat after cluster and layer checks, the strongest by peak colour magnitude
times attenuation and shadow opacity wins. The other lights keep their centre contributions. Each of the 5×5 samples
projects onto the splat plane and reads the corresponding hemisphere of the shadow atlas. The grid interpolates
visibility with the attenuation and unshadowed direct lighting of the centre. If a sample lies beyond the lamp's
reach, the splat retains its centre sample so the unlit point cannot turn into a bright edge. It also keeps the
centre sample if another shadow removes some captured colour but less than the selected lamp can remove in full
shadow. Interpolating the two colours would then make partial shadows too dark. Objects, unsuitable
projections and exhausted grid space also retain the centre sample. The separate `shadow-poses` command of
GS-ROOM-1 compares a moving mesh caster against mesh receivers in the same places.

The numbers of this rule are tested on the shader source in `tests/ci/test_shader_host_numerics.py`, and the image in
`tests/runtime/test_splat_shadow_light_energy.gd`.

### Directional Shadow Atlas Path

Every splat shadow pass enters `GaussianSplatRenderer::render_shadow_depth_map`. A renderer that owns an HLOD
shadow route draws real casters (next section). Any other renderer casts no splat shadow: there is no canonical shadow
pass (one-route ADR section 12.7.2, path (a), deleted in one-route PR-2).

Source: [../../modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp](../../modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp)

**Off the HLOD route, explicit and counted (one-route PR-2).** Until PR-2 the canonical routes ran the colour pipeline for each light view, rastered no caster and failed closed with `SHADOW_SKIP_NO_CASTER_RASTERED` (#1089, #1095 slice 1: before that guard the pass copied the main camera's splat depth into every atlas rect). That pass is gone. A renderer without an HLOD shadow route now refuses every pass without running a pipeline: route label `SHADOW_SKIP_ROUTE_NOT_HLOD:<cause>`, render stats `shadow_route_not_hlod_passes` (cumulative) and `shadow_route_not_hlod_reason`, per-light refusal `shadow_caster_route_not_hlod`, and one warning per cause. It writes nothing, for every light type; an omni cube light's cubemap is re-copied into the atlas only if a splat was written for that light. The causes are the keys of `GaussianSplatRenderer::_hlod_shadow_route_refusal()`; each has an owner in [hlod_refusal_owners.json](../reference/hlod_refusal_owners.json). Splats still receive shadows.

### HLOD route: splat shadow casters (#1095, #1163)

A renderer that owns an HLOD world submission never runs the colour pipeline for a light view. Its shadow passes draw real casters instead (`GaussianSplatRenderer::_render_hlod_shadow_casters`, [gs_shadow_caster.cpp](../../modules/gaussian_splatting/renderer/gs_shadow_caster.cpp), [gs_shadow_caster.glsl](../../modules/gaussian_splatting/shaders/gs_shadow_caster.glsl), planning in [hlod_shadow_caster_plan.h](../../modules/gaussian_splatting/renderer/hlod_shadow_caster_plan.h)):

- **What casts (light-view demand, one-route ADR §12.7, PR-4):** a list formed for the light views, never copied from the main view's object records ([hlod_shadow_light_view.h](../../modules/gaussian_splatting/renderer/hlod_shadow_light_view.h)). Its world part is the world records of the last active main view's cut; the world cut per light is PR-5. Its object part is every node instance of the current bundle rows whose `cast_shadow` is on, resident whole and listed whole, whether or not the main view drew it, so an object outside the camera frustum but inside a light's view shadows the receivers the camera sees. A `GaussianSplatNode3D` outside the camera frustum keeps its HLOD row for this: the node's own CPU camera cull is a separate director flag (`frustum_culled`, set by `set_instance_frustum_culled`), which the HLOD rows and caster keys ignore and every other consumer still applies (`visible && !frustum_culled`, the visibility from before the split). The main view's object demand runs its own frustum test whatever the renderer's GPU-culler setting, so the main view draws only the objects in its frustum, as before. The instance region already holds every registered asset, so keeping the rows costs no extra resident bytes. Forward+ renders a frame's shadow passes before its GS main view, so the world records and the anchor are the previous main view's; object positions come from the current rows. Each view's list is culled to the records that can reach it (per-row wind and effector margins included, so a swaying off-screen caster keeps its reach). Then the **per-light-view caps** admit the reaching objects whole, nearest the camera first: at most 1024 objects and at most the view splat cap of one main view. Every refused object is counted: `shadow_caster_light_view_objects_refused` and `shadow_caster_light_view_splats_refused` per frame, and `shadow_caster_total_light_view_objects_refused` over the lifetime. A view whose reaching casters are all refused draws nothing and refuses with `shadow_caster_light_view_cap_exceeded`. `shadow_caster_light_view_objects` counts the admitted objects, `shadow_caster_light_view_objects_off_main` the admitted objects the main view did not draw, and `shadow_caster_source` is `hlod_light_view_demand`. A test-only control, `GODOTGS_TEST_SHADOW_CASTERS_MAIN_VIEW_ONLY=1`, restores the old main-view list (`hlod_main_view_draw_list`); `GODOTGS_TEST_SHADOW_LIGHT_VIEW_MAX_OBJECTS` lowers the object cap. **Off-screen route (owner decision 34):** the camera cull names only on-screen splat instances, and a `GaussianSplatNode3D` outside the camera frustum hides its RenderingServer instance, so the camera list alone gave a renderer with no on-screen caster no shadow pass. The scene cull therefore also hands `render_scene()` every shadow-casting splat slot of the scenario being drawn (`GaussianSplatStorage::gaussian_get_shadow_casters()`, matched by the renderer's World3D scenario), and `renderer_scene_render_rd.cpp` appends, after the camera's, each HLOD shadow renderer that no on-screen caster brought (`RenderDataRD::gaussian_shadow_offscreen_begin`). The camera's renderers and their order are unchanged, so a scene with an on-screen caster gets the same passes as before; renderers off the HLOD route are not added. The positional-light refresh indexes the same slots after the camera's. An off-screen-only pass draws what reaches its view; a view whose own list proves that no casting row reaches it is skipped, neither cast nor refused. Per RenderingServer frame (`shadow_offscreen_frame`) the renderer reports `shadow_offscreen_passes`, `shadow_offscreen_passes_cast` and `shadow_offscreen_passes_no_reach`, and the lifetime totals `shadow_offscreen_total_passes*`; the remaining off-screen passes refused and are in `shadow_caster_passes_refused`. Such a renderer may draw no main view, so its pass uses the last main view's records and bundle. A frustum flip therefore no longer changes the HLOD asset generation: it bumps the row generation and the canonical consumers' own asset generation (`InstanceStore::canonical_asset_generation()`, which also follows every asset change), so a camera pan rebuilds no bundle and the canonical caches invalidate exactly as before. What still needs a main view (#1577): an asset that has to be packed, because it was added or edited while no splat instance of the renderer is on screen, and a renderer that never had a main view. An asset that was removed, hidden or shown again does not, as long as all that is left is packed already: the pass takes the new rows itself (#2048, `keep_hlod_instance_region()`). The other passes are handed and refused with their reason (counted in `shadow_caster_passes_refused`; `shadow_caster_no_active_hlod_view` without any main view), never drawn from a stale bundle beyond the one frame that follows the change. **While objects have to be packed** (a new or edited asset, or another detail): the publication that packs them runs after the shadow passes of its frame, so in that frame the passes cast from the accepted bundle, which is still whole, and do not latch its rows (`hold_hlod_shadow_bundle()`). Only an object that is visible and casts now does so; a new one casts from the next frame on. Every other pending rebuild, such as another world or a changed grading, still refuses the passes of its frame (#1545). The test-only control `GODOTGS_TEST_SHADOW_OFFSCREEN_PASS_DISABLED=1` restores the old behaviour (the pass is handed and counted, then nothing is drawn or recorded).
- **How:** one instanced, depth-only quad per splat, drawn into the atlas rect Godot hands the pass with Godot's own clip transform and depth convention (`set_depth_correction(!flip_y)` with the pass's `flip_y`, which is `true` for directional passes exactly as Godot hands its mesh casters; reverse-Z; `GREATER_OR_EQUAL` against the mesh casters already there) and the pancake clamp. A fragment occludes where the Gaussian's alpha reaches 0.5; its depth follows the Gaussian's mean depth across the footprint, so a tilted sheet does not shadow itself. No sort, no blit. Mesh receivers sample it unchanged; splat receivers already sample the atlas in binning.
- **Light types:** directional cascades, spot lights and omni lights (cube faces) cast. A light view is a clip transform like any other: a perspective one uses the quotient rule for the footprint, and takes a splat only if its support reaches the view.
- **Refusals, explicit and counted:** an unknown light type or a projection that does not fit it (`shadow_caster_light_type_not_directional`, a name from before spot and omni lights), no active HLOD main view since the bundle was (re)built, a quantized payload whose bit depths the shared decode cannot read (`shadow_caster_quantized_payload_unsupported`), an empty list. A refused pass writes nothing. A supported quantized payload (8 to 16 bits for positions and scales) casts through the caster's quantized variant, which decodes it with `shaders/includes/quantization_dequant.glsl` exactly as the depth pass does (A7b, #1593); `shadow_caster_quantized_passes` counts those cast passes. Forward+ passes the explicit RS light type; orthogonality alone does not establish directional eligibility. Dual-paraboloid omni passes are refused (`shadow_caster_omni_paraboloid_unsupported`). Direct legacy hook callers without a type retain projection-based inference.
- **Observable:** `get_render_stats()` reports `shadow_caster_frame`, `shadow_casters_rastered` (splats submitted to the light-view draws of that frame, summed over cascades; a CPU count, not a fragment count), `shadow_caster_passes_cast`, `shadow_caster_passes_refused` and `shadow_caster_last_refusal`.
- **Per light face (one-route ADR §12.7, PR-3):** a pass drawn from a per-view caster list (`renderer/hlod_shadow_face_cull.h`) reports the splats of its own listed records (`Geometry::splats`: the world node payload or the object chunk payload), not the whole list's casters. A view whose list holds only the placeholder record is **proven empty**: it still draws, so the face receives exactly the depth the whole list would give it, but it submits 0 casters, reports the route label `SHADOW_HLOD_FACE_PROVEN_EMPTY` and counts in `shadow_caster_faces_proven_empty` (per frame) and `shadow_caster_total_faces_proven_empty`. A whole-list pass keeps the full count. The light-level predicate is unchanged: a light whose every face is proven empty has 0 casters and still counts in `shadow_no_caster_rastered`. Known overstatement that remains: a streamed world node that is not yet resident counts its full payload, and records below `GS_HLOD_SHADOW_CASTER_MIN_FADE`, which the shader skips, are still counted.
- **Per-light accounting (#1313):** `shadow_casters_rastered_per_light` maps integer scene instance RID IDs (`Light3D.get_instance().get_id()`, the scene-cull `Instance::self`, distinct from the LightStorage instance RID) to integer caster totals across every shadow-hook route and early exit. Only successful atlas writes contribute casters; a refused light is present with zero, while a light with no pass is absent. `shadow_no_caster_rastered` counts lights whose total is zero, not individual refused passes. Entries reset on a change of `RSG::rasterizer->get_frame_number()`, advanced once by RenderingServer before viewport rendering and read on the same render thread. `shadow_light_frame` captures the renderer counter at the first identified pass in that RS frame (`-1` before any identified pass). On HLOD it equals `shadow_caster_frame`, or `frame_count - 1` for fresh data. On the canonical route it is the counter before the first identified shadow pass; subsequent shadow rasterization may advance that counter without resetting per-light entries. Accounting never changes rendering counters. Standalone calls without an RS compositor share reset key 0. Invalid RIDs from direct hook calls are ignored, including the frame stamp. Storage is capped at 256 distinct lights per frame; `shadow_light_overflow_passes` counts omitted passes for additional IDs, while already recorded lights continue accumulating. The existing scalar stays HLOD-only; with identified HLOD passes below the cap, its sum equals the per-light totals without 32-bit clamping.
- **Thread-safe publication and pass diagnostics:** the render-thread-only `LightFrameStats` publishes a plain value `Snapshot` after every hook exit, including refusals and early failures. `shadow_light_snapshot_mutex` protects publication and diagnostic-reader copies; readers iterate only their private copy after releasing the lock. The copy includes the renderer frame, overflow, zero-caster light count and all light entries (at most 256). `shadow_light_pass_kinds` maps the same scene-instance IDs to `type` (`directional`, `omni_cube`, `omni_paraboloid`, `spot`, or `unknown`), `passes`, `cast_passes` (successful writes), `ortho_passes` (actual orthographic projections), `no_caster_passes` (passes that submitted 0 casters, proven-empty faces included) and `proven_empty_passes` (successful passes whose view list proved the face empty). `no_caster_passes - proven_empty_passes` counts the faces that rastered nothing without that proof. It also exposes `last_pass` (Godot's last cascade/face/pass index), `light_type` and `omni_shadow_mode` (raw RS enums, `-1` if unspecified). A light observed with conflicting kinds is marked `unknown` for the rest of that frame. These diagnostics do not infer submission for cached or culled positional shadows.
- **GS-COMBINED-1:** the harness maps those IDs to `directional` and `omni_0` through `omni_3` for S1, preserving the scalar as `shadow_casters_rastered_total` and copying `shadow_light_pass_kinds` with its original scene-instance keys, and exports each named light's face outcomes as `shadow_light_faces`. S1 also fails with `value:shadow_face_dropped` when any face of a shadowed light rastered nothing without an empty-face proof, even if the light's other faces cast; a light whose every face is proven empty fails with `value:shadow_light_all_faces_proven_empty` next to the caster code. Missing lights stay absent in the record. After warm-up each lamp must redraw on all six faces when its roof moves and again when it returns. Only then may the verdict use that lamp's last drawing in a frame with no omni pass (#1424). It checks the current HLOD caster and pass totals against the named rows, so dropping both rows of a redraw cannot look like reuse. The sun must supply four cascades each frame. See [the S1 decision](adr-one-route-many-producers.md#93-assertions-every-frame-unless-stated).

## Current Constraint: Soft Shadows in Compute Path

`gs_lighting_bridge.glsl` provides compute-shader stand-ins for Godot's forward-lighting
specialization constants. Light-size (penumbra) soft shadows are disabled there:
`sc_use_light_soft_shadows()` returns `false`, and that is the switch that turns them off. The
filter sample counts are not zero. `sc_soft_shadow_samples()` and
`sc_directional_soft_shadow_samples()` return `4u`, to match Godot's `SHADOW_QUALITY_SOFT_LOW`
filtering. Only the penumbra sample counts (`sc_penumbra_shadow_samples()`,
`sc_directional_penumbra_shadow_samples()`) return `0u`. Projector lights are also unavailable
(`sc_use_light_projector()` returns `false`). This is a current design constraint, not a
documentation omission.

## Related Docs

- [Architecture overview](overview.md)
- [Render pipeline architecture](render-pipeline.md)
- [Project settings reference](../reference/project-settings.md)
- [Generated shader inventory](../api/shader_reference.md)
