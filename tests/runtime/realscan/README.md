# Real-scan HLOD world (local tool, not a lane)

Turns one or more real-scan PLY files into a baked HLOD `.gsplatworld` that the
HLOD pop capture (`tests/runtime/hlod_pop/run_pop_capture.py`) and other local
tools can load. Nothing here runs in CI, and nothing here is a check.

## One command

```
python tests/runtime/realscan/realscan_world.py --godot-binary <tests=yes godot binary> --job <job.json>
```

The binary must be built with `tests=yes`. Exit 0 means all three steps
completed and their reports were read back. Exit 1 means a step failed, and
`<out_dir>/summary.json` names the step. Exit 2 means a usage or job error.

| Step | What runs |
| --- | --- |
| 1. Compose | Doctest tool case `[GaussianSplatting][RealScanTool] Compose plain GSQ world from real PLY job` in `modules/gaussian_splatting/tests/test_realscan_world_tool.h`. It levels each scan (`up` maps to +Y, SH bands rotated with `GaussianSHRotation`), turns it by `yaw_deg`, moves `ground` to `offset`, crops it, and writes one plain GSQ world with the D2 real-scan writer recipe. With `"tiled": true` it runs once per source (one tile world each), followed by the merge (see [Large worlds](#large-worlds-tiled-mode)). |
| 2. Bake | `realscan_bake.gd` calls `GaussianSplatHlodAutoTree.build()`, the production auto-tree builder. |
| 3. Load | Doctest tool case `[GaussianSplatting][RealScanTool] Export baked world node table` loads the baked world through `ResourceLoader` and writes its node table (`<name>.nodes.json`). The node count must equal the builder's. |

## Job schema (`godotgs-realscan-world-job/1`)

```json
{
  "schema": "godotgs-realscan-world-job/1",
  "out_dir": "Z:/somewhere/outside/the/repo",
  "name": "world",
  "sources": [
    {"ply": "<absolute path>.ply", "up": [0, -1, 0], "ground": [0, 0, 0], "offset": [0, 0, 0],
     "yaw_deg": 0, "half_extent": 12.5, "y_min": -5, "y_max": 30}
  ],
  "bake": {"workers": 4, "codec": "gsq", "max_ram_gb": 12, "max_scratch_gb": 16,
           "max_output_gb": 8, "deadline_s": 7200}
}
```

- `out_dir` (absolute) must lie outside the repository. It must not overlap any
  scan's directory in either direction, compared after resolving symlinks and
  junctions. The bake uses a fresh `realscan_bake_*` directory in `out_dir`,
  which the tool removes after a successful bake. The tool deletes nothing
  else. `name` (default `world`) names the outputs.
- Per source, only `ply` is required. The defaults are `up` `[0,1,0]`,
  `ground` and `offset` `[0,0,0]`, `yaw_deg` 0, `half_extent` 12.5, `y_min` -5
  and `y_max` 30. The crop box is `|x|,|z| <= half_extent` and
  `y_min <= y <= y_max`, measured in the levelled frame around `ground`.
- All sources must share one SH layout. `bake` is optional. Its keys override
  the defaults shown above.

Outputs in `out_dir`:

- `<name>.plain.gsplatworld` and `<name>.plain.tool_report.json` (the composed world)
- `<name>.gsplatworld` and `<name>.manifest.json` (the baked world)
- `<name>.nodes.json` (the node table)
- `bake_report.json`, the logs, and `summary.json`, which holds the splat counts
  before and after the crop, the node count, the maximum depth, the times and
  the file sizes

## Large worlds (tiled mode)

The plain compose holds every scan in memory at once, so it does not reach a
world of hundreds of millions of splats. With `"tiled": true` the tool holds
one scan at a time:

```json
{
  "schema": "godotgs-realscan-world-job/1",
  "out_dir": "Z:/somewhere/outside/the/repo",
  "name": "reef",
  "tiled": true,
  "sources": [
    {"ply": "<scan 0>.ply", "up": [0, 0, 1], "ground": [0, 0, 0], "offset": [0, 0, 0], "half_extent": 5.5},
    {"ply": "<scan 1>.ply", "up": [0, 0, 1], "ground": [0, 0, 0], "offset": [11, 0, 0], "half_extent": 5.5,
     "copies": [{}, {"yaw_deg": 90, "offset": [0, 0, 22]}]}
  ],
  "bake": {"workers": 8, "max_ram_gb": 24, "max_scratch_gb": 60, "max_output_gb": 30, "deadline_s": 43200}
}
```

1. **Compose per source.** The compose case runs once per source and writes
   `<name>.tiles/tile_<i>.gsplatworld` (placement keys as above).
2. **Merge.** Doctest tool case `[GaussianSplatting][RealScanTool] Streaming merge of plain GSQ worlds`
   (code in `modules/gaussian_splatting/tests/gs_realscan_merge.h`) appends
   the tiles' chunks, one decoded chunk at a time, to `<name>.plain.gsplatworld`.
   `copies` (tiled mode only; default one copy as it is) repeats a tile: each
   copy turns it by `yaw_deg` about +Y around the centre of the tile's header
   bounds (SH bands rotated) and moves it by `offset`.
3. **Verify** (part of the merge case, always on). The merge decodes each GSQ
   page and the writer encodes it again on the page's own ranges, so the output
   is **not** bit-identical to the tiles: the decoded floats move by up to half
   a quantization step. The check therefore pairs every output splat with its
   expected splat (the tile's decoded splat after the copy's transform) inside
   the same 4,096-splat page and accepts it only when every attribute lies
   within 0.6 of its page's quantization step, the tolerance of the writer's
   own W12 page check (`gsq_page_builder.cpp`, `_validate_page`); page
   constants, semantics and shared normals must be bit-identical. Every copy is
   checked, turned ones included. `<name>.plain.merge_report.json` holds the
   counts and, per attribute, the error (mean, p99 as a histogram bin edge,
   max, and the max in tolerance units). The step passes only when
   `verify_status` is `within_tolerance`, every splat is paired, and the splat
   count equals the tiles' kept splats times their copies; a moved splat, a
   wrong copy or a missing tile reads `mismatch` and the run stops before the
   bake.
4. **Bake** and **load** as above.

The tiles stay in `<name>.tiles/` (a rerun overwrites them). In tiled mode a
source may also be a ready tile, `{"world": "<plain GSQ world>", "copies": [...]}`
(for example a tile an earlier run composed whose scan is gone). It is merged
as it is, never written, and must lie outside `out_dir` like a scan. A tile
that carries semantic world metadata (`regions`, `islands`,
`gs_ply_semantics`) is refused (`merge_metadata_unsupported`): the merged world
has one metadata dictionary and no remapping exists, so merging would drop it.

**Measured re-encode error (two reef tiles, 2026-12-06).** The tolerance above
was fixed in the code before this run. Two tiles of the 209-million-splat reef
(8.75 M and 9.68 M splats, SH degree 3), the second also as a copy turned 90
degrees, merged with this tool (dev build): 28,107,006 splats, all paired, none
outside the tolerance. The prototype's 23 of 23 mismatching tile hashes are
this re-encode: it hashed the whole decoded 144-byte struct, and only 0.5 % and
0.8 % of the splats of the two tiles come back bit-identical.

| Attribute | Tiles as they are: max (mean) | Largest, in tolerance units | Turned copy: max (mean) | Largest, in tolerance units |
| --- | --- | --- | --- | --- |
| Position | 0.34 µm (0.02 µm) | 0.13 | 1.4 µm (0.26 µm) | 0.12 |
| DC colour | 2.4e-7 (2.6e-8) | 0.0005 | 2.4e-7 (2.6e-8) | 0.0005 |
| Opacity | 0 | 0 | 0 | 0 |
| log2 scale | 3.1e-5 (1.9e-5) | 0.008 | 3.1e-5 (1.8e-5) | 0.008 |
| Rotation, 1 - cos | 5.7e-7 (6.9e-9) | 0.006 | 2.3e-6 (3.1e-7) | 0.023 |
| SH, first order | 6.0e-8 (1.6e-8) | 0.00003 | 6.0e-8 (1.6e-8) | 0.00003 |
| SH, orders 2 and 3 | 6.0e-8 (2.4e-8) | 0.00001 | 0.017 (0.0088) | 0.83 |

Decoding and re-encoding a tile as it is moves values only by float and
fixed-point rounding (at most 13 % of a step). A turned copy is a new signal
for the codec: the rotation mixes the order-2 and order-3 SH bands, so they are
quantized afresh and their error approaches half a step (0.83 of the 0.6-step
tolerance), as for any newly encoded scan. A 90-degree turn maps first-order
SH onto itself up to sign, so that band stays on its grid. Merge 504 s, verify
416 s (dev build).

**Cost of a large world.** The 209-million-splat reef (23 scans, SH degree 3)
was built in November 2026 with this tool's prototype, so take the numbers as
an order of magnitude: the merge wrote a 9.0 GB plain world in 58 min with
about 10 MB of writer memory. The bake (8 workers) took 2 h 35 min, its scratch
peaked at 10.8 GB, it wrote a 10.8 GB package, and the Godot allocator peaked at
415 MB while the builder's memory reservation peaked at 4.4 GB (set
`max_ram_gb` above that). Disk: tiles (about 9 GB), plain world, package and
scratch exist at the same time, about 40 GB for the reef.

With this tool on master (2026-12-06, a `dev_build=yes` binary, 8 workers),
two reef tiles given as ready tiles (18,429,207 splats): merge 331 s, verify
264 s (within tolerance), bake 46 min with a 0.99 GB scratch peak, a 2.8 GB
builder reservation and a 372 MB allocator peak, a 0.99 GB package with 2,415
nodes, which loaded with the same node count. Per splat that bake was about
four times slower than the reef's (whose binary build options were not
recorded); a dev build is unoptimized, so prefer an optimized `tests=yes`
binary for a large world.

