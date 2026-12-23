# Benchmark Runner

!!! note "Scope"
    This page covers the **runtime benchmark lanes** driven by `tests/runtime/run_benchmark.py`. For the `--gs-gpu-test` doctest harness (`tests/ci/run_gpu_harness.py`, `CompositorHazard` regression), see the [Testing Setup Guide](setup-guide.md#gpu-test-harness-gs-gpu-test). The two lanes do not overlap.

## Canonical Command

Use this as the single benchmark entrypoint. Build the binary **optimized** first — a
`dev_build=yes` binary is compiled at `-O0` and its numbers are not performance evidence:

```bash
# Optimized build. Note there is no `.dev.` in the resulting binary name.
scons platform=<platform> target=editor dev_build=no optimize=speed debug_symbols=no tests=yes

python3 tests/runtime/run_benchmark.py \
  --godot-binary ./bin/godot.linuxbsd.editor.x86_64 \
  --project-path ./tests/examples/godot/test_project \
  --profile performance
```

!!! danger "Do not benchmark a `.dev.` binary"
    `dev_build=yes` produces `godot.<platform>.editor.dev.<arch>` — the `.dev.` infix is the
    tell. Passing such a binary to `--godot-binary` produces numbers inflated by roughly an order
    of magnitude on the CPU side, and it is how the meaningless row published here before
    2026-07-19 was produced. The optimized binary has no `.dev.` infix
    (`godot.linuxbsd.editor.x86_64`, `godot.windows.editor.x86_64.exe`). Check the filename you
    pass before trusting any result.

For ad hoc local exploration, `--profile` still defaults to `everything`. For benchmark evidence
and Tier 2 closeout, `--profile performance` is the canonical lane set.

## Current Public Snapshot

The current committed public result is a five-lane set captured on 2026-07-19 at commit
`9161d92f349` on an **optimized** Windows build (`dev_build=no optimize=speed`), RTX 3090 /
Ryzen 7 5800X. Values are steady-state, run 2 of 3.

**`9161d92f349` was 8 commits behind `master` (`ab847aeabf3`) when this was published**, three of
them touching runtime paths (#665, #666, #667). The
[Performance Dashboard](../performance/index.md#currency) records why those are not expected to
move these numbers. Re-measure rather than trusting that reasoning if a change lands on the
per-frame render path.

| Lane | Score | Avg FPS | P99 Frame (ms) | GPU Time (ms) |
| --- | ---: | ---: | ---: | ---: |
| `dense_resident_2m` **(published baseline)** | 24.0 | **12.3** | 87.47 | 51.93 |
| `static_baseline` | 97.2 | 455.1 | 3.05 | 1.69 |
| `city_flyover` | 99.3 | 128.7 | 8.33 | 6.83 |
| `lighting_stress` | 90.4 | 72.6 | 15.15 | 13.90 |
| `instance_storm` | 49.3 | 31.5 | 31.82 | 30.09 |

The headline figure is `dense_resident_2m`'s ~12.3 FPS. `static_baseline`'s 455.1 FPS is a
low-noise regression reference on a single 10,000-splat instance, not a capability claim; it held
`evidence_role: published_baseline` until [#790](https://github.com/klausi3D/godotGS/issues/790)
and no longer does.

This snapshot was captured before that change, when `dense_resident_2m` had `weight: 0.0` and was
a member of no default profile — so the committed scores exclude it from the aggregate. The lane
is now weighted in the `performance` profile; the next capture will report a lower aggregate for
that reason. No measured value above was re-run or altered.

That snapshot is what backs the public performance dashboard. Full hardware context, per-pass GPU
breakdown, variance, and caveats live on the [Performance Dashboard](../performance/index.md).

!!! warning "Only publish optimized-build numbers"
    A `dev_build=yes` binary is compiled at `-O0` and inflates CPU-side frame cost by roughly an
    order of magnitude. The row published here before 2026-07-19 came from a
    `godot.linuxbsd.editor.dev.x86_64` binary and was not valid performance evidence. Record the
    exact build flags with any snapshot you add.

## Standard Flags

- `--profile` (`everything|quick|performance|synthetic-only|ab-only|sort32|steam-deck`)
- `--godot-binary`
- `--project-path`
- `--output-dir`
- `--reference-dir`
- `--capture`
- `--fail-fast`

Compatibility extras are still accepted (`--capture-lane`, `--no-captures`, `--no-dashboard`) but the command above is the supported path.

## Runner Execution

`tests/runtime/run_benchmark.py` is the canonical entry point.

It launches one Godot subprocess per benchmark lane, writes per-lane JSON and log files into the selected output directory, then aggregates those lane results into the suite report and summary.

## Profiles

- `everything`: suite lanes + unified + small baseline + synthetic scenes
- `quick`: shortened smoke profile
- `performance`: canonical benchmark evidence profile
- `synthetic-only`: synthetic scenes only
- `ab-only`: instance pipeline serial vs single-pass lanes
- `sort32`: four 32-bit sort-key stress lanes (`sort32_coplanar_alpha`, `sort32_near_camera_large`,
  `sort32_depth_range`, `sort32_tile_bit_pressure`); they carry zero weight in every other profile
- `steam-deck`: the 800p handheld lane (`deck_static_baseline`), whose
  scene lives in `tests/examples/godot/test_project_deck`; pass `--project-path` to point the runner
  at that project

## Asset Policy

Asset generation and mapping are canonicalized through:

- `tests/fixtures/benchmark_asset_manifest.json`

The benchmark runner resolves assets through the project-local benchmark manifest by default.
That manifest now carries both:

- the concrete asset path resolution order
- the declared asset/evidence classification for each lane

Use the classifications literally:

- `real_chunked`: representative chunked-scene benchmark evidence
- `deterministic_synthetic`: synthetic support lane
- `lightweight_smoke`: lightweight smoke/support lane, not representative large-scene evidence

Run synthetic asset preparation before benchmark collection whenever fixture or manifest state may
be stale:

```bash
python3 tests/runtime/prepare_synthetic_assets.py --quiet \
  --godot-binary ./bin/<your-godot-binary>
```

!!! important "Pass `--godot-binary` for benchmark collection"
    Several fixtures — including `test_splats.ply`, which most lanes resolve to — are listed in
    `CPP_GENERATED_FILENAMES` and are produced by the engine's `[GeneratePLY]` test case when a
    binary is supplied. Without `--godot-binary` the script preserves an existing fixture that
    already meets the 10000-splat floor; if none exists, it falls back to lightweight Python
    generators and writes `test_splats.ply` with **1024** splats. Both forms
    are valid for smoke coverage, but they are different workloads and will not reproduce
    published benchmark numbers. Since #669 the benchmark harness enforces this rather than
    trusting it: a lane loading the 1024-splat fixture fails instead of reporting a number.

`test_splats.ply` is gitignored and never committed, so it is absent from a fresh clone.

Since #669 a lane **fails closed** on a fixture that is absent, unreadable, or smaller than the
lane declares it needs:

* `run_benchmark.py` refuses to start the suite (exit `2`) and names the asset, the resolved
  on-disk path, and the prep command.
* A directly-launched lane scene aborts with exit `3`, writes **no** report, and prints
  `[BENCH-LANE] FATAL` lines naming the asset and the prep command.

The required counts are declared in `asset_min_splat_counts` in the benchmark asset manifest and
are generated from `ASSET_MIN_SPLAT_COUNTS` in `prepare_synthetic_assets.py`. This is what makes
the `--godot-binary` requirement above enforced rather than merely documented: a 1024-splat
Python-fallback `test_splats.ply` fails the 10000-splat floor instead of silently benchmarking a
10x-smaller workload.

### Which producer wrote the fixture (#790)

A floor answers "is it big enough". It cannot answer "which corpus is this", and for the committed
`synthetic_*.ply` fixtures it never could: their floors are set equal to the committed
Python-fallback sizes so that a clean checkout passes, so a 2048-splat sphere and a 50000-splat
sphere both satisfy `synthetic_sphere.ply`. Raising those floors is not available — it would fail
every fresh clone.

So the manifest also carries `asset_expected_splat_counts`: the **exact** count each producer
writes, per fixture. Both numbers are derived from their producers — `CANONICAL_SPECS` for the
Python fallback, `generate_synthetic_ply_fixtures.h` for the C++ generators — so neither is a
number anyone chose.

A matching count is necessary but **not sufficient**. A count, an encoding and a property block all
describe a file *shape*, and a shape can be assembled or copied from another fixture — sphere,
cube, plane and torus are all 50000-splat C++ outputs with identical headers. So the label comes
from the **producer record**: `prepare_synthetic_assets.py` writes
`tests/fixtures/.fixture_provenance.json` as it generates, recording which producer wrote each
file, keyed by the file's SHA-256 and bound to the filename it was written as. The consumer
project's byte-identical copy authenticates from the same entry. The record is gitignored and
regenerated with the fixtures; it is never written by hand.

| | effect |
| --- | --- |
| Count matches a declared producer **and** the record names these bytes under this filename as that producer (a `cpp_rich` label also needs the rich SH header block) | the lane is labelled `python_fallback` or `cpp_rich` |
| Count matches a declared producer but the record is missing, unreadable, a different version, or does not name these bytes under this name | preflight fails `UNRECOGNIZED`, and the message says which evidence was missing |
| Count matches **no** declared producer | preflight fails `UNRECOGNIZED` — a thinned, truncated or hand-edited fixture cannot be attributed to a workload |
| Asset declares no producers (`--generate-dummy-assets`, chunked ladder) | `undeclared`, no size rule |

The `UNRECOGNIZED` rows fail **preflight itself** — whether or not `--require-asset-variant` is
passed — because a fixture no producer can be shown to have written cannot be attributed to any
workload. A fixture that is exactly the right size but was copied in, carried over from a checkout
that predates the record, or regenerated by hand lands there. The fix is always the same: run
`python tests/runtime/prepare_synthetic_assets.py --godot-binary ./bin/<godot built with tests=yes>`,
which rewrites both the fixtures and the record.

`run_benchmark.py` prints the label per lane before measuring anything, writes it into each lane's
result (`asset_variant`, `asset_splat_count`) and into a **Fixture Provenance** section of
`benchmark_suite_summary.md`, so a stored number can still be attributed to a workload later.
`--require-asset-variant cpp_rich` turns the label into enforcement; lanes whose asset has no C++
generator (`synthetic_spiral`, `synthetic_flower_field`) are exempt, because demanding a producer
that does not exist is a gate that can never go green.

!!! note "Which prep commands use `--godot-binary`"
    The benchmark evidence job, and the fixture consumers: `tests/ci/run_module_tests.py` and
    `tests/runtime/run_runtime_validation.py` pass their selected tests-enabled binary with
    `--require-asset-floors` and fail closed. `tests/ci/run_baseline_qa.py` preps the small corpus
    and states why (`FALLBACK_CORPUS_REASON`). The QA scene suite that shares those workspaces
    loads its own pinned `qa_splats_1024.ply`, so regenerating `test_splats.ply` at the C++ count
    no longer touches a QA baseline; `QaCorpusIsPinnedTest` in `tests/ci/test_baseline_qa_require_flag.py`
    holds that separation.

Before #669 such a lane instantiated zero splat nodes and reported an *implausibly high* FPS with
a passing recommendation — the failure presented as a spectacular result rather than a broken one.
Regression coverage lives in `tests/ci/test_benchmark_fixture_contract.py`.

The full module-test and runtime-validation consumers additionally invoke preparation with their
selected tests-enabled binary and `--require-asset-floors`. They refuse to start when either
consumer copy is absent, unreadable, or below `ASSET_MIN_SPLAT_COUNTS`; direct PLY references in
`tests/runtime/*.gd` are statically required to name an asset with a positive declared floor.

Streaming-named lanes that still resolve to `test_splats.ply` are intentionally classified as
`lightweight_smoke`; they are useful for proof-shape smoke coverage, but they are not chunked
large-scene evidence.

## CI Surfaces

`streaming-gpu-ci` is the only GPU-backed streaming gate: it fails the `module-validation` job of
`.github/workflows/gaussian_production_gates.yml` (self-hosted Linux GPU runner) when it fails. It
is **not** a required status check — branch protection on `master` requires only `agentic-pr-gate`
and `docs-build` (see [Build / Test / CI reference](../reference/build-test-ci.md#ci-source-of-truth)) — so a red run
does not by itself block a merge. The benchmark proof surfaces below are evidence-only and should
not be treated as a second streaming gate.

| Surface | Runner command | Scope | Fails its workflow? |
| --- | --- | --- | --- |
| `streaming-gpu-ci` | `python3 tests/runtime/run_runtime_validation.py --profile streaming-gpu-ci` | Runtime validation for residency and world-streaming regressions | Yes (not a required check) |
| `openworld-proof-dev` | `python3 tests/runtime/run_benchmark.py --profile performance --lane open_world_corridor_proof --lane city_flyover` | `20M corridor` candidate + boundary-crossing smoke support | No |
| `openworld-proof-weekly` | `python3 tests/runtime/run_benchmark.py --profile performance --lane long_soak` | City-roam soak smoke support | No |

## Proof Ladder

The current large-world proof ladder is intentionally split between:

- one dedicated world-consuming bootstrap benchmark lane
- the staged chunked asset contract for the wider ladder
- the existing runtime probes

No shared `GaussianSplatAsset` benchmark lane should reference the chunked ladder. The only
committed runnable benchmark surface is the dedicated `open_world_corridor_proof` lane, which
consumes the staged corridor contract and builds a local `GaussianSplatWorld` runtime surface
at the declared 20M total-splat scale.

| Proof role | Surface | Failure intent | Current evidence class |
| --- | --- | --- | --- |
| `proof_corridor_return_bootstrap` | `open_world_corridor_proof` | Fail when the dedicated world-consuming 20M corridor surface cannot consume the staged contract and produce a runnable large-world chunked path. | `chunked_open_world_candidate` |
| `proof_support_corridor_churn_smoke` | `streaming_corridor` | Catch corridor-shaped churn regressions before the real chunked corridor lane is promoted. | `lightweight_smoke` |
| `proof_support_boundary_crossing_smoke` | `city_flyover` | Catch large visibility-shift / boundary-crossing regressions on the existing smoke surface. | `lightweight_smoke` |
| `proof_support_city_roam_soak_smoke` | `long_soak` | Catch revisit / soak regressions on the current smoke surface before the city-scale chunked lane is validated. | `lightweight_smoke` |
| `runtime_corridor_return_gate` | `tests/runtime/test_world_streaming_gate.gd` | Fail when a paged V4 world larger than its page pool shows an empty frame on the walk out and back on the HLOD route, or when its evicted detail does not return as the same image; until the chunk route is deleted, also when a streamed file without an HLOD tree does not load, or its drawn splats do not follow the camera. | Runtime gate |
| `runtime_large_tier_stress` | `tests/runtime/test_hlod_streaming_stress.gd` | Fail when a paged 1M-splat world three times its pool shows a frame without the world or a drawn node without data, does not evict and read again, or does not settle at a stop. Frame time and first appearance are reported against the `tier_1m` limits. | Runtime stress |

Mixed-residency and multi-asset hub scenarios remain evidence-only and are intentionally outside
the blocking proof ladder for `Phase 4C.1`.

The benchmark lanes above compose the evidence surfaces as follows:

- `openworld-proof-dev` = `open_world_corridor_proof` + `city_flyover`
- `openworld-proof-weekly` = `long_soak`
- only `open_world_corridor_proof` is a large-world candidate lane today; `city_flyover` and `long_soak` remain smoke-support surfaces until the `50M boundary` and `100M city` lanes are runnable
- both surfaces are benchmark evidence only, while `streaming-gpu-ci` remains the only streaming gate (advisory at the merge boundary)

## Large-World Proof Contract

The benchmark proof contract is emitted per lane in runner JSON via:

- `proof_contract`
- `proof_metrics`
- `proof_status`
- `proof_failures`
- `proof_warnings`
- `proof_missing_telemetry`

Status meaning is intentionally narrow:

- `pass`: lane met correctness and soft-budget thresholds
- `warn`: correctness contract passed, but soft-budget thresholds exceeded
- `fail`: correctness / streaming-behavior contract failed
- `missing_telemetry`: runner could not audit one or more required proof metrics

The contract is currently locked for these ladder lanes:

| Lane | Proof role | Correctness / streaming behavior thresholds | Soft budget warnings |
| --- | --- | --- | --- |
| `open_world_corridor_proof` | Corridor return | `first_visible_ms <= 3500`, `residency_ratio >= 0.70`, `queue_pressure_frames <= 32`, `no_progress_frames <= 6`, `scan_starved_frames <= 6`, `vram_cap_hit_frames <= 0` | `frame_p95_ms <= 95`, `frame_p95_to_avg_ratio <= 2.25`, `chunk_loads_per_frame.p95 <= 10`, `chunk_evictions_per_frame.p95 <= 4` |
| `city_flyover` | Boundary crossing | `first_visible_ms <= 4500`, `residency_ratio >= 0.65`, `queue_pressure_frames <= 48`, `no_progress_frames <= 12`, `scan_starved_frames <= 12`, `vram_cap_hit_frames <= 4` | `frame_p95_ms <= 120`, `frame_p95_to_avg_ratio <= 2.50`, `chunk_loads_per_frame.p95 <= 12`, `chunk_evictions_per_frame.p95 <= 8` |
| `long_soak` | City roam + soak | `first_visible_ms <= 6000`, `residency_ratio >= 0.75`, `queue_pressure_frames <= 96`, `no_progress_frames <= 24`, `scan_starved_frames <= 20`, `vram_cap_hit_frames <= 8` | `frame_p95_ms <= 135`, `frame_p95_to_avg_ratio <= 2.60`, `chunk_loads_per_frame.p95 <= 8`, `chunk_evictions_per_frame.p95 <= 10` |

Metric intent:

- correctness thresholds are meant to capture lost visibility, stalled forward progress, or residency collapse
- soft budget warnings are meant to flag machine-noise-sensitive frame spikes or bursty load/eviction pressure without turning one noisy run into a hard blocker
- missing telemetry is a separate review condition because an unauditable lane is not valid proof evidence

What three of the correctness metrics measure (#1086). All three are read from the engine's
needed-set telemetry in `streaming_state`. They cover the proof window only (`steady_overall`
when it has samples). Each is `null`, so the lane reports missing telemetry, when the binary does
not publish its key. The *needed set* is the visible chunks inside the load distance, which is
the same set `_load_visible_chunks` treats as load candidates. A frame on which the engine did not
build the needed set (`needed_set_measured == false`) is counted in
`needed_set_unmeasured_frames` and kept out of all three metrics; it is not read as "no demand".

- `residency_ratio` is resident needed chunks / needed chunks, averaged over the proof-window
  frames whose needed set was non-empty. Reported beside it: `residency_ratio_min`,
  `residency_full_frame_fraction` (the share of those frames at exactly 1.0) and
  `residency_demand_frames`. It used to be visible splats / world splats, which the corridor's
  120,000-splat render cap held at or below 0.006 however well streaming worked.
- `no_progress_frames` counts proof-window frames on which the needed set had been incomplete
  without *net needed-set progress* for at least 0.5 s
  (`StreamingQueuePressureController::NEEDED_SET_STALL_THRESHOLD_SECONDS`). The 0.5 s is a sum of
  streaming frame deltas, each clamped to [0.0005, 0.25] s.
  - Progress is a needed chunk completing that does not merely refill a slot freed by evicting
    another needed chunk. Prefetch completions and evict/reload churn of the needed set are not
    progress.
  - The onset is time-based, but once a stall has begun every frame counts, so the count still
    scales with frame rate. `no_progress_episodes` and `no_progress_stall_seconds_max` are
    reported for a contract that wants to gate on time.
  - It used to count every frame with zero completions, which at ~200 fps scored a pipeline
    completing ~37 chunks/s as stalled on ~80% of its frames.
- `scan_starved_frames` counts proof-window frames on which needed chunks sat unserved (neither
  loaded nor upload-pending), the visible scan had enqueue headroom, and the scan found no load
  candidate.
  - `scan_starvation_eligible_frames` counts the frames that *could* have starved. When it is 0,
    `scan_starved_frames` is `null`.
  - Starvation is judged against what the scan saw: it needs a scan budget below the visible
    count. That happens with `max_visible_chunk_scan_per_frame` below the visible count, or with
    the queue-pressure throttle, which is on by default
    (`queue_pressure_candidate_scan_throttle_enabled`, `gaussian_splat_manager.cpp`). The throttle
    shrinks the budget under queue depth, and the scan then restarts at the nearest prefix.
  - It used to count `scheduler_visible_scan_budget_effective <= 1`. That is what the throttle
    deliberately produces when pack jobs in flight reach `max_pack_jobs_in_flight`, which leaves
    zero headroom.

## Suite Coverage

These are the user-relevant lanes already encoded in the suite and available for publication once committed results exist:

| Lane | Purpose | Asset class | Evidence role | Current publication status |
| --- | --- | --- | --- | --- |
| `dense_resident_2m` | Dense resident path, ~4.9M visible splats (196 x `synthetic_spiral`) | `deterministic_synthetic` | `published_baseline` | Published |
| `static_baseline` | Low-noise regression reference (10k splats) | `lightweight_smoke` | `low_noise_smoke_reference` | Published |
| `open_world_corridor_proof` | Dedicated world-consuming 20M corridor proof | `chunked_open_world_candidate` | `proof_corridor_return_bootstrap` | Suite-only |
| `streaming_corridor` | Corridor churn smoke support | `lightweight_smoke` | `proof_support_corridor_churn_smoke` | Suite-only |
| `city_flyover` | Boundary-crossing smoke support | `lightweight_smoke` | `proof_support_boundary_crossing_smoke` | Suite-only |
| `instance_storm` | Many-instance submission pressure | `lightweight_smoke` | Suite support | Suite-only |
| `lighting_stress` | Animated light and shading stress | `lightweight_smoke` | Suite support | Suite-only |
| `long_soak` | City-roam soak smoke support | `lightweight_smoke` | `proof_support_city_roam_soak_smoke` | Suite-only |
| `unified_composite` | Integrated composite smoke support | `lightweight_smoke` | `proof_support_integrated_composite_smoke` | Suite-only |

No currently documented benchmark lane should be cited as representative chunked streaming
evidence unless its manifest classification is upgraded to `real_chunked`. The dedicated
`open_world_corridor_proof` lane is a runnable large-world candidate surface at the declared
20M scale, but it is not yet promoted `real_chunked` proof evidence, and the rest of the
canonical open-world ladder remains staged-contract-only until it exposes benchmark-consumable
asset paths.

## Outputs

Default output directory:

`tests/output/benchmark_suite/<timestamp>/`

Generated artifacts:

- `benchmark_suite_report.json`
- `benchmark_suite_summary.md`
- `<lane_id>.json` per lane
- `<lane_id>.log` per lane
- optional dashboard artifacts (`benchmark_suite_dashboard.html`, `benchmark_suite_*.svg`)

The public docs surface should prefer the snapshot table above for the current committed result and keep the charts focused on the exported lane data.

<figure class="gs-flow" markdown="1">
  <ol class="gs-flow__steps" aria-label="Benchmark output files">
    <li><strong>Benchmark runner</strong><small>Select a profile</small></li>
    <li><strong>Selected lanes</strong><small>Run their checks</small></li>
    <li><ul class="gs-flow__branches"><li><strong>Reports</strong><small>JSON and logs</small></li><li><strong>Charts</strong><small>Dashboard and SVG</small></li><li><strong>Captures</strong><small>Optional visual output</small></li></ul></li>
  </ol>
  <figcaption>Selected lanes produce reports and charts; visual captures are optional.</figcaption>
</figure>

## Interactive Performance Charts

!!! info "Data source"
    Charts below render from `assets/data/benchmark_latest.json`, generated by `scripts/export_benchmark_vegalite.py` during the docs build. If no benchmark data is available, charts will show an empty state.

### Lane Scores

```vegalite
{
  "$schema": "https://vega.github.io/schema/vega-lite/v5.json",
  "data": {"url": "../assets/data/benchmark_latest.json"},
  "mark": {"type": "bar", "tooltip": true},
  "encoding": {
    "y": {"field": "lane_id", "type": "nominal", "sort": "-x", "title": "Lane"},
    "x": {"field": "score", "type": "quantitative", "title": "Score"},
    "color": {"field": "lane_id", "type": "nominal", "legend": null},
    "tooltip": [
      {"field": "lane_id", "title": "Lane"},
      {"field": "score", "title": "Score", "format": ".1f"},
      {"field": "avg_fps", "title": "Avg FPS", "format": ".1f"}
    ]
  },
  "width": "container",
  "height": 200,
  "title": "Benchmark Lane Scores"
}
```

## How to Update

1. Run a benchmark: `python tests/runtime/run_benchmark.py --profile everything`
2. Export data: `python scripts/export_benchmark_vegalite.py`
3. Refresh the snapshot and coverage tables in `docs/performance/index.md` when new committed results are available.
4. Build docs: `python scripts/build_docs_site.py --strict`

### Average FPS by Lane

```vegalite
{
  "$schema": "https://vega.github.io/schema/vega-lite/v5.json",
  "data": {"url": "../assets/data/benchmark_latest.json"},
  "mark": {"type": "bar", "tooltip": true},
  "encoding": {
    "y": {"field": "lane_id", "type": "nominal", "sort": "-x", "title": "Lane"},
    "x": {"field": "avg_fps", "type": "quantitative", "title": "Average FPS"},
    "color": {"value": "#c96b2c"},
    "tooltip": [
      {"field": "lane_id", "title": "Lane"},
      {"field": "avg_fps", "title": "FPS", "format": ".1f"},
      {"field": "p99_frame_ms", "title": "P99 ms", "format": ".2f"}
    ]
  },
  "width": "container",
  "height": 200,
  "title": "Average FPS per Benchmark Lane"
}
```
