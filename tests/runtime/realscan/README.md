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
| 1. Compose | Doctest tool case `[GaussianSplatting][RealScanTool] Compose plain GSQ world from real PLY job` in `modules/gaussian_splatting/tests/test_realscan_world_tool.h`. It levels each scan (`up` maps to +Y, SH bands rotated with `GaussianSHRotation`), turns it by `yaw_deg`, moves `ground` to `offset`, crops it, and writes one plain GSQ world with the D2 real-scan writer recipe. |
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

## Rules

- **Scans are read-only.** The compose case switches the PLY loader's
  `.gsplatcache` off, so nothing is written next to a scan. Never commit, upload
  or attach a scan or anything derived from one.
- **Why doctest cases with `doctest::skip()`.** The compose step needs C++ that
  GDScript cannot reach: SH rotation and the plain GSQ writer. Both tool cases
  carry `doctest::skip()`, so a normal `--test` run and every CI lane report
  them as skipped, never as passed. `realscan_world.py` runs them with
  `--no-skip` and a filter that names exactly one case, and it accepts a step
  only when doctest reports `1 | 1 passed | 0 failed`. Without its environment
  variable, a case FAILS.
- To run a case by hand:
  `GS_REALSCAN_JOB=<compose.json> <bin> --headless --test --no-skip --test-case="*[RealScanTool] Compose*"`.
  The compose JSON is `{"out": ..., "sources": [...]}`, which is the `sources`
  list above.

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
