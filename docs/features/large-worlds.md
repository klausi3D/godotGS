# Large Worlds (HLOD)

_Last verified: 2026-12-22, against `c5baad248b1` with the out-of-core import option (2.2b)._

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
snapshot. No project setting needs to change.

| World | What happens |
| --- | --- |
| A world with an HLOD tree over a payload in memory | Takes the HLOD route. Bake the tree with `GaussianSplatWorld.bake_hlod()`. |
| A **paged** world (version 4 package) | Takes the HLOD route and reads node payloads from the file on demand, so the world does not have to fit in memory. Write one with `GaussianSplatWorld.save_hlod_paged()` (see the example below). The editor imports it unchanged. |
| A world in memory **without** a tree | Gets an automatic tree when it is submitted, if it fits a fixed budget (300,000 source splats, 1 GiB of bake memory, 5 s). Over the budget, the world keeps its old route and reports why. Bake larger worlds offline. |
| A world with an HLOD tree over a **file-backed** payload | Does **not** take the HLOD route. This is what the editor's import of a plain, uncompressed `.gsplatworld` produces: the importer bakes a tree, but the payload stays in the file. The world draws on the older [chunk-streaming route](streaming.md) without HLOD level of detail, and says so: `hlod_reason` is `hlod_file_backed_tree_needs_paged_bake`, the render stat `hlod_file_backed_tree_refusals_total` counts it, and the node warns once. Import it with the paged V4 option, or save it as a paged package, to take the route (see below). |

A streamed world without a tree (an uncompressed `.gsplatworld` read from disk without the
importer) does not take the HLOD route either: it stays on the chunk-streaming route, which is
scheduled for removal.

The project setting `rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled` (on by default)
is the opt-out.

### Import a world as a paged package

Select the `.gsplatworld` in the FileSystem dock, and in the Import dock set **Hlod > Output
Format** to **Paged V4 Package**, then click **Reimport**. The importer builds the HLOD tree and
writes a paged package instead of the streamable copy, so the world takes the HLOD route. The
default, **Streamable Copy**, is unchanged.

| Source | How it is built |
| --- | --- |
| Format version 3 without a tree, uncompressed or GSQ | Out of core, with bounded memory at any size. |
| Uncompressed version 3 with world metadata other than `regions`, `islands` and `gs_ply_semantics` | In memory, because the out-of-core builder would drop those keys. |
| With an HLOD tree, compressed, or version 1 | In memory. |
| GSQ with such other metadata keys | Refused with `paged_v4_metadata_not_carried` and the keys. |
| Version 3 without a tree that marks splats as islands | Refused with `paged_v4_islands_unsupported`; islands become separate files, which an import cannot ship. |
| Already a paged package | Copied unchanged. |

- The import metadata reads `output_format` `paged_v4` and `payload_mode` `paged_hlod`.
  `paged_v4_builder` is `out_of_core` or `in_memory`, with `paged_v4_in_memory_reason`.
- Every splat keeps all its values: opacity, colour, spherical harmonics, region and wind. The
  package holds them uncompressed, for a GSQ source too: compressing them again would round them a
  second time. A package from a GSQ world is therefore much larger than its source (1 million
  splats of SH degree 3: 49 MB source, 335 MB package; 58 MB if it were GSQ).
- If anything fails, the import fails with the cause and what to do in the error output. The
  previous import stays as it was, also after a crash. The importer never falls back to the
  streamable copy, and never writes the source.
- **Limits out of core.** `paged_v4_limits` in the import metadata states them: 4 GiB of reserved
  memory, a deadline of 30 minutes plus 400 microseconds per splat, and upper bounds for scratch
  and output that follow from the splat count. The free disk space is what really limits an import;
  the build stops while 64 MiB are still free. An import that runs into a limit names it; build
  such a world with `GaussianSplatHlodAutoTree.build()` and your own limits.
- **Duration.** The editor offers no way to cancel an import and shows no progress inside one file.
  Several worlds in one batch are built one after another.
- **Size limit in memory.** A source that is built in memory needs its HLOD snapshot to fit the
  route's CPU limit of 1 GiB. On a dev build, a synthetic world without higher-order SH imported at
  750,000 splats and was refused at 1,000,000 (`hlod_cpu_admission_limit`). Spherical harmonics
  lower the limit. Over it, export the world as version 3, uncompressed or GSQ, without a tree.
- **Cost**, measured on one workstation with SH degree 3 (heap is the Godot allocator's peak above
  its level before the import; disk is the peak next to the imported file, package included):

