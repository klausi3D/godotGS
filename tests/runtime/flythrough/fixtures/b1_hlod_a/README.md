# HLOD arm fixtures (captured)

Tier A on the HLOD route, RTX 3080 runner: workflow run
[51450846529](https://github.com/klausi3D/godotGS/actions/runs/51450846529), commit
`90ef4140441d43dcb10d6e90efc6377605943b6d`. Real producer output; re-capture it, do not edit it.

| File | Content |
| --- | --- |
| `summary.json.gz` | the artifact's `probe/summary.json`, reduced by script to the fields that `flythrough_verdict.py`, `flythrough_controls.py` and `open_world_proof.py` read, values unchanged |
| `../b1_hlod_dark/`, `../b1_hlod_starve/`, `../b1_hlod_coarse/` | the same reduction of `controls/H-*/probe/summary.json`: the three control flights of that run |
| `build_info.json`, `steps/{contention,cache_check,probe}.json` | verbatim |

The fly-through's tests change one signal per case.
