# Memory Subsystem Guide

Related docs: [ARCHITECTURE](ARCHITECTURE.md), [READING_ORDER](READING_ORDER.md), [ABBREVIATIONS](ABBREVIATIONS.md), [README](README.md)

The renderer has two distinct GPU memory paths that share data but serve different runtime modes. The goal is to keep budget logic centralized while allowing each path to manage its own buffers.

## High-Level Layout

```
Resident path (non-streaming)
  GaussianSplatRenderer
    -> ResidentInstanceContractPublisher (resident atlas storage: resident_atlas_gaussian_buffer)
    -> GPUSortingPipeline (the one sort-key + sorted-indices pair, sized by the route; counted as SORT)

Streaming path
  GaussianSplatRenderer
    -> GaussianStreamingSystem (visibility + budget)
        -> StreamingUploadPipeline (pack threads + upload queue -> persistent_buffer)
```

Custom callers can separately initialize `GaussianMemoryStream` for the standalone
`StreamingPipeline` API. It is not created by either renderer path above.

## Components and Responsibilities

### ResidentInstanceContractPublisher (resident atlas storage)
- **Files**: `renderer/resident_instance_contract_publisher.h`, `renderer/resident_instance_contract_publisher.cpp`
- **Role**: Owns the resident path's real GPU storage. Builds and uploads the
  `resident_atlas_gaussian_buffer` (plus its quantized variant) that the
  instance pipeline actually binds, applying `ResidentAtlasBudget` importance
  subsetting when the asset exceeds the resident VRAM cap.
- **Entry point**: `GaussianSplatRenderer::_publish_resident_direct_data_contract()`
  calls `ResidentInstanceContractPublisher::publish_resident_direct_data_contract()`.

### GPUSortingPipeline (sort-key / sorted-indices buffers)
- **Files**: `interfaces/gpu_sorting_pipeline.h`, `interfaces/gpu_sorting_pipeline.cpp`
- **Role**: Owns the only sort-key and sorted-indices buffers a renderer has, next to its sorter's
  internal buffers. Every route (HLOD, objects only, chunk streaming, the CPU-sort upload) sorts in them.
- **Memory tracking**: `get_allocated_buffer_bytes()` is the `SORT` source of the route-owned ledger;
  `estimate_buffer_bytes()` prices the same buffers in the admission.

### GPUBufferManager (not used by the renderer)
- **Files**: `renderer/gpu_buffer_manager.h`, `renderer/gpu_buffer_manager.cpp`
- **Role**: A double-buffered Gaussian, sort-key and index store for scripts that drive it themselves
  (ClassDB). The renderer does not create one: until #1697 every renderer allocated its two sort
  buffer sets (24 B per `max_splats`), of which at most one was ever read and neither was needed.

