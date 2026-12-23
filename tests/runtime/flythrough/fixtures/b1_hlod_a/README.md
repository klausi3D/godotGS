# HLOD arm fixture (captured)

Tier A on the HLOD route, RTX 3080 runner: workflow run
[51250662616](https://github.com/klausi3D/godotGS/actions/runs/51250662616), commit
`82f040c955b1e45e7f3912fd49191a5f81506c89`. Real producer output; re-capture it, do not edit it.

| File | Content |
| --- | --- |
| `summary.json.gz` | the artifact's `probe/summary.json` (66 MB), reduced to the fields `flythrough_verdict.py` reads, values unchanged. Two fields are added that the probe did not write yet, `passes[].hlod_coverage` and `passes[].hlod_turnover`, computed from the run's own `trace.bin` by the functions of the same name in `probe_summary.py` |
| `build_info.json`, `steps/{contention,cache_check,probe}.json` | verbatim |

The fly-through's tests change one signal per case.