| Splats | Source | Built | Time | Heap | Disk |
| --- | --- | --- | --- | --- | --- |
| 300,000 | uncompressed | in memory | 1.9 s | 322 MB | not measured |
| 300,000 | uncompressed | out of core | 10.9 s | 107 MB | 189 MB |
| 300,000 | GSQ | out of core | 9.4 s | 106 MB | 194 MB |
| 1,000,000 | uncompressed, spatial order | out of core | 30.3 s | 272 MB | 349 MB |
| 1,000,000 | uncompressed, random order | out of core | 33.6 s | 312 MB | 618 MB |
| 1,000,000 | GSQ, random order | out of core | 30.8 s | 307 MB | 627 MB |

  Both builders write the same bytes for the same source, so the import uses one of them for all sizes.

### Example: turn an imported world into a paged world with a script

The same in an `EditorScript`, after importing the plain world with the default option:

```gdscript
@tool
extends EditorScript

func _run() -> void:
	var world: GaussianSplatWorld = load("res://worlds/city.gsplatworld")
	# The imported copy reads its payload and its tree's coarser levels from the file. Writing a paged
	# package needs both in memory: load the payload, then bake the tree again in memory.
	if not world.has_resident_gaussian_data() and world.materialize_resident_gaussian_data() != OK:
		push_error("The world does not fit in memory; use the offline bake script instead")
		return
	if world.bake_hlod() != OK:
		push_error("HLOD bake failed")
		return
	if world.save_hlod_paged("res://worlds/city_paged.gsplatworld") != OK:
		push_error("Paged save failed (see the error output for the reason)")
```

The editor imports `city_paged.gsplatworld` as soon as it appears; the package is copied
unchanged, so it survives an editor restart and a reimport. A damaged package fails to import
with the reader's reason in the error output, and the previous import stays in place. Assign
the paged file to the `world` property of a `GaussianSplatWorld3D`;
`get_render_stats()["hlod_reason"]` reads `active` once the route draws it.

`save_hlod_paged()` holds the whole world in memory while it writes and has the 1 GiB snapshot
limit described above. To build a paged package for a world that does not fit, use the
out-of-core builder for plain v3 worlds (GSQ or uncompressed), `GaussianSplatHlodAutoTree`. The offline bake script
(`scripts/bake_gsplatworld_offline.py`) prepares a resident bake; it does not write a paged
package. See their class documentation.

**Splats in any order.** The builder works tile by tile. A file in spatial order is read a few
times. Trained captures are usually not in spatial order, and neither the PLY import nor the world
export reorders them; such a file would be read once per tile. From 8 reads on, the builder first
writes a sorted copy into the scratch directory and reads that instead. The result is the same. The
copy needs the size of the splat data plus 4 bytes per splat (292 bytes per splat with SH degree 3)
on top of the other scratch, so plan `max_scratch_bytes` for it. If it does not fit, an uncompressed
world is refused before anything is written, with the number of bytes it needs. A GSQ world is then
read once per tile, with a warning, and the extra time grows with the square of the splat count.

The sorted copy does not cover the planning before it. Where more than `max_tile_splats` splats share
a cell of 8 units, the planner has to count inside that cell. It reads the file once for all such
cells of one size, then once for all of half that size, and so on. A real capture of 2 million splats
was read 8 times instead of 158. For one of 8 million, the same is computed from the positions: 8
instead of 590.

### Build a world from many scans out of core

For a world made of many scans (hundreds of millions of splats), the repository has a local tool that never holds more than one scan in memory:
`tests/runtime/realscan/realscan_world.py` with a job that sets `"tiled": true`. It is a
development tool, not an editor feature, and it needs an editor binary built with `tests=yes`.
The job format is in `tests/runtime/realscan/README.md`.

1. **Compose, one tile per scan.** Each PLY is levelled, placed, cropped and written as its own
   plain GSQ world.
2. **Merge.** The tiles (optionally several turned and moved copies of a tile) are merged
   into one plain GSQ world chunk by chunk, then every splat of the result is checked against
   its tile. The merge decodes and re-encodes the GSQ pages, so the result is not
   bit-identical; the check accepts each attribute within the GSQ quantization step of its page
   and fails on anything else.
3. **Bake.** `GaussianSplatHlodAutoTree.build()` builds the HLOD tree out of core and writes the
   paged V4 package.
4. **Load.** The package is loaded through `ResourceLoader` and its node table is exported.

What a large bake cost, measured on one workstation (a 209-million-splat reef from 23 scans,
SH degree 3, 8 bake workers, November 2026, with the prototype of this tool): the merge wrote
a 9.0 GB plain world in 58 minutes with about 10 MB of writer memory; the bake took 2 h 35 min,
used up to 10.8 GB of scratch disk, and wrote a 10.8 GB package. The Godot allocator peaked at
415 MB during the bake, while the builder's own memory reservation peaked at 4.4 GB, so set
the bake's `max_ram_gb` by the reservation, not by the allocator peak. Plan disk for the
tiles, the plain world, the package and the scratch at the same time (about 40 GB for this
reef).

