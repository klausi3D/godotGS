# HLOD arm fixtures (captured)

Tier A on the HLOD route, RTX 3080 runner: workflow run
[51779591857](https://github.com/klausi3D/godotGS/actions/runs/51779591857), commit
`561705505cecc18d80506010e3005f7818b51aff`. Real producer output; re-capture it, do not edit it.

| File | Content |
| --- | --- |
| `summary.json.gz` | the artifact's `probe/summary.json`, reduced by script to the fields that `flythrough_verdict.py`, `flythrough_controls.py` and `open_world_proof.py` read, values unchanged |
| `../b1_hlod_dark/`, `../b1_hlod_starve/`, `../b1_hlod_coarse/`, `../b1_hlod_settings/`, `../b1_hlod_warm/` | the same reduction of `controls/H-*/probe/summary.json`: the five control flights of that run |
| `build_info.json`, `steps/{contention,cache_check,probe}.json` | verbatim |

The fly-through's tests change one signal per case.
