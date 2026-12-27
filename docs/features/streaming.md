# Streaming

Large worlds are streamed by the HLOD route: it reads the parts of a world that the camera needs from the disk. How to
prepare such a world, its limits and its settings are on [Large Worlds (HLOD)](large-worlds.md).

The older chunk-streaming route, its script class `GaussianStreamingSystem` and `VRAMBudgetRegulator` are gone, without a
replacement. A script that used them to load data ahead can drop that code.

## Enabling streaming

Nothing has to be enabled. Put the `.gsplatworld` into the project and assign it to the `world` of a `GaussianSplatWorld3D`: the
editor imports it as a paged package, and the HLOD route reads it from the disk on demand. The memory limit is
`rendering/gaussian_splatting/hlod/route_vram_budget_mb` (0, the default, is the limit of the graphics card).

The `rendering/gaussian_splatting/streaming/` settings of the older route have no effect; a project that changed one gets a warning at startup.

A bare `GaussianSplatNode3D` never streams.

## Source residency model

| Source | In memory | Notes |
| --- | --- | --- |
| Imported `.gsplatworld` (paged package) | The tree, and the nodes that the camera needs | The format for large worlds. |
| Uncompressed `.gsplatworld` in the old format, loaded without the importer | Metadata only | **Not drawn.** Let the editor import the file, or write a package with `GaussianSplatWorld.bake_hlod()` and `save_hlod_paged()`. |
| Compressed `.gsplatworld`, loaded without the importer | Everything | The payload has no parts that could be read on their own. |
| `.gsplatcache` | Everything | Internal cache of the PLY importer, not a world format. |
| `.ply` / `.spz` in a `GaussianSplatNode3D` | Everything | Nodes are always resident. |

`GaussianSplatRenderer.get_render_stats()` (reach the renderer with `GaussianSplatWorld3D.get_renderer()`) names the reason in
`hlod_reason` when a world is not drawn.
