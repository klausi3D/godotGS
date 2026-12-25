# Large Worlds (HLOD)

_Last verified: 2026-12-25, against `ea93c1ebf1e` plus the change that makes the importer version 9._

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
| A **paged** world (version 4 package) | Takes the HLOD route and reads node payloads from the file on demand, so the world does not have to fit in memory. This is what the editor writes when it imports a `.gsplatworld` (see below). `GaussianSplatWorld.save_hlod_paged()` writes one from a script. |
| A world in memory **without** a tree | Gets an automatic tree when it is submitted, if it fits a fixed budget (300,000 source splats, 1 GiB of bake memory, 5 s). Over the budget, the world keeps its old route and reports why. Bake larger worlds offline. |
| A world with an HLOD tree over a **file-backed** payload | **Not drawn.** The importer wrote this up to version 7. Import the source again. `hlod_reason` is `hlod_file_backed_tree_needs_paged_bake`, and the render stat `hlod_file_backed_tree_refusals_total` counts it. |
| A streamed world **without** a tree: a version 3 file read from disk without the importer | **Not drawn.** `hlod_reason` is `hlod_file_backed_world_needs_paged_package`, and the render stat `hlod_file_backed_world_refusals_total` counts it. A file that was not imported: import it, or write a package from a script with `bake_hlod()` (loads all splats into memory) and then `save_hlod_paged()`. |
| A world whose import failed | **Empty.** `hlod_reason` is `hlod_world_import_failed`. The world itself says why, see **Sources that cannot become a package** under [Import a world](#import-a-world). |
| A world whose `GaussianData` has an animation state machine | Does **not** take the HLOD route. |

!!! warning "A world off the route disappears next to splat objects"
    A world whose splats are in memory but that does not take the HLOD route (no tree and too large for the automatic one,
    or an animation state machine) is drawn directly from memory, and only while it is alone. If it does not fit the
    graphics memory budget it is thinned, with a warning. As soon as a `GaussianSplatNode3D` is visible in the same scene,
    the objects take the HLOD route and the world is not drawn. A world streamed from an old file is not drawn at all.

    `GaussianSplatWorld3D` shows a warning icon in the scene tree for such a world, with the cause and what to do, and
    prints the same warning when the world is submitted. An export reports it too (see
    [Exporting a project](#exporting-a-project-with-a-paged-world)). For a world whose import failed, all three
    name the reason, and node and export report it as an error.

The project setting `rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled` (on by default)
is the opt-out.

!!! warning "Two cases where a paged world has to fit into memory"
    A paged world draws on the HLOD route only. Where the route cannot take it, all its splats are loaded into memory, within
    `rendering/gaussian_splatting/lod/hlod_paged_materialize_ram_budget_mb` (2 GiB, about 1.86 million splats of SH degree 3).
    A larger world draws nothing; the node says so in the scene tree and in the log. This happens when

    - the node has a non-uniform scale, a shear or a reflection. Bake the transform into the world instead (see
      [Limits](#limits)), which works at any size;
    - `rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled` is off.

    There is no other route for such a large world.

### Import a world

Put the `.gsplatworld` into the project. The importer builds the HLOD tree and writes a paged package, so the world takes
the HLOD route, alone and next to splat objects. Nothing has to be set.

**Existing projects.** The importer version is 9, so the editor imports every `.gsplatworld` again when it opens a project of an
earlier version. Plan for the times and the disk space below. What changes:

- From version 8: distant parts of a world are brighter than before, because merged levels keep more of the light of their splats.
  A source that already has an HLOD tree, or is a package itself, keeps its levels: build it again where it comes from.
  Large GSQ worlds, GSQ worlds with metadata of their own and those with marked islands move from the old format to the package.
- From version 7: every world moves to the package, and the rest of this section applies.

There is no import option any more. Versions up to 7 stored `hlod/output_format = 0`, the old format, in every `.import` file, whether
somebody had chosen it or not. That value is ignored, as is a 0 in `hlod/world_format`, and the importer prints one warning per world. Commit the
changed `.import` files, and export the game again: a game exported before still holds the old files. Then look at worlds whose node is moved, turned or scaled: an upgraded world follows its
node, and version 7 drew it at the positions in the file, whatever the transform of the node was.

**Sources that cannot become a package.** The importer then writes an **empty world** and an error that names the file, the reason and
what to do. Scenes keep their reference to it and show nothing in its place. Repair the source and import it again: the world
appears, and no scene has to change. Until then:

- `GaussianSplatWorld3D` shows the reason in the scene tree, and a running game prints it once per world as an error.
- An export reports the world and ends with exit code 1, unless the file is excluded from it.
- Saving the scene, `ResourceSaver`, `save_hlod_paged()` and `save_to_file()` refuse to write the empty world over the source. Do
  not give it new data in a script (`world.gaussian_data = ...`) and save it to that path: this is not refused yet
  ([#1874](https://github.com/klausi3D/godotGS/issues/1874)).
- A script finds the reason in the world itself, also in an exported game:

```gdscript
var failure: Dictionary = world.metadata.get("gs_import_failure", {})
if not failure.is_empty():
    print(failure.source, ": ", failure.reason, " ", failure.remedy)
```

If the disk was full or a file was busy (`failure.temporary`), the next starts of the editor import the world again by themselves,
three times at most. A game that is running shows the repaired world after a restart, and an exported game after a new export.

If somebody makes the empty world unique in the inspector, the scene gets a copy that no import reaches. The node and the scene save
say so: assign the file again.

The same happens to a file that is damaged or not a world yet, for example a Git LFS pointer whose file was not fetched
(`source_is_git_lfs_pointer`). Besides the cases in the table below, these sources cannot become a package:

- worlds with too many different regions in one place (`hlod_region_encoding_merge_target_exceeded`): a tree node needs at least
  four splats for each region, and for each colour encoding in it;
- worlds with a splat extremely far away, for example at 1e30.

| Source | How it is built |
| --- | --- |
| Format version 3 without a tree, uncompressed or GSQ (large GSQ worlds: see **Values** below) | Out of core, with bounded memory at any size. An uncompressed payload of up to 96 MiB (349,000 splats of SH degree 3) is built in memory, which is faster and writes the same bytes. |
| With metadata of your own | As without it. The package keeps every key, except `gs_generator`, the digests of a generated file. As JSON it may have up to 16 MiB, not counting island ids of a PLY file. With them, a source may have up to 128 MiB. |
| With an HLOD tree, compressed, or version 1 or 2 | In memory. If the source is too large for that (see **Size limit in memory** below), the importer first writes it again as a plain version 3 file and builds that out of core. The old tree is not kept then. |
| With splats that PLY side data marks as islands | The package has these splats like all others, but not the marks: they stay in the source file, and a warning says so (`paged_v4_island_splats` in the import metadata). `GaussianSplatHlodAutoTree.build()` with `island_output_dir` cuts the islands out of the source into files of their own. It takes only format version 3, uncompressed or GSQ, without an HLOD tree and with finite values only: export the world in that form first if it is not. |
| With splats that are not finite numbers | Those splats are left out, with a warning that has their number and the first indices. More than one in 1000 (and more than 16), or more than 1024 in a row, mean that the file is damaged: not possible then. A splat of which only the normal, area or a brush value is not finite stays, with zero there. |
| With an HLOD tree that has instances | Not possible. |
| Without splats | Copied unchanged; there is nothing to draw. |
| Already a paged package | Copied unchanged. |

A script can change an imported world while the editor shows it, but the change cannot be saved into the imported file: the
scene save says so and leaves the file alone. `save_to_file()` writes a world with its splats in memory, or a streamed one, to
a new file. A paged world cannot be written again; copy its `.gsplatworld` file.

A scene file cannot hold the splats of a world. A `GaussianSplatWorld3D` whose world was built by a script and has no file yet
shows a warning. **Save World as File** in its inspector writes the world to `<scene>_<node>.gsplatworld` next to the scene and
uses that file. If you save the scene without that, the splats are not in it, and an error names the node.

If a tool script builds the world again whenever the scene is opened, nothing is lost. Say so with one line, and neither the
warning nor the error appears; the scene then stores no world for the node:

```gdscript
world.set_meta("_skip_save_", true)
```

- The import metadata reads `output_format` `paged_v4` and `payload_mode` `paged_hlod`.
  `paged_v4_builder` is `out_of_core` or `in_memory`, with `paged_v4_in_memory_reason`.
- **Values.** An uncompressed source keeps opacity, colour, spherical harmonics, region and wind of every splat exactly. A
  position may move by one rounding step, about a ten-millionth of the size of the splat's tree cell.
  A GSQ source of up to about 2.8 million splats of SH degree 3 is stored exactly as well, because its package stays under
  1 GiB. So is one of any size whose splats differ in area, alpha, brush values, palette or colour encoding, because a GSQ package
  cannot store that.
- **Larger GSQ sources are packed as GSQ again**, because an exact package is 5 to 8 times as large. Every value is rounded a second
  time, except region and wind. With the bits that GSQ uses by default for spherical harmonics (6, 5 and 5), the second rounding is
  about as large as the first. How much the colour of one splat changes, of 255, seen from its worst direction (SH degree 3):

    | Data | Splats | First rounding, to GSQ: median, p99 | Second rounding, 8 bits (the importer): median, p99, maximum | Second rounding, 6, 5 and 5 bits: median, p99, maximum |
    | --- | --- | --- | --- | --- |
    | Real capture 1 | 1,200,000 | 6.6, 11.4 | 0.8, 1.4, 3.4 | 3.8, 10.3, 17.9 |
    | Real capture 2 | 1,000,000 | 8.6, 15.0 | 1.0, 2.0, 3.2 | 5.5, 14.1, 25.5 |
    | Real capture 3 | 2,000,000 | 5.7, 10.0 | 0.7, 1.3, 2.6 | 3.6, 8.9, 18.6 |
    | Real capture 4 | 300,000 | 8.0, 12.1 | 1.0, 1.6, 2.5 | 5.2, 11.2, 16.7 |

    The importer therefore uses 8 bits for the package. It is 11 to 13 percent larger than with 6, 5 and 5 bits.

    These are single splats. The finished picture, where many splats overlap, was not measured. A package that keeps every value
    comes from `GaussianSplatHlodAutoTree.build()` with the option `codec = "none"`.

  `paged_v4_codec` in the import metadata is `gsq` or `none`, `paged_v4_codec_reason` says why, and `paged_v4_codec_params` has the
  parameters that differ from the default ones.
- **When a world cannot be imported again.** A package from the previous import stays, if it was made from the same source, and an
  error says why there is no new one (`kept_previous_import` in the import metadata). Without such a package the importer writes the
  empty world. If even that cannot be written, because a program holds the imported file open, a file of the previous import in the old
  format stays. Nothing draws that one, and the error says so.
- **Failed imports.** An imported file that cannot be written, because a program holds it open or the drive is full, makes the import fail if there is none
  from before. The error output has the
  cause and what to do. Until an import succeeds, **the world does not load**, also if it was imported before: Godot treats a
  failed import as invalid, and does not repeat it by itself. Remove the cause, select the file in the FileSystem dock, open
  the Import dock and press **Reimport**. The importer never writes the source and leaves no half-written files.
- **Limits out of core.** `paged_v4_limits` in the import metadata states them: 4 GiB of reserved
  memory, a deadline of 30 minutes plus 400 microseconds per splat, and upper bounds for scratch
  and output that follow from the splat count. The free disk space is what really limits an import;
  the build stops while 64 MiB are still free. An import that runs into a limit names it; build
  such a world with `GaussianSplatHlodAutoTree.build()` and your own limits.
  Metadata with island ids raises the first limit by 128 times its size. That is only an allowance: with 128 MiB of them, 67 million
  ids, the import of a small world needed 4 GiB of memory at its peak.
- **Duration.** The editor offers no way to cancel an import and shows no progress inside one file.
  Several worlds in one batch are built one after another, out of core as well as in memory above 96 MiB of splats.
- **Size limit in memory.** A source that is built in memory for another reason than its size needs its HLOD snapshot to fit the
  route's CPU limit of 1 GiB. On a dev build, a synthetic world without higher-order SH imported at
  750,000 splats and was refused at 1,000,000 (`hlod_cpu_admission_limit`). Spherical harmonics
  lower the limit. Over it the importer writes the source again as described above.
- **Writing a source again** needs disk space next to the package for a second copy of the splats (288 bytes per splat with SH
  degree 3), and for a third one while the builder sorts a source without a tree. The importer checks that first. Without the
  space it writes the empty world, and says how much is missing. The copies are temporary, and the source file is never changed.
  Memory stays small, except for a compressed source, which is loaded whole. `paged_v4_rewritten_reason`,
  `paged_v4_dropped_splats`, `paged_v4_first_dropped_splats` and `paged_v4_repaired_splats` in the import metadata tell what
  happened.
- **Cost**, measured on one workstation with SH degree 3 (heap is the Godot allocator's peak above
  its level before the import; disk is the peak next to the imported file, package included):

| Splats | Source | Built | Time | Heap | Disk |
| --- | --- | --- | --- | --- | --- |
| 300,000 | uncompressed | in memory | 1.9 s | 322 MB | not measured |
| 300,000 | uncompressed, if it were built out of core | out of core | 10.9 s | 107 MB | 189 MB |
| 1,000,000 | uncompressed, spatial order | out of core | 30.3 s | 272 MB | 349 MB |
| 1,000,000 | uncompressed, random order | out of core | 33.6 s | 312 MB | 618 MB |
| 1,000,000 | GSQ, random order, 49 MB, packed as GSQ again (package 58 MB); a source of this size is stored exactly now | out of core | 37 s | 312 MB | 350 MB |

### Example: write a paged package with a script

The importer does this for every `.gsplatworld` file. For splats that a script makes:

```gdscript
@tool
extends EditorScript

func _run() -> void:
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	var colours := PackedFloat32Array() # Three spherical-harmonics DC values per splat.
	for i in 1000:
		positions.append(Vector3(i * 0.1, 0, 0))
		scales.append(Vector3(0.05, 0.05, 0.05))
		rotations.append(Quaternion.IDENTITY)
		opacities.append(0.9)
		colours.append_array([1.0, 0.2, -0.5])
	var data := GaussianData.new()
	data.resize(1000)
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(colours)
	var world := GaussianSplatWorld.new()
	world.set_gaussian_data(data)
	if world.bake_hlod() != OK:
		push_error("HLOD bake failed")
		return
	if world.save_hlod_paged("res://worlds/city_paged.gsplatworld") != OK:
		push_error("Paged save failed (see the error output for the reason)")
```

The editor imports `city_paged.gsplatworld` as soon as it appears; the package is copied
unchanged, so it survives an editor restart and a reimport. A damaged package fails to import
with the reader's reason in the error output. Assign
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

**Preflight.** The export checks every world file it packs. It reports an error for the empty world of a failed import, a world in the old format, a streamed
world without a tree, a world with no valid import, and a paged package that the preset would encrypt, each with what to
do: usually reimport and export again. Godot offers no way to stop the export at this point, so the files are written
anyway; the export dialog shows the export as failed, and a command line export prints the errors and ends with exit code 1.
To export without such a world, name it in the preset's exclude filter.
Worlds saved inside a scene file are not checked.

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
| Detail threshold | `quality/hlod_tau_px` on `GaussianSplatWorld3D`. `0` uses the project setting `rendering/gaussian_splatting/lod/hlod_tau_px` (default `1` pixel). `quality/lod_bias` scales it. Below 1.5 pixels per splat a finer level is not loaded, whatever the threshold; for every leaf, switch LOD off (`quality/lod_enabled = false`) if the memory holds them. |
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
  Non-uniform scale, shear and reflections are refused (`hlod_world_transform_unsupported`), with
  a warning on the node. Bake such a transform into the world: select the `GaussianSplatWorld3D`,
  press **Bake Transform Into World...** in the inspector and choose a new `.gsplatworld` file, or
  call `GaussianSplatWorld3D.bake_transform("res://new_file.gsplatworld")`. The original file is
  kept.
    - **With a file**, a world with more than 96 MiB of splats is baked on the disk, whatever its size. The editor does not
      respond meanwhile, and the drive needs room for about 1 KB per splat of SH degree 3 next to the new file, most of it
      temporary. Splats that are not finite numbers are left out, with a warning; the limits are those of the import. The new
      tree is built from scratch, and the package stores exact values, also for a GSQ world.
    - **Without a file**, the bake holds the whole world in memory. It is refused above
      `rendering/gaussian_splatting/lod/hlod_paged_materialize_ram_budget_mb`, and above the fixed limit of 1 GiB that the route
      has for a world built in memory: about 930,000 splats without higher-order spherical harmonics, and fewer than 760,000 of
      SH degree 3. The same holds with a file for a world with metadata that the build on the disk would drop, that is any key
      but `regions`, `islands` and `gs_ply_semantics`.
    - Measured on one workstation: 2,000,000 splats of SH degree 3 (584 MB) took 76 seconds and 200 MB of memory above the
      start, and gave a file of 717 MB.
    - A world with islands is refused, because islands are objects of their own and cannot take such a transform.
- **Shadows:** splats cast shadows into directional, spot and omni lights and receive them. The limits are in
  [Known Public Alpha Limitations](../development/known-public-alpha-limitations.md).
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