### Exporting a project with a paged world

The export ships the imported package (`res://.godot/imported/<name>.gsplatworld-<hash>.gsplatworld`)
in the PCK unchanged, and the exported game streams node payloads from the pack. Nothing has to
be copied next to the game.

Use a plain PCK. It is the supported mode for the first game slice; PCK encryption with the package excluded also works (second row below).

| PCK mode | Paged world |
| --- | --- |
| Plain PCK | Supported. |
| PCK encryption with the package **excluded** (`encryption_exclude_filters="*.gsplatworld"` in the export preset) | Supported. Scripts and other resources stay encrypted. |
| PCK encryption that covers the package | Refused. An encrypted pack entry is decrypted whole into memory each time it is opened, so it cannot be paged. The load fails with `v4_encrypted_pack_unsupported`, and the error output names the exclude filter. The world loader still opens the entry once to read its version, and Godot decrypts it whole for that open, so the refusal needs memory for one copy of the package for a moment. |

An encrypted PCK directory (`encrypt_directory`) is fine; only the encryption of the package's
own bytes matters. Only a separate `.pck` next to the game binary has been tested; a PCK embedded
in the executable (`binary_format/embed_pck`) has not.

`tests/runtime/run_export_smoke.py --paged-world [--pck-encryption none|all-but-world|all]`
exports a synthetic paged world and checks each row of this table in the exported game
([#1632](https://github.com/klausi3D/godotGS/issues/1632)).

## Tuning and diagnostics

| What | Where |
| --- | --- |
| Detail threshold | `quality/hlod_tau_px` on `GaussianSplatWorld3D`. `0` uses the project setting `rendering/gaussian_splatting/lod/hlod_tau_px` (default `1` pixel). `quality/lod_bias` scales it. |
| Level transitions | Cross-fade between levels, on by default: `rendering/gaussian_splatting/lod/hlod_crossfade_enabled`. |
| Why a world is or is not on the route | `get_render_stats()["hlod_reason"]` on the renderer. Each refusal key and its owner is listed in [`hlod_refusal_owners.json`](../reference/hlod_refusal_owners.json). |
| See the levels | `debug/show_hlod_level_tint` on `GaussianSplatRenderer` tints each splat by the level of the node that drew it: leaf green, then blue, yellow, orange, red, and purple for level 5 and above. Off by default. |

## Opacity of distant scans

The renderer widens every splat by a fixed 0.3 px² on the screen, as the reference implementations do. Seen from farther
away than the training cameras, that covers too much of the scene: the scan gets brighter and coarser with distance. The
opacity compensation lowers the opacity of small splats to match, so a splat keeps the energy it was trained with. Close
splats are many pixels wide and do not change.

`rendering/gaussian_splatting/rasterization/antialiasing_compensation` selects who is compensated (restart required):

| Mode | Value | Compensated |
| --- | --- | --- |
| Automatic (default) | `0`, or `false` in an older project file | every scan, but no world with merged HLOD levels |
| Always (Unless Recorded Classic) | `1`, or `true` in an older project file | everything whose asset does not record classic training; worlds with merged levels too |
| Off | `2` | only assets recorded as trained with antialiasing |

Before this setting had modes, `false` meant what Off means now. An older project that stored `false`, or nothing, gets the
automatic mode. Choose Off to keep its earlier image.

For a `GaussianSplatNode3D`, its own `rendering/antialiasing_compensation` wins, then antialiased training recorded by the
asset, then the project mode:

| Node | Asset records | Automatic | Always | Off |
| --- | --- | --- | --- | --- |
| Off | anything | no | no | no |
| On | anything | yes | yes | yes |
| Auto | antialiased training (SPZ flag, GSF v3) | yes | yes | yes |
| Auto | classic training (SPZ without the flag, GSF v3) | yes | no | no |
| Auto | nothing (PLY) | yes | yes | no |

**The same scan can look different as a node and as a world.** As a `GaussianSplatNode3D` it draws its original splats and is
compensated. As a `GaussianSplatWorld3D` it is not, once its HLOD tree has merged levels: with more than 16,384 splats the
world normally gets such a tree (see above). Merged levels need their own answer (#1741); compensating them today makes the
far view worse. The exception covers the whole world, its leaves included, so that near and far parts match, and it holds
on every route. A scan placed beside a world keeps its own answer.

A world's answer is decided when it is submitted: by `apply_world()`, by assigning another world, by replaced world data, and
by a changed node property. A world that leaves the HLOD route while it is shown keeps its answer until `apply_world()`.

Shadows are not compensated. A splat casts a shadow only where its own opacity reaches 0.5, so compensated shadows of finely
splatted scans would get holes or vanish.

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
