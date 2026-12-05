# Performance Dashboard

!!! warning "Historical, July 2026, before the one-route rewrite"
    Every number on this page was captured on 2026-07-19. Since then the renderer was rebuilt
    around one route ([one-route decision](../architecture/adr-one-route-many-producers.md)):
    worlds with an HLOD tree and node objects now share the HLOD route, and the older paths
    these lanes measured have been deleted or are being retired. No capture on the current route has been published
    yet. Read the numbers below as a record of that build, not of `master`.

This page presents the published benchmark snapshot captured on 2026-07-19 and the suite lanes available for further measurements. The results describe the recorded measured commit, not the current `master` revision.

The published baseline lane is `dense_resident_2m` (~4.9M visible splats, ~12 FPS). It was chosen because it is the only lane that exercises the resident sort/raster path under load; a headline taken from a lightweight smoke lane would describe a workload the project does not ship. See [#790](https://github.com/klausi3D/godotGS/issues/790).

Charts use `assets/data/benchmark_latest.json` generated during docs build.
The current public dataset contains five committed result rows, and the coverage table below shows the remaining user-relevant benchmark lanes already defined in the suite.

## Current Public Snapshot

### Measurement environment

Every number on this page comes from one machine, one build, and one commit. Read the table with this context; results on other hardware will differ.

| Item | Value |
| --- | --- |
| Capture date | 2026-07-19 (UTC) |
| Commit measured | `9161d92f349326e2004088638a5ab43eb4773123` |
| `master` at publication | `ab847aeabf3` — 8 commits ahead of the measured tree ([Currency](#currency)) |
| Build flags | `scons platform=windows target=editor dev_build=no optimize=speed debug_symbols=no tests=yes` |
| Build type | **Optimized** (`/O2`). Not a `dev_build` binary — see the warning below. |
| GPU | NVIDIA GeForce RTX 3090, 24 GiB, driver 591.86 |
| CPU | AMD Ryzen 7 5800X (8C/16T) |
| RAM | 64 GiB |
| OS | Windows 11 Pro, build 26200 |
| Renderer | Vulkan 1.4.325, Forward+ |
| Profile | `run_benchmark.py --profile performance` |
| Window | Steady-state only (first 5 s of warmup excluded) |

!!! warning "Optimized builds only"
    A `dev_build=yes` binary compiles at `-O0` and inflates CPU-side frame cost by roughly an order of magnitude on this hardware. Numbers from such a build are not performance evidence. The previously published row on this page (`static_baseline`, 74.0 avg FPS) was captured on 2026-03-19 from a `bin/godot.linuxbsd.editor.dev.x86_64` binary under the `quick` profile, on different hardware, with a different fixture size. **It has been replaced rather than compared against** — the two rows do not measure the same thing.

### Results

!!! info "These numbers were measured at commit `9161d92f349`, captured 2026-07-19"
    That commit was **8 commits behind `master` (`ab847aeabf3`) at the time this page was published.** Three of those eight touch runtime paths: [#665](https://github.com/klausi3D/godotGS/pull/665) and [#666](https://github.com/klausi3D/godotGS/pull/666) (`world_mutex` deferrals in the scene director) and [#667](https://github.com/klausi3D/godotGS/pull/667) (P2 shared-renderer gating convergence). **The table below does not describe those changes.** See [Currency](#currency) for why they are not expected to move these numbers.

| Lane | Scene shape | Instances | Visible splats | Avg FPS | Avg frame (ms) | P99 frame (ms) | GPU frame (ms) | GPU mem delta (MiB) |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `dense_resident_2m` **(published baseline)** | Dense resident path | 196 | 4,900,000 | **12.3** | 81.02 | 87.47 | 51.93 | ~2,388 |
| `static_baseline` | Single asset, orbit camera | 1 | 10,000 | 455.1 | 2.20 | 3.05 | 1.69 | ~318 |
| `city_flyover` | High-altitude visibility churn | 16 | 160,000 | 128.7 | 7.77 | 8.33 | 6.83 | ~1,079 |
| `lighting_stress` | Animated light and shading | 9 | 90,000 | 72.6 | 13.78 | 15.15 | 13.90 | ~612 |
| `instance_storm` | Many-instance submission pressure | 36 | 360,000 | 31.5 | 31.75 | 31.82 | 30.09 | ~1,128 |

**The historical dense-resident result is ~12 FPS**, from `dense_resident_2m` at 4.9M visible splats on the RTX 3090. It measures the resident sort/raster path under load at commit `9161d92f349`, captured on 2026-07-19. Subsequent renderer improvements require a comparable new capture before this page can report their effect on that workload.

`static_baseline` is retained as a low-noise regression reference, not as a headline. At a single 10,000-splat instance its frame time is dominated by fixed per-frame overhead rather than by splat workload, which makes it a sensitive detector of overhead regressions and a poor description of the renderer's capability. Until [#790](https://github.com/klausi3D/godotGS/issues/790) it carried `evidence_role: published_baseline`, and its 455 FPS was quoted as the project's top-line result — a number produced by a workload nobody ships. It no longer holds that role.

!!! warning "The committed snapshot predates the baseline change"
    The rows above were captured on 2026-07-19, when `dense_resident_2m` was a zero-weight lane in no default profile. The aggregate suite score in `assets/data/benchmark_latest.json` therefore still **excludes** it, and that file still records `weight: 0.0` for the lane. The lane is now a weighted member of the `performance` profile, so the next captured run will produce a materially lower aggregate. These numbers have not been re-measured and have not been adjusted; only the role assignment changed.

`instance_storm` at ~31 FPS is likewise borderline rather than comfortable.

### Where the GPU time goes

Per-pass GPU timestamps resolve on all five lanes and sum to the reported frame total. Values are the **arithmetic mean of three runs**, and all three runs are committed at [`assets/data/benchmark_runs.json`](../assets/data/benchmark_runs.json) so every cell below can be recomputed:

```python
import json, statistics
lanes = json.load(open("docs/assets/data/benchmark_runs.json"))["lanes"]
runs = lanes["dense_resident_2m"]["runs"].values()
statistics.mean(r["gpu_pass_ms"]["sort_ms"] for r in runs)   # -> 33.458
```

| Lane | Overlap count | Prefix | Overlap emit | Sort | Raster | Resolve | Total | Sort share |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `static_baseline` | 0.095 | 0.017 | 0.133 | 1.123 | 0.313 | 0.014 | 1.69 | 66% |
| `city_flyover` | 0.237 | 0.017 | 0.351 | 4.844 | 1.767 | 0.014 | 7.23 | 67% |
| `lighting_stress` | 0.459 | 0.017 | 0.601 | 11.745 | 1.123 | 0.015 | 13.96 | 84% |
| `instance_storm` | 1.091 | 0.017 | 1.516 | 26.051 | 1.407 | 0.016 | 30.10 | 87% |
| `dense_resident_2m` | 2.095 | 0.017 | 3.039 | 33.458 | 13.553 | 0.014 | 52.18 | 64% |

The depth sort accounted for 64% to 87% of GPU frame time across the lanes in this snapshot. It was the largest measured cost at that commit.

### Measured vs derived

Be precise about what was sampled and what was computed:

- **Measured:** per-frame wall-clock delta (`delta * 1000` in the lane script); per-pass GPU timestamp ranges resolved from the tile renderer.
- **Derived:** `Avg FPS` is the harmonic mean `frame_count / total_time`, not an average of per-frame FPS values. `Avg frame (ms)` is the arithmetic mean of the same deltas. `P99 frame (ms)` is the 99th percentile of measured deltas.
- **Externally measured:** `GPU mem delta (MiB)` is whole-device `nvidia-smi` memory-used at peak minus an idle baseline taken immediately before each run. It is **not** a per-process figure and carries roughly ±200 MiB of noise from other GPU clients on the machine. Treat it as an order-of-magnitude indication, not an allocation accounting.

### Run-to-run variance

Each lane was run three times. Spread in `Avg FPS` (max−min as a share of the mean) was: `static_baseline` 2.6%, `city_flyover` 0.7%, `lighting_stress` 0.4%, `instance_storm` 0.2%, `dense_resident_2m` 0.5%. These lanes are stable enough that a single run is representative. The committed row set is run 2 of 3 (`committed_run` in the per-run dataset).

All three runs are committed at [`assets/data/benchmark_runs.json`](../assets/data/benchmark_runs.json), so these spreads are recomputable from `steady_avg_fps` rather than asserted.

The one metric that moves more is `city_flyover` GPU frame time (~16% spread), because the lane's camera path crosses regions of very different visible density.

### Currency

This snapshot was measured at `9161d92f349`, which was 8 commits behind `master` (`ab847aeabf3`) when published. Four of those eight cannot affect runtime behaviour — they change CI lane coverage, stale test-lane declarations, a `REQUIRE`-then-dereference guard in the test runner, and GPU-harness accounting. The remaining three, plus one build-policy change, were assessed as follows:

| Change | Reaches the measured window? | Assessment |
| --- | --- | --- |
| [#657](https://github.com/klausi3D/godotGS/pull/657) — MSVC `/arch:AVX2` policy | No | Both trees compile the module at the **SSE2 baseline**. The pre-`#657` `auto` probe fails on this toolchain (verified: it prints `AVX2 not supported by toolchain, using SSE2 baseline`), and post-`#657` `auto` never enables AVX2 by design. Identical codegen. |
| [#666](https://github.com/klausi3D/godotGS/pull/666) — defer `register_instance`'s `initialize()` | No | `register_instance` runs at node enter-tree, i.e. during the 5 s warmup that these results exclude. |
| [#667](https://github.com/klausi3D/godotGS/pull/667) — P2 shared-renderer gating convergence | Marginally | The per-frame cost is unchanged: the gate is still one predicate evaluation per node per frame, now edge-triggered. The added convergence work fires on **peer-set change**, which in these lanes happens only during setup — no lane adds or removes nodes mid-capture. |
| [#665](https://github.com/klausi3D/godotGS/pull/665) — `world_mutex` deferrals + `ThreadOwnedMutex` | Marginally | `world_mutex` *is* taken on per-frame render paths, so the new owner bookkeeping (one atomic store on lock; a compare and store on unlock) does reach steady state. It is on the order of tens of nanoseconds per acquisition. Reaching even the 0.5% run-to-run spread already observed on `dense_resident_2m` (~0.4 ms of an 81 ms frame) would require on the order of 10⁴ additional lock acquisitions per frame. The same change also moves apply work *out* of the lock, which if anything reduces contention. |

**Judgement at publication: a re-run was not considered warranted for that eight-commit gap.** The expected effect of those changes on steady-state frame time was below the run-to-run variance published above. That assessment applies only to the listed changes; later changes to the per-frame render path require new measurements.

### Caveats

- **Synthetic assets, not real captures.** Every lane here resolves to a generated fixture, classified `lightweight_smoke` in the asset manifest. These lanes characterize pipeline cost against known splat counts; they are not a substitute for real-scan content, and per the repo's own asset policy they must not be cited as large-scene evidence.
- **`gpu_frame_time_source` reads `unavailable` on every lane.** This is a reporting gap, not a bad measurement: no code in the module publishes that key, so the benchmark script's default string is always used. The companion flag `gpu_frame_time_valid` is `true`, and the per-pass timings sum exactly to the reported frame total, so the GPU numbers are real. The same applies to `gpu_timing_available`, which reads `false` for the same reason.
- **These lanes use the resident path**, not the instance pipeline (`instance_pipeline_execution_path` is empty). Per-pass GPU timing has previously been observed not to resolve on the instance-pipeline route; that limitation does not apply to the rows above, but it does mean these numbers do not characterize the instance-pipeline route.
- **Not a release gate.** These rows are benchmark evidence. Blocking streaming/runtime readiness is enforced by the runtime validation profile `streaming-gpu-ci`; open-world benchmark proof surfaces are review evidence and remain non-blocking unless the workflow contract changes.

### Reproducing these numbers

```bash
# 1. Optimized build (a dev_build binary will not reproduce these numbers)
scons platform=windows target=editor dev_build=no optimize=speed debug_symbols=no tests=yes

# 2. Generate the benchmark fixtures. Passing --godot-binary is REQUIRED:
#    without it the script preserves a valid existing canonical fixture, but
#    a fresh checkout falls back to 1024 splats instead of 10000, which
#    changes every lane that depends on it. Since #669 this is enforced:
#    the suite refuses to run (exit 2) on a missing or undersized fixture
#    rather than reporting a number from the wrong workload.
python tests/runtime/prepare_synthetic_assets.py \
  --godot-binary ./bin/godot.windows.editor.x86_64.console.exe

# 3. Run the five published lanes
python tests/runtime/run_benchmark.py \
  --godot-binary ./bin/godot.windows.editor.x86_64.console.exe \
  --project-path ./tests/examples/godot/test_project \
  --profile performance \
  --lane static_baseline --lane dense_resident_2m --lane city_flyover \
  --lane instance_storm --lane lighting_stress \
  --output-dir tests/output/benchmark_suite --no-captures
```

!!! note "`test_splats.ply` is generated, not committed"
    Most benchmark lanes resolve to `res://tests/fixtures/test_splats.ply`, which is gitignored and produced by step 2. If you skip that step, the #669 contract fails closed on the missing fixture instead of reporting an empty-scene number. Always confirm a lane's reported visible-splat count is non-zero before trusting its numbers.

### Raw data

Three files back this page, and between them every number above is recomputable **except the
`GPU mem delta (MiB)` column**, which is an external `nvidia-smi` measurement (see
[Measured vs derived](#measured-vs-derived)) and is not recorded in any committed file:

| File | What it is |
| --- | --- |
| [`assets/data/benchmark_suite_report.json`](../assets/data/benchmark_suite_report.json) | Full suite report for the committed run (run 2), including per-lane telemetry. Host-specific paths are normalized to repo-relative form; no metric value is edited. |
| [`assets/data/benchmark_runs.json`](../assets/data/benchmark_runs.json) | Per-run telemetry for **all three** runs — steady-state frame metrics and the six GPU pass timings per lane. This is what the per-pass means and the variance figures are computed from. |
| [`assets/data/benchmark_latest.json`](../assets/data/benchmark_latest.json) | Chart dataset, generated from the suite report by `scripts/export_benchmark_vegalite.py`. Carries only the metric fields the charts consume. |

With the single documented exception of `GPU mem delta (MiB)`, no figure on this page is derived
from data that is not in the repo. If any other number here cannot be recomputed from those files,
treat it as a bug and report it.

!!! note "Corrected: the warmup window in `benchmark_runs.json` said 3 s"
    The `window` field in `benchmark_runs.json` read `steady-state; first 3 s of warmup excluded`,
    contradicting the 5 s stated in the table at the top of this page. **The 5 s is correct and the
    label was wrong**, so the label was corrected rather than the prose relaxed to match it. No
    measurement value was touched.

    The evidence is the harness's own output, not this page: these runs were captured with
    `--profile performance`, `run_benchmark.py`'s `PROFILE_WARMUP_SECONDS` maps `performance` to
    `5.0`, and `benchmark_suite_report.json` — machine-generated during this same capture session —
    records `warmup_duration_s: 5.0` on all five lanes. `PROFILE_WARMUP_SECONDS["performance"]` has
    been `5.0` since the constant was introduced, so no harness change is involved: the label was a
    hand-authored mistake in the commit that first published the runs, most likely copied from one
    of the two unrelated `3.0` *fallbacks* in the tree (`run_benchmark.py`'s unknown-profile default
    and `benchmark_suite_lane.gd`'s `DEFAULT_BENCHMARK_WARMUP`), neither of which applies when the
    profile supplies `--benchmark-warmup` explicitly. The correction and its reasoning are recorded
    in the file itself under `window_correction`.

The memory column is a known provenance gap, tracked in
[#697](https://github.com/klausi3D/godotGS/issues/697): the benchmark harness does not sample GPU
memory into its report, so those values cannot currently be audited or regenerated from the
committed data. They are published with their measurement method disclosed rather than dropped,
and should be read as order-of-magnitude only.

## Coverage Map

| Lane | Purpose | Status |
| --- | --- | --- |
| `dense_resident_2m` | Dense resident path, ~4.9M visible splats | **Published baseline** — the lane the headline figure comes from |
| `static_baseline` | Low-noise regression reference (10k splats, overhead-dominated) | Published in `benchmark_latest.json` |
| `city_flyover` | High-altitude visibility-change stress | Published in `benchmark_latest.json` |
| `lighting_stress` | Animated light and shading stress | Published in `benchmark_latest.json` |
| `instance_storm` | Many-instance submission pressure | Published in `benchmark_latest.json` |
| `streaming_corridor` | Camera sweep stressing chunk turnover | Defined in the benchmark suite, not yet published |
| `unified_composite` | Integrated all-systems composite lane | Defined in the benchmark suite, not yet published |
| `open_world_corridor_proof` | Chunked large-world proof lane | Defined in the benchmark suite, not yet published |

Do not cite suite-only or unpublished lanes as public performance results. They become public claims only after a real benchmark suite report is exported to `assets/data/benchmark_latest.json` and the snapshot table above is updated.

## Lane Scores Overview

```vegalite
{
  "$schema": "https://vega.github.io/schema/vega-lite/v5.json",
  "data": {"url": "../assets/data/benchmark_latest.json"},
  "mark": {"type": "bar", "cornerRadiusEnd": 4, "tooltip": true},
  "encoding": {
    "y": {"field": "lane_id", "type": "nominal", "sort": "-x", "title": "Lane"},
    "x": {"field": "score", "type": "quantitative", "title": "Score"},
    "color": {"value": "#355caa"},
    "tooltip": [
      {"field": "lane_id", "title": "Lane"},
      {"field": "lane_name", "title": "Description"},
      {"field": "score", "title": "Score", "format": ".1f"},
      {"field": "weight", "title": "Weight", "format": ".1f"}
    ]
  },
  "width": "container",
  "height": 250,
  "title": "Weighted Lane Scores"
}
```

## Frame Timing

```vegalite
{
  "$schema": "https://vega.github.io/schema/vega-lite/v5.json",
  "data": {"url": "../assets/data/benchmark_latest.json"},
  "mark": {"type": "bar", "cornerRadiusEnd": 4, "tooltip": true},
  "encoding": {
    "y": {"field": "lane_id", "type": "nominal", "sort": "-x", "title": "Lane"},
    "x": {"field": "p99_frame_ms", "type": "quantitative", "title": "Frame Time (ms)"},
    "color": {"value": "#355caa"},
    "tooltip": [
      {"field": "lane_id", "title": "Lane"},
      {"field": "p99_frame_ms", "title": "P99 Frame (ms)", "format": ".2f"},
      {"field": "avg_fps", "title": "Avg FPS", "format": ".1f"},
      {"field": "gpu_time_frame_ms", "title": "GPU Time (ms)", "format": ".2f"}
    ]
  },
  "width": "container",
  "height": 250,
  "title": "P99 Frame Time by Lane (lower is better)"
}
```

## How to Update

1. Run a benchmark: `python tests/runtime/run_benchmark.py --profile everything`
2. Export data: `python scripts/export_benchmark_vegalite.py`
3. Update the current snapshot table above when the published lane set changes.
4. Build docs: `python scripts/build_docs_site.py --strict`

See [Benchmark Suite Runner](../testing/benchmark-suite.md) for full benchmark documentation.
For benchmark invocation flags and CI lanes, see [Build / Test / CI Reference](../reference/build-test-ci.md).

## Runtime Diagnostics and Caching

The module ships a handful of runtime knobs that are intended for users tuning
startup cost and warm-cache behaviour. All of them are surfaced as
ProjectSettings under `rendering/gaussian_splatting/...` and ship with sensible
defaults; nothing here needs to be enabled to render correctly.

### Startup trace

`rendering/gaussian_splatting/diagnostics/startup_trace` (bool, default `true`).

When enabled, each `GaussianSplatNode3D` asset open emits one `[StartupTrace]`
log line on the first rendered frame. The line itemises the cost of init in
roughly fifteen named phases (module register, device request, shader compile,
streaming buffer alloc, atlas build, first-frame raster pipeline create, payload
parse, etc.) plus a `total=` end-to-end duration.

When disabled, the macro is a static-atomic short-circuit with no measurable
overhead, so leaving it on is the default for development builds and benchmarks.

Full output format, phase reference, and consumer-script guidance:
[Startup Trace](startup-trace.md).

### SPIR-V disk cache

The module persists compiled shader binaries to disk so subsequent module
loads can skip the GLSL-to-SPIR-V compile step on a cache hit. The cache is
keyed on shader source, sorted preprocessor defines, and a device fingerprint
(vendor, device name, API/version, pipeline-cache UUID), so driver upgrades
and GPU swaps invalidate automatically without manual housekeeping.

Settings:

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `rendering/gaussian_splatting/cache/spirv_cache_enabled` | bool | `true` | Master switch. |
| `rendering/gaussian_splatting/cache/spirv_cache_max_mb` | int | `64` | LRU cap across all device subdirs (range 4-1024). |

Storage: `user://gsplat_spirv_cache/<device-hash>/<key>.spv` (one subdir per
GPU). On module init the cache is pruned to fit `spirv_cache_max_mb` using an
LRU policy keyed on file mtime; cache hits also touch the file so frequently
loaded shaders are not evicted ahead of cold entries. Stores go through a
`.tmp` write + rename with `.bak` rollback, so a crash mid-write cannot lose
a previously cached blob.

When to disable: only if you suspect a stale or corrupt blob is being served
(e.g. after an out-of-tree shader patch that did not bump the cache version).
Toggle the setting to `false`, restart, and the next compile will run from
source. The cache is safe to delete by hand at any time.

### Streaming persistent buffer sizing

The streaming path allocates a single persistent GPU storage buffer sized
once at asset init. It is now sized from the actual asset's chunk count plus
a 25 percent headroom (with a floor of `STREAMING_DEFAULT_MIN_CHUNKS_IN_VRAM`
and a ceiling at the regulated `effective_max_chunks`), rather than always
allocating the full regulated maximum. Eviction pressure can grow the buffer
on demand via `_grow_persistent_buffer()`, which copies the live region to a
larger allocation in-place.

Surfaced metrics (read via `RenderDiagnosticsOrchestrator`):

- `streaming_initial_capacity` - atlas pages (1,024 splats each) reserved on init (#1088)
- `streaming_current_capacity` - atlas pages the persistent buffer currently holds (#1088)
- `streaming_grow_count` - times the buffer has grown since init

See [Memory Subsystem Guide](../../modules/gaussian_splatting/MEMORY_SUBSYSTEM.md)
for the budget regulator and eviction policy that drive growth.

### First-frame raster pipeline pre-create

`rendering/gaussian_splatting/init/eager_raster_pipeline` (bool, default `true`).

The graphics raster pipeline is now built at `TileRenderer` init rather than
lazily on the first dispatch, removing a ~tens-of-ms first-frame stall. The
savings show up in the startup trace as a missing or near-zero
`first_frame_raster_pipeline_create` phase.

If the eager pre-create binds the wrong framebuffer format (rare; only when
the caller-provided format hint disagrees with the real framebuffer built on
first frame), the lazy reformat path inside `dispatch_tile_rasterizer()` frees
the eager pipeline and rebuilds it, so correctness is preserved. Disable the
setting only if you are debugging that fallback path.