### StreamingUploadPipeline (streamed uploads)
- **Files**: `core/streaming_upload_pipeline.h`, `core/streaming_upload_pipeline.cpp`
- **Role**: Owned by `GaussianStreamingSystem` (its `upload_pipeline` member).
  Runs pack worker threads that snapshot/compress chunk payloads plus an
  upload queue that writes them into the streaming path's `persistent_buffer`
  (see [Persistent Buffer Right-Sizing](#persistent-buffer-right-sizing)).
  This is the real streaming upload path.
- **Memory tracking**: Exposes pack/upload telemetry (bytes, queue depth, latency) via `PackTelemetry`; does **not** decide budgets.

### GaussianMemoryStream (standalone uploader)
- **Files**: `renderer/gpu_memory_stream.h`, `renderer/gpu_memory_stream.cpp`
- **Role**: An explicitly initialized uploader used by the standalone `StreamingPipeline` API.
  The renderer does not instantiate, initialize or attach it. Production chunk uploads
  use `StreamingUploadPipeline` and the persistent atlas; the draw budget does not
  allocate a second triple buffer or recreate the streaming system when it grows.
  `GaussianStreamingSystem::attach_memory_stream()` remains available to explicit
  callers: it forwards frame notifications and task-debug queries, not chunk uploads.
- **Real allocations**: `initialize()` creates three independent storage-buffer RIDs,
  each `align_up(max_gaussians * (sizeof(PackedGaussian) + sizeof(uint32_t)), 256)`
  bytes. `buffer_size_mb` sizes a CPU accounting table, not a separately allocated
  GPU arena and not a cap on those three buffers. A pool hit still creates a buffer.
  Failure releases every acquired RID and accounting reservation and returns an error.
  An already initialized stream must be shut down before initializing it again.
- **Accounting**: `get_allocated_memory_mb()` sums buffer capacities; `get_used_memory_mb()`
  sums uploaded payload bytes in the slots. Both return whole MiB. The standalone
  `peak_memory_mb` statistic tracks that payload occupancy, not reserved VRAM or
  device-heap usage. CPU pool free space must not be added to GPU allocation bytes.
- **Compaction**: Merges adjacent free accounting blocks only. It never relocates GPU
  bytes or live owners; unsafe defragmentation remains disabled (#73).

Production monitor `streaming_bytes_uploaded_mb` and its retained
`memory_stream_total_bytes_uploaded_mb` alias read the real upload pipeline's
`upload_bytes_total`. Standalone-only download, buffer-switch, stall and pool/peak
monitors have no producer on this route and return `-1` (unavailable); the overlay
shows `n/a`. Evicted bytes are not downloads. The renderer's async-upload setter/getter
retain their compatibility setting; this flag does not control the production pipeline.

### GaussianStreamingSystem + VRAMBudgetRegulator (budgeting)
- **Files**: `core/gaussian_streaming.h`, `core/gaussian_streaming.cpp`
- **Role**: Owns the chunk route's budget policy and eviction/LOD decisions. This is the **only** place that regulates the chunk budget. It reports its footprint to the `DeviceVramLedger` below, which does not act on it yet.
- **Key structs**: `VRAMBudgetConfig`, `VRAMBudgetRegulator`, `BudgetState`.
- **Persistent buffer sizing**: see [Persistent Buffer Right-Sizing](#persistent-buffer-right-sizing) below.

### DeviceVramLedger (the device ledger, BV-11)
- **Files**: `renderer/device_vram_ledger.h`; one instance in the renderer's resource state, fed by `renderer/resident_instance_contract_publisher.cpp`.
- **Role**: The only owner of the GS share of the device heap (0.60), the resident atlas limit, the measured device bytes the HLOD route is admitted against, and their split by category. ADR `docs/architecture/adr-beyond-vram-worlds.md` D-11.
- **Counting**: `observe_device_bytes()` is the admission basis. `report(cat, bytes)` replaces and only explains that measurement. `reserve(cat, bytes)` pre-flights what is not allocated yet. Nothing is counted twice.
- **Enforcement**: Enforced on the HLOD route. Report-only on the chunk route until Step C: `CHUNK_POOL` never refuses and only counts `report_only_overruns`.
- **Diagnostics**: `device_vram_ledger` in the debug stats. `hlod_owned_byte_upper_bound` and its aliases read the ledger.

## Budget Configuration Flow

1. **Defaults** are defined in ProjectSettings via `core/gaussian_splat_manager.cpp`.
2. **Tier presets** apply caps through `QualityTierConfig` and `GaussianSplatNode3D::_apply_quality_tier_limits`.
3. **Per-node overrides** are assembled in `GaussianSplatNode3D::_apply_renderer_settings` and passed into the streaming system via `ConfigOverrides`.
4. **Streaming system** applies overrides to the `VRAMBudgetRegulator` and drives eviction based on usage.

This flow prevents duplication: only the streaming system enforces VRAM budget policy, while buffer managers expose usage stats.

## Persistent Buffer Right-Sizing

The streaming path keeps **one** GPU storage buffer (`persistent_buffer`,
sized once at `GaussianStreamingSystem::initialize()`) that backs every
resident chunk via the atlas allocator. Sizing policy:

1. Start from `asset_chunks = chunks.size()` — the actual number of chunks
   the loaded asset requires, **not** the regulated maximum.
2. Add a 25 percent growth headroom (`MAX(2, asset_chunks / 4)`) so the first
   eviction-pressure event does not immediately force a grow.
3. Clamp to `MAX(initial_capacity, STREAMING_DEFAULT_MIN_CHUNKS_IN_VRAM)` so
   tiny assets still get a usable working set.
4. Cap at `effective_max_chunks` (the budget regulator's current ceiling) so
   the buffer can never exceed the regulated maximum.

The resulting size is recorded as `streaming_initial_capacity` and the buffer
is named `GS_Streaming_PersistentBuffer` for tooling visibility. See
`GaussianStreamingSystem::initialize` in `core/gaussian_streaming.cpp` for the
exact computation.

### Growth Path

When the atlas allocator reports it cannot fit the requested loaded-chunk
count, `GaussianStreamingSystem::_try_grow_persistent_buffer_for_atlas_pressure`
calls `_grow_persistent_buffer(target)`. Growth:

- Allocates a larger storage buffer on the upload device.
- Copies the live region (`persistent_buffer_size` bytes) from the old
  buffer into the new one via `RenderingDevice::buffer_copy`, so currently
  resident chunks remain valid.
- Frees the old buffer, updates `persistent_buffer_size`, and resizes the
  atlas allocator with `resize_preserve` so existing slot indices stay
  stable across the grow.
- Refuses any grow that would exceed `UINT32_MAX` bytes (the
  `RenderingDevice` 32-bit addressing limit) or the regulated chunk ceiling.

Each successful grow increments `streaming_grow_count`.

### Diagnostics Surface

`RenderDiagnosticsOrchestrator` exposes three persistent-buffer metrics
(`renderer/render_diagnostics_orchestrator.cpp`):

| Metric | Meaning |
| --- | --- |
| `streaming_initial_capacity` | Atlas pages (1,024 splats each) reserved at init, after right-sizing and the byte-budget clamp (#1088). |
| `streaming_current_capacity` | Atlas pages the persistent buffer currently holds (#1088). |
| `streaming_grow_count` | Number of in-place grows since init. |

A non-zero `streaming_grow_count` for a stable scene is a tuning signal:
either the asset's chunk count was under-estimated at import time, or the
budget regulator is being driven harder than the initial headroom can
absorb. Neither is a correctness bug; the grow path is the supported
mechanism for handling it.

User-facing summary of these settings and metrics:
[Performance Dashboard](../../docs/performance/index.md).

## When to Use Which Path

- **Resident path** (`ResidentInstanceContractPublisher`): small/medium datasets, no streaming, lower per-frame overhead.
- **Streaming path** (`StreamingUploadPipeline` + `GaussianStreamingSystem`): large datasets, dynamic loading, budget-aware eviction.

## Debugging and Metrics

- **Budget warnings**: `GaussianStreamingSystem::is_vram_budget_warning_active()`
- **Budget stats**: `GaussianStreamingSystem::get_vram_debug_stats()`
- **Stream usage**: `StreamingUploadPipeline::telemetry` (pack/upload bytes, queue depth, latency)
- **Resident usage**: `GPUSortingPipeline::get_allocated_buffer_bytes()` for the sort buffers; resident atlas size is tracked via `resident_atlas_gaussian_buffer_size` on the renderer's resource state

For the per-owner lifetime contract of each buffer in this subsystem (who creates, who destroys, idempotency, threading), see [`docs/architecture/renderer-lifetime-ownership.md`](../../docs/architecture/renderer-lifetime-ownership.md).

## Notes for Future Refactors

- Avoid moving budget logic into `GPUBufferManager` or `GaussianMemoryStream`; the regulator in `core/gaussian_streaming.*` is the single source of truth.
- If a unified memory subsystem is introduced later, preserve the separation between **budget policy** and **buffer allocation**.
- The persistent buffer is **right-sized from the loaded asset**, not from the regulated maximum. Do not regress this to a fixed-cap allocation: large regulated ceilings are common (gigabytes), but most scenes load a fraction of that, and an oversized persistent buffer is pure waste. Growth is wired into the eviction pressure path; trust it.
- Keep `streaming_initial_capacity`, `streaming_current_capacity`, and `streaming_grow_count` flowing through `RenderDiagnosticsOrchestrator`. They are the only signal a user has that the right-sizing heuristic chose well.