## Rules

- **Scans are read-only.** The compose case switches the PLY loader's
  `.gsplatcache` off, so nothing is written next to a scan. Never commit, upload
  or attach a scan or anything derived from one.
- **Why doctest cases with `doctest::skip()`.** The compose step needs C++ that
  GDScript cannot reach: SH rotation and the plain GSQ writer. All three tool cases
  carry `doctest::skip()`, so a normal `--test` run and every CI lane report
  them as skipped, never as passed. `realscan_world.py` runs them with
  `--no-skip` and a filter that names exactly one case, and it accepts a step
  only when doctest reports `1 | 1 passed | 0 failed`. Without its environment
  variable, a case FAILS.
- To run a case by hand:
  `GS_REALSCAN_JOB=<compose.json> <bin> --headless --test --no-skip --test-case="*[RealScanTool] Compose*"`.
  The compose JSON is `{"out": ..., "sources": [...]}`, which is the `sources`
  list above. The merge case reads `GS_REALSCAN_MERGE_JOB`
  (`{"out": ..., "inputs": [{"world": ..., "copies": [...]}]}`, filter
  `"*[RealScanTool] Streaming merge*"`).
- What CI does check: the merge and its verification run on synthetic tiles in
  `modules/gaussian_splatting/tests/test_realscan_merge.h` (strict `[WorldIO]`
  lane, with forcing controls), and the merged, baked package draws through the
  HLOD route in `test_hlod_present_target_gpu.cpp` (GPU `WorldSceneTree` batch).
  `tests/ci/test_realscan_world.py` pins this script's job checks and step order
  with mocked steps.

## Plate capture (painterly reference, L5)

`scripts/tools/painterly_reference/capture_plates.py --realscan-job <job.json>`
uses the world a run of this tool left in the job's `out_dir`. A set-plan shot
names the job by its `name` (`"realscan": "<name>"`), never by a path. The
capture never bakes. It accepts the world only when `summary.json` is
`complete` and names this job (by `job_sha256`, which this tool records) and
this world, when the world's SHA256 equals the sidecar's `output_file_sha256`,
and when the sidecar's tree key recomputes to the `tree_sha` the bake
reported. Otherwise the shot fails with a reason that includes the command
above. Keep the job files with the plates under `Z:/painterly-reference/`, not
in the repository: they hold the scan paths.
