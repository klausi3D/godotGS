# Memory Subsystem Guide

Related docs: [ARCHITECTURE](ARCHITECTURE.md), [READING_ORDER](READING_ORDER.md), [ABBREVIATIONS](ABBREVIATIONS.md), [README](README.md)

One route draws everything. Its GPU memory has few owners, and one ledger decides how much they may take.

## High-Level Layout

```
GaussianSplatRenderer
  -> ResidentInstanceContractPublisher (atlas of worlds and nodes: resident_atlas_gaussian_buffer)
  -> HlodNodeStreamer (loads the nodes of a streamed world into its atlas on demand)
  -> GPUSortingPipeline (the one sort-key + sorted-indices pair, sized by the route; counted as SORT)
  -> DeviceVramLedger (limits and measures all of them)
```

The standalone script-side uploader and double-buffered store that used to exist
next to them were never created by the renderer and were removed (#1763).

## Components and Responsibilities

### ResidentInstanceContractPublisher (resident atlas storage)
- **Files**: `renderer/resident_instance_contract_publisher.h`, `renderer/resident_instance_contract_publisher.cpp`
- **Role**: Owns the GPU storage of everything that is held whole. Builds and uploads the
  `resident_atlas_gaussian_buffer` (plus its quantized variant) that the
  instance pipeline actually binds, applying `ResidentAtlasBudget` importance
  subsetting when the asset exceeds the resident VRAM cap.
- **Entry point**: `GaussianSplatRenderer::_publish_resident_direct_data_contract()`
  calls `ResidentInstanceContractPublisher::publish_resident_direct_data_contract()`.

### GPUSortingPipeline (sort-key / sorted-indices buffers)
- **Files**: `interfaces/gpu_sorting_pipeline.h`, `interfaces/gpu_sorting_pipeline.cpp`
- **Role**: Owns the only sort-key and sorted-indices buffers a renderer has, next to its sorter's
  internal buffers. Every frame (HLOD, objects only, the CPU-sort upload) sorts in them.
- **Memory tracking**: `get_allocated_buffer_bytes()` is the `SORT` source of the route-owned ledger;
  `estimate_buffer_bytes()` prices the same buffers in the admission.

### HlodNodeStreamer (streamed worlds)
- **Files**: `renderer/hlod_node_streamer.h`, `renderer/hlod_node_streamer.cpp`
- **Role**: Reads the nodes a view needs from the paged package and uploads them into the streamed atlas,
  within the route budget (`rendering/gaussian_splatting/hlod/route_vram_budget_mb`).

The monitor `streaming_bytes_uploaded_mb` and its alias `memory_stream_total_bytes_uploaded_mb`
measured the deleted chunk route and return `-1` (unavailable). The other eight `memory_stream_*` monitors (downloaded MB,
buffer switches, stalls, stall percent, pool hits, pool misses, pool hit rate,
peak memory) are unavailable: they measured a standalone ring-buffer uploader the
renderer never created, which was removed together with its script API (#1763).
They stay registered and always return `-1` (unavailable, never `0`); the overlay
shows `n/a`. Product code has no GPU memory pool and no defragmentation step
(#73). Evicted bytes are not downloads. The renderer's async-upload setter/getter
retain their compatibility setting; this flag does not control the production pipeline.

### DeviceVramLedger (the device ledger, BV-11)
- **Files**: `renderer/device_vram_ledger.h`; one instance in the renderer's resource state, fed by `renderer/resident_instance_contract_publisher.cpp`.
- **Role**: The only owner of the GS share of the device heap (0.60), the resident atlas limit, the measured device bytes the HLOD route is admitted against, and their split by category. ADR `docs/architecture/adr-beyond-vram-worlds.md` D-11.
- **Counting**: `observe_device_bytes()` is the admission basis. `report(cat, bytes)` replaces and only explains that measurement. `reserve(cat, bytes)` pre-flights what is not allocated yet. Nothing is counted twice.
- **Enforcement**: Enforced on the HLOD route. The category `CHUNK_POOL` belonged to the deleted chunk route; nothing reports to it any more.
- **Diagnostics**: `device_vram_ledger` in the debug stats. `hlod_owned_byte_upper_bound` and its aliases read the ledger.

## Budget Configuration Flow

1. **Defaults** are defined in ProjectSettings via `core/gaussian_splat_manager.cpp`.
2. **Tier presets** apply caps through `QualityTierConfig` and `GaussianSplatNode3D::_apply_quality_tier_limits`.
3. **The route budget** is `hlod/route_vram_budget_mb`, capped by the ledger's limit for the device (0 means that limit).
4. **The HLOD route** holds worlds, nodes and frame buffers to it and streams the rest.

This flow prevents duplication: the ledger and the route budget decide, while buffer managers expose usage stats.

## Debugging and Metrics

- **Budget and owners**: `device_vram_ledger` in the renderer's debug stats
- **Resident usage**: `GPUSortingPipeline::get_allocated_buffer_bytes()` for the sort buffers; resident atlas size is tracked via `resident_atlas_gaussian_buffer_size` on the renderer's resource state

For the per-owner lifetime contract of each buffer in this subsystem (who creates, who destroys, idempotency, threading), see [`docs/architecture/renderer-lifetime-ownership.md`](../../docs/architecture/renderer-lifetime-ownership.md).

## Notes for Future Refactors

- Do not move budget logic into buffer owners such as `HlodNodeStreamer` or `GPUSortingPipeline`; the ledger and the route budget decide.
- If a unified memory subsystem is introduced later, preserve the separation between **budget policy** and **buffer allocation**.
