# Large Worlds (HLOD)

_Last verified: 2026-12-05, against `177ccabbf13`._

!!! info "Scope"
    For users who want to render splat worlds that are too large to draw in full every frame,
    or too large to hold in memory. It explains the concepts and the limits. Class and setting
    details are in the [API reference](../api/index.md) and the
    [project settings reference](../reference/project-settings.md).

godotGS draws large splat worlds with a **hierarchical level of detail (HLOD) tree**. The leaves
of the tree hold the original splats. Each interior node holds a coarser, merged version of
everything below it. Every frame the renderer picks a **cut** through the tree: near the camera
it draws leaves, farther away it draws coarser nodes, so the number of splats drawn follows what
the view can resolve, not the size of the world.

## One route

Since the [one-route decision](../architecture/adr-one-route-many-producers.md), worlds and
objects share one render route. A world's cut and the scene's `GaussianSplatNode3D` objects
become rows of the same bundle, so they are sorted and rasterized together in one frame, with
meshes and lights.

```mermaid
flowchart LR
    W["GaussianSplatWorld3D<br/>world with an HLOD tree"] --> C["Cut per view<br/>by screen-space error"]
    C --> S["Node streaming<br/>GPU atlas under a budget"]
    S --> B["One bundle<br/>world row + object rows"]
    O["GaussianSplatNode3D<br/>objects"] --> B
    B --> SO["Sort"] --> R["Tile raster"] --> CO["Composite into<br/>the Forward+ frame"]
    B --> L["Directional light views<br/>splat shadows"]
```

## How a world gets onto the HLOD route

A `GaussianSplatWorld3D` takes the HLOD route by default when its world can carry an HLOD
snapshot. No project setting needs to change. There are three ways to get there:

| World | What happens |
| --- | --- |
| A world with an HLOD tree over a payload in memory | Takes the HLOD route. Bake the tree with `GaussianSplatWorld.bake_hlod()`. |
| A **paged** world (version 4 package) | Takes the HLOD route and reads node payloads from the file on demand, so the world does not have to fit in memory. Write one from a baked world with `GaussianSplatWorld.save_hlod_paged()`. |
| A world in memory **without** a tree | Gets an automatic tree when it is submitted, if it fits a fixed budget (300,000 source splats, 1 GiB of bake memory, 5 s). Over the budget, the world keeps its old route and reports why. Bake larger worlds offline. |

A streamed world without a tree (an uncompressed `.gsplatworld` read from disk) does not take
the HLOD route yet: it stays on the older [chunk-streaming route](streaming.md), which is
scheduled for removal.

The project setting `rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled` (on by default)
is the opt-out.

### Example: bake and save a paged world

```gdscript
@tool
extends EditorScript

func _run() -> void:
	var world: GaussianSplatWorld = load("res://worlds/city.gsplatworld")
	if world.bake_hlod() != OK or not world.has_hlod_tree():
		push_error("HLOD bake failed")
		return
	print(world.get_hlod_info())
	if world.save_hlod_paged("res://worlds/city_paged.gsplatworld") != OK:
		push_error("Paged save failed")
```

Assign the paged file to the `world` property of a `GaussianSplatWorld3D`. To bake worlds that
do not fit in memory, the module has an out-of-core builder for plain GSQ worlds
(`GaussianSplatHlodAutoTree`) and an offline bake script
(`scripts/bake_gsplatworld_offline.py`); see their class documentation.

## Tuning and diagnostics

| What | Where |
| --- | --- |
| Detail threshold | `quality/hlod_tau_px` on `GaussianSplatWorld3D`. `0` uses the project setting `rendering/gaussian_splatting/lod/hlod_tau_px` (default `1` pixel). `quality/lod_bias` scales it. |
| Level transitions | Cross-fade between levels, on by default: `rendering/gaussian_splatting/lod/hlod_crossfade_enabled`. |
| Why a world is or is not on the route | `get_render_stats()["hlod_reason"]` on the renderer. Each refusal key and its owner is listed in [`hlod_refusal_owners.json`](../reference/hlod_refusal_owners.json). |
| See the levels | `debug/show_hlod_level_tint` on `GaussianSplatRenderer` tints each splat by the level of the node that drew it: leaf green, then blue, yellow, orange, red, and purple for level 5 and above. Off by default. |

## Limits

- **This is an alpha route.** Its admission limits and diagnostics describe a bounded route,
  not a guaranteed large-world capacity. A view the route refuses draws no world splats and
  reports its reason; there is no fallback copy.
- **Transforms:** a world is placed only by a rigid transform with a positive uniform scale.
  Non-uniform scale, shear and reflections are refused (`hlod_world_transform_unsupported`).
- **Shadows:** splats cast shadows only for directional lights. Spot and omni lights are
  refused. Splats still receive shadows from meshes.
- **XR and other multiview viewports** are refused: no splats are drawn there.
- **Painterly** is refused everywhere; see
  [Known Public Alpha Limitations](../development/known-public-alpha-limitations.md).
- **Performance** on this route has not been published yet. The
  [Performance Dashboard](../performance/index.md) shows a historical capture from before the
  one-route rewrite.

## Design records

- [Hierarchical LOD for Streamed Worlds](../architecture/adr-hlod-streaming.md)
- [Worlds Beyond VRAM](../architecture/adr-beyond-vram-worlds.md)
- [One Route, Many Demand Producers](../architecture/adr-one-route-many-producers.md)
- [Dynamics on HLOD](../architecture/adr-dynamics-on-hlod.md)
