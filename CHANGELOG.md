# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

### Added

- **Automatic detail for splat objects** is available as an opt-in project setting.
  When copies exceed the shared splat limit, the renderer can merge nearby splats
  across each object to keep more copies visible. The source stays intact.
  See [Performance presets](docs/user/manual/performance-presets.md).
- **Sphere effectors can hold splats in a pushed position.** Choose Steady Push on `SphereEffector3D` and animate its
  strength, radius or position. Splat worlds can opt in with `effectors_enabled` and a world-scope effector, without
  a semantic bake. Existing effectors use Wobble. See [Sphere Effector Workflow](docs/api/sphere_effector_workflow.md).
- **Loaded levels can be switched by visibility**. A hidden `GaussianSplatWorld3D` makes way for a visible one in the same
  World3D and comes back when it is shown again. Its GPU memory goes to the visible one, so a level loaded ahead still uploads
  its first splats when it is shown. Two levels shown in turns within half a second do not rebuild every time.
- **Splat worlds can be colour graded.** Assign a `ColorGradingResource` to `rendering/color_grading` on a
  `GaussianSplatWorld3D`. The grade follows the node through level changes, and adjusting it updates the picture without
  rebuilding the world. See [Color Grading Quick Start](docs/features/color-grading-quick-start.md).
- **A node's transform can be baked into its splat world.** The HLOD route places a world by rotation, translation and one
  uniform scale only. With a non-uniform scale, a shear or a reflection it is not drawn (see below). The node says so, and **Bake Transform Into World...** in its inspector writes a new
  world file with the transform applied to every splat. From a script: `GaussianSplatWorld3D.bake_transform()` and
  `create_transformed_world()`. With a path for the new file, large worlds are baked on the disk and may have any size.
- **Quantized worlds that mix colour encodings stay on the HLOD route.** They were moved off it and disappeared next to splat
  objects.
- **The warning of a world in the old format names why the import kept it.** `GaussianSplatWorld3D` repeats the import's reason
  (`paged_v4_refusal`) instead of advising the same import again. A streamed world without an HLOD tree now has a reason too:
  `hlod_reason` is `hlod_file_backed_world_needs_paged_package`, counted in `hlod_file_backed_world_refusals_total`. Next to
  visible splat objects, `hlod_world_producer_reason` of such a world changes with it, from
  `hlod_world_without_snapshot:no_runtime_tree` to
  `hlod_world_without_snapshot:hlod_file_backed_world_needs_paged_package`.
- One startup warning lists the removed `rendering/gaussian_splatting/*` settings that a project still sets. They were ignored silently before.
- Versioned GitHub Pages docs pipeline with media LFS support
- Single-process benchmark orchestrator for unified scene benchmarking
- Visual metrics to synthetic benchmark scenes
- Shader dependency guard and async readback test hardening
- Tile shared-memory raster contract enforcement in editor
- RWLock migration for gaussian core data
- Streaming queue pressure controller and scan throttle
- LOD distance-based chunk reduction (Octree-GS approach)
- Multi-asset atlas registration for streaming
- Per-chunk quantization (Unity-inspired 4x compression)
- Animation state machine with keyframe interpolation and clip blending
- Color grading bake/restore workflow on GaussianSplatNode3D
- Documentation: streaming feature guide, animation feature guide, expanded performance presets
- Renderer diagnostics destroy hook plus cull/sort short-circuit on empty frames (#331)
- Visual-compare helper for compositor regression captures (#332)
- GPU test harness Phases 1-3 with `--gs-gpu-test` entrypoint, `tests/ci/run_gpu_harness.py` supervisor, doctest visual lane in `.github/workflows/baseline_qa.yml`, and seeded captures under `tests/visual_baselines/` (#333)
- Per-phase startup-time trace via `GS_STARTUP_SCOPE` RAII timer and `[StartupTrace]` log lines, gated by `rendering/gaussian_splatting/diagnostics/startup_trace` (default on) (#342)
- Persistent SPIR-V disk cache (`modules/gaussian_splatting/renderer/spirv_disk_cache.{cpp,h}`) (#343)
- Pre-created graphics raster pipeline at init to eliminate first-frame stall (#345)
- **Colour, glow and regions of a splat object can be animated with an `AnimationPlayer`**. `GaussianSplatNode3D` has the
  new properties `tint`, `tint_strength`, `emission` and, for every region of its asset, `regions/<name>/tint`,
  `/tint_strength`, `/emission`, `/opacity`, `/wind_enabled`, `/cast_shadow` and `/highlight`. They appear in the inspector,
  take interpolated value tracks and are saved with the scene. They read and write the same overrides as `set_tint()`,
  `set_emissive()` and `set_region_override()`, which keep working; overrides that a `@tool` script sets
  with those methods are therefore now saved with the scene as well. Existing scenes load unchanged. See
  docs/features/animation.md.
- **Colour, glow and regions of a splat world can be animated, too**. `GaussianSplatWorld3D` has the same properties `tint`,
  `tint_strength`, `emission` and `regions/<name>/...` as `GaussianSplatNode3D`. Its regions are those in the world's metadata.
- **Collision shapes from splats**. `GaussianSplatCollisionBaker.bake_asset()` turns a `GaussianSplatAsset` into a
  `ConcavePolygonShape3D` for static bodies or a `ConvexPolygonShape3D` for moving ones. The shape lies on the splats to
  within about half a voxel, and a bake that finds nothing solid returns an error instead of an empty shape. Flat areas are
  merged into large triangles, within `GaussianSplatCollisionSettings.max_simplify_error`. From script only; there is no
  import option yet. See [Collision](docs/features/collision.md)
- **Walking on large splat worlds**. `GaussianSplatCollisionBaker.bake_world()` bakes a paged world into collision tiles, and
  the new node `GaussianSplatCollision3D` loads them around characters and other bodies on worker threads. Missing tiles and
  tiles from another version of the world are reported by error and signal. Only one bake at a time works in a folder. After a
  crash during a bake, the error message names the subfolder to delete
- **Splat objects follow Godot's physics interpolation**. With `physics/common/physics_interpolation` on, a
  `GaussianSplatNode3D` on a physics body is drawn at the body's interpolated pose in every frame, like a mesh, with its
  shadow and its wind. Before, it jumped from tick to tick beside smoothly moving meshes. `reset_physics_interpolation()`
  works as for meshes. Ray queries keep using the pose of the last physics tick, as Godot's physics queries do. Nothing
  changes with interpolation off.
- **Splat worlds and sphere effectors follow physics interpolation, too**. A `GaussianSplatWorld3D` on the HLOD route, such as
  a moving platform, and a `SphereEffector3D`, such as a player who bends grass, are drawn at the interpolated pose of their
  physics body. Before, both stepped from tick to tick. A hidden effector still acts, but without interpolation.
- **Many splat objects cost far less CPU time**. Every `GaussianSplatNode3D` repeated its whole set-up in every frame: it read
  36 project settings, built four camera frustums and registered itself with the RenderingServer again. Without physics
  interpolation, every object that moved also made the scene director compute the wind margin again from all objects. Nodes
  now send only what changed, and share the camera's frustum. A frame with 1000 objects took 19 to 29 ms at rest and 159 to
  188 ms in motion, and takes about 4 and 6 ms now (RTX 3090 workstation).
  `GaussianSplatManager.get_global_stats()` counts this work in `node_instance_values_sent` and `node_frustums_built`.
- **Splats no longer darken half a room under an omni lamp**. A splat object or world in front of one face of an omni lamp's
  shadow cube also cast large black areas onto what the neighbouring faces see. A splat now casts only into the views that
  its extent reaches. Spot lights use the same test.
- `GaussianSplatHlodAutoTree.build()` takes the GSQ parameters as `codec_params` (#1821), for example 8 bits for the spherical
  harmonics. The default values, and packages built with them, are the same as before.
- `GaussianSplatHlodAutoTree.build()` leaves splats marked as islands in the world when `ignore_island_marks` is on.

### Changed

- **Splat objects no longer disappear at 500,000 splats.** The Balanced and Quality presets of `GaussianSplatNode3D` now allow
  4,000,000 object splats in a view, before 500,000 and 1,000,000. An object above the limit, or the objects beyond it, are
  still left out whole. A scene without a splat world may use the video memory that the renderer has for splats (60 % of the
  card), not only 512 MiB, unless the project sets `rendering/gaussian_splatting/lod/hlod_whole_tree_vram_budget_mb`. A node
  that is not drawn shows a warning in the scene tree with the numbers and what to do, and the Output panel names it once.
  The video memory for sorting follows the objects of the scene, so a small scene needs no more than before. Scenes with
  more objects in view than before take longer to draw, because the missing ones are there now. Set Custom and a lower
  `quality/max_splat_count` to go back.
- **Placed splat objects keep more detail at a distance.** The default for
  `rendering/gaussian_splatting/lod/min_screen_size_pixels` drops from 1.5 to 1.0. Projects without a saved
  override inherit the new value and may draw more splats. Set it to 1.5 to restore the previous cutoff.
  Smaller splats can still disappear together. The HLOD refinement limit for worlds is unchanged. (Refs #1972)
- **Gaussian splat performance tools distinguish measured timings from missing samples.** GPU timing monitors return
  `-1` for unavailable samples. Benchmark JSON records them as `null`, and the performance overlay shows `n/a`.
  The overlay adds Cull, Projection, Pre-sort, Composite, Splat depth and Transparent order rows.
  The debug HUD shows the tile renderer’s total device
  allocation in MiB.
- **Performance telemetry names changed.** `gaussian_splatting/gpu_time_cull_ms` is now
  `gaussian_splatting/cpu_cull_time_ms`. The diagnostics keys `gpu_utilization_percent` and
  `gpu_performance.utilization_percent` are now `gpu_frame_completion_percent` and
  `gpu_performance.frame_completion_percent`. They report the percentage of tracked submitted frames that completed.
- **Unused performance telemetry was removed.** The diagnostic fields `buffer_upload_time_ms`,
  `uploaded_splat_count`, `gpu_memory_usage_mb` and the raster timing field `submission_cpu_ms` had no producer.
  The retired chunk route’s custom monitors were removed: `gaussian_splatting/streaming_loaded_chunks`,
  `gaussian_splatting/streaming_atlas_published_chunks`, `gaussian_splatting/streaming_chunks_loaded_this_frame`,
  `gaussian_splatting/streaming_chunks_evicted_this_frame`, `gaussian_splatting/streaming_vram_chunk_cap_hit`, and
  `gaussian_splatting/streaming_queue_pressure_active`.

- **A world with its splats in memory is replaced without a long frame.** When a `GaussianSplatWorld3D` that draws a world gets
  another baked one, or a new tree after an edit, a worker prepares it and it is uploaded in portions of at most 8 MiB per frame.
  The old picture stays until the new one is complete. `world` returns the new world at once, `get_edit_status()` is
  `EDIT_STATUS_UPDATING` until it is drawn, `edit_status_changed` tells when, and rays meet the drawn world. `apply_world()` still
  shows it at once. Until it is shown, both worlds need memory.
  - **A paged world, which is what an import gives,** is loaded beside the drawn one, too: what the views show of it, and it is
    shown as soon as that is there. One second after its coarsest level is loaded it is shown in any case, then coarser at first. The
    picture was empty for 2 to 4 frames before. It needs room in the route's budget beside the old world, or it comes as before.
  - **As before, in one frame:** worlds without an HLOD tree, worlds that do not fit in the route's budget beside the drawn one,
    the first world of a node, hidden nodes and the editor.
- **Removed: the monitors, statistics and overlay rows of the chunk-streaming route.** Nothing has filled them since that route is
  gone. The monitors and statistics had fixed values, mostly 0, and the overlay rows read n/a.
  - **79 performance monitors** `gaussian_splatting/...`. A script that calls `Performance.get_custom_monitor()` with one of these names
    gets an error now; ask `Performance.has_custom_monitor()` first. Removed:
    `vram_current_usage_mb`, `vram_budget_mb`, `vram_usage_percent`, `vram_current_max_chunks`, `vram_loaded_chunks`,
    `vram_loaded_this_frame`, `vram_budget_warning_active`, `vram_regulation_adjustments`, `vram_thrashing_events`,
    `streaming_invalid_camera_inputs`, `streaming_resident_chunks`, `streaming_frustum_culled_chunks`,
    `streaming_vram_usage_mb`, `streaming_buffer_capacity_splats`, `streaming_effective_splat_count`,
    `streaming_visible_change_ratio`, `streaming_lod_blend_factor`, `streaming_sh_band_level`, `streaming_bytes_uploaded_mb`,
    `streaming_buffer_switches`, `streaming_effective_upload_cap_mb_per_frame`,
    `streaming_effective_upload_cap_mb_per_slice`, `streaming_effective_upload_cap_mb_per_second`,
    `streaming_effective_vram_budget_mb`, `streaming_effective_vram_max_chunks`, `lod_current_level`,
    `lod_distance_multiplier`, `lod_target_distance`, `lod_hysteresis_zone`, `lod_blend_distance`,
    `lod_transitions_this_frame`, `lod_splat_skip_factor`, `lod_opacity_multiplier`, `lod_effective_count_after_skip`,
    `lod_chunk_blend_factors_avg`, `lod_chunks_in_transition`, `lod_quality_degradation_active`,
    `memory_stream_total_bytes_uploaded_mb`, `memory_stream_total_bytes_downloaded_mb`, `memory_stream_buffer_switches`,
    `memory_stream_stalls`, `memory_stream_stall_percent`, `memory_stream_pool_hits`, `memory_stream_pool_misses`,
    `memory_stream_pool_hit_rate_pct`, `memory_stream_peak_memory_mb`, `chunk_prefetch_hits`, `chunk_prefetch_misses`,
    `chunk_prefetch_efficiency_pct`, `chunk_camera_velocity`, `chunk_average_load_time_ms`, `chunk_upload_queue_depth`,
    `chunk_pack_jobs_in_flight`, `chunk_total_capacity_mb`, `pack_avg_time_ms`, `pack_max_time_ms`, `pack_jobs_completed`,
    `upload_mb_this_frame`, `upload_chunks_this_frame`, `lod_min_chunk_distance`, `lod_max_chunk_distance`,
    `lod_avg_chunk_distance`, `lod_reduction_ratio_pct`, `lod_level_0_chunk_count`, `lod_sh_band_3_chunk_count`,
    `lod_sh_band_4_chunk_count`, `sh_compression_raw_mb`, `sh_compression_compressed_mb`, `sh_compression_ratio_pct`,
    `streaming_monitor_ready`, `streaming_runtime_capacity_zero`, `streaming_runtime_buffer_invalid`,
    `streaming_total_chunks`, `streaming_visible_chunks`, `streaming_visible_count`, `streaming_upload_frame_cap_hit`,
    `streaming_upload_bandwidth_cap_hit`, `streaming_chunk_load_cap_hit`, `vram_evicted_this_frame`.
  - These 6 monitors stay registered for now because the open-world proof of this repository reads them. They always read 0:
    `streaming_loaded_chunks`, `streaming_atlas_published_chunks`, `streaming_chunks_loaded_this_frame`,
    `streaming_chunks_evicted_this_frame`, `streaming_vram_chunk_cap_hit`, `streaming_queue_pressure_active`.
  - **34 keys of `GaussianSplatRenderer.get_render_stats()`**:
    `streaming_diagnostics_category`, `streaming_diagnostics_reason`,
    `streaming_diagnostics_fingerprint`, `streaming_diagnostics_has_failure`, `streaming_cap_tier_preset`,
    `streaming_cap_tier_active`, `streaming_effective_upload_cap_mb_per_frame`,
    `streaming_effective_upload_cap_mb_per_slice`, `streaming_effective_upload_cap_mb_per_second`,
    `streaming_effective_vram_budget_mb`, `streaming_effective_vram_min_chunks`, `streaming_effective_vram_max_chunks`,
    `streaming_requested_vram_budget_mb`, `streaming_cap_source_upload_mb_per_frame`,
    `streaming_cap_source_upload_mb_per_slice`, `streaming_cap_source_upload_mb_per_second`,
    `streaming_cap_source_vram_budget_mb`, `streaming_requested_cap_source_vram_budget_mb`,
    `streaming_cap_source_vram_min_chunks`, `streaming_cap_source_vram_max_chunks`,
    `streaming_vram_budget_capacity_verified`, `streaming_vram_budget_unknown_capacity_fallback`,
    `streaming_vram_budget_unverified`, `streaming_upload_frame_cap_hit`, `streaming_upload_slice_cap_hit`,
    `streaming_upload_bandwidth_cap_hit`, `streaming_chunk_load_cap_hit`, `streaming_vram_chunk_cap_hit`,
    `streaming_queue_pressure_active`, `streaming_queue_pressure_frames`, `streaming_vram_cap_hit_frames`,
    `streaming_initial_capacity`, `streaming_current_capacity`, `streaming_grow_count`.
    In `device_vram_ledger`, `report_only_overruns` and `live.chunk_pool` are gone.
  - **`GaussianSplatPerformanceOverlay`** has no LOD, streaming and SH compression sections and no streaming rows under device VRAM.
    The constants `SECTION_LOD`, `SECTION_STREAMING` and `SECTION_SH_COMPRESSION` are gone, `SECTION_ALL` and `SECTION_DEFAULT`
    are 1599. The other constants keep their values, so saved scenes load unchanged. `get_snapshot()` has no `lod`,
    `streaming` and `sh_compression` entries, and `device_vram` has no `streaming_*` keys.
  - The numbers of the route that draws are in `get_render_stats()` under `hlod_*`.
- **Loading a splat world no longer uploads its splats twice.** The renderer packed every world in memory into a second GPU
  buffer that nothing read. It cost loading time on the main thread and 176 bytes of GPU memory per splat.
  - `total_gaussians`, `total_memory_mb` and `buffer_count` of `GaussianSplatManager.get_global_stats()` counted that buffer. Now
    they are always 0: the manager holds no splat buffers. The keys stay for scripts that read them.
    `get_render_stats()` of the renderer has the splats that are drawn. Both debug displays name the line "Dynamic asset buffers".
  - The error that names the first invalid splat (for example `Gaussian[17] has invalid scale`) comes when a world without an
    HLOD tree gets its tree. A world in memory that already has a tree, from `bake_hlod()`, no longer prints it when it is shown.
- **A `GaussianSplatWorld3D` with a non-uniform scale, a shear or a reflection is not drawn.** The HLOD route cannot place such a
  world. It was drawn as if the node had no transform, so it stood in the wrong place, and it disappeared next to a splat object. A
  paged world was also loaded into memory whole. Now it is never drawn wrong: the node prints an error once and shows a warning in the scene tree.
  - *What to do:* apply the transform to the splats, with **Bake Transform Into World...** in the inspector or from a script. The node
    then shows the new world and has no transform; the original file is kept.

    ```gdscript
    @onready var world: GaussianSplatWorld3D = $World

    func _ready() -> void:
        world.scale = Vector3(1.0, 2.0, 1.0) # Not drawn.
        world.bake_transform("res://world_stretched.gsplatworld") # Drawn, twice as high.
    ```

    Bake once, in the editor, and save the scene: the file must not exist yet, and `res://` cannot be written in an exported game.
    Rotation, translation and one positive scale for all three axes need nothing of this and may change every frame.
  - `hlod_reason` is `hlod_world_transform_unsupported`, now for a paged world too; `hlod_paged_non_rigid_world_transform` is gone. A
    world that is not on the HLOD route for another reason keeps that reason: one in an old file or one whose import failed.
  - A ray query (`GaussianSplatSceneDirector.intersect_ray()`) ignores such a world and does not report `partial` for it.
- **A world no longer leaves the HLOD route while it is shown, and a node never loads a paged world into memory.** The two causes
  that were left could not occur any more. The render stats `hlod_auto_route_demotions` and `hlod_auto_route_demotion_cause` and the
  `hlod_reason` value `hlod_auto_route_demoted:<cause>` are gone.
  - A world at an extreme scale (about 1e-15 or 7e12) could pass the node's check and fail the renderer's. The node now asks both
    and says that the world is not drawn.
- **Two project settings are removed**: `rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled` and
  `rendering/gaussian_splatting/streaming/route_policy`. They chose between two routes, and there is one. A project that still sets
  one gets a warning at startup. With the first one set to `false`, a world was drawn from memory; now it takes the HLOD route.
  Setting one from a script while the game runs has no effect any more either. An export now also ends with an error for a project
  that had set the first one to `false`, if it packs a large world without a tree or a world with an animation state machine.
  `get_render_stats()` no longer has `requested_route_policy` and `requested_route_policy_source`.
- **Breaking: the script classes `GaussianStreamingSystem` and `VRAMBudgetRegulator` are removed**, without a replacement, together
  with the code of the chunk-streaming route. A script that names one no longer compiles; remove the code, also where it
  loaded data ahead. Worlds load through the HLOD route: assign the world to a `GaussianSplatWorld3D`, and the route reads what the
  camera needs from the disk. Alpha API, removed without deprecation (docs/development/api-stability.md).
- **The chunk-streaming route no longer draws anything**. The HLOD route draws every world it can; the renderer does not
  start the older route any more, and its code and its settings are gone.
  - A world streamed from an old file (version 3 loaded without the importer, or an import made before version 8) is **not
    drawn**. The node and the export say so; `hlod_reason` is `hlod_file_backed_world_needs_paged_package` or
    `hlod_file_backed_tree_needs_paged_bake`. Open the project once so that the editor imports the file again, or write a
    package with `GaussianSplatWorld.bake_hlod()` and then `save_hlod_paged()`.
  - A world in memory without a tree and with more than 300,000 splats is drawn directly from memory, thinned with a warning
    if it does not fit the budget. Save it as a `.gsplatworld` and import it, or call `bake_hlod()`.
  - **The 41 settings of that route are removed, also explicit limits.** A project that still sets them loads normally. One with
    `streaming/vram_budget_mb = 1024` is no longer held to 1 GiB. Set `rendering/gaussian_splatting/hlod/route_vram_budget_mb`
    instead (0, the default, is the limit of the graphics card). No value is carried over; one warning at startup lists those that a
    project still sets. `lod/debug_visualization`, the older name of `lod/diagnostic_logging`, is removed as well. All below `rendering/gaussian_splatting/`:
    - `streaming/`: `async_pack_enabled`, `auto_regulate_enabled`, `chunk_frustum_culling_enabled`, `chunk_frustum_padding`, `eviction_hysteresis_frames`, `max_chunk_loads_per_frame`, `max_chunks_in_vram`, `max_evictions_per_frame`, `max_pack_jobs_in_flight`, `max_prefetch_chunk_scan_per_frame`, `max_prefetch_loads_per_frame`, `max_sync_fallback_loads_per_frame`, `max_sync_fallback_queue_size`, `max_upload_mb_per_frame`, `max_upload_mb_per_second`, `max_upload_mb_per_slice`, `max_visible_chunk_scan_per_frame`, `min_chunks_in_vram`, `pack_worker_threads`, `predictive_prefetch_enabled`, `prefetch_lookahead_distance`, `queue_pressure_candidate_scan_throttle_enabled`, `queue_pressure_candidate_scan_throttle_min_queue_depth`, `queue_pressure_prefetch_scan_cap`, `queue_pressure_visible_scan_cap`, `regulation_step_percent`, `validate_upload_payload_checksums`, `vram_budget_mb`, `vram_warning_threshold_percent`, `zero_visible_recovery_cooldown_frames`, `zero_visible_recovery_log_interval_frames`, `zero_visible_recovery_mode`, `zero_visible_recovery_trigger_frames`
    - `lod/`: `blend_distance`, `blend_enabled`, `diagnostic_logging`, `hysteresis_zone`, `num_levels`, `opacity_fade_enabled`, `sh_reduction_enabled`, `splat_skip_enabled`
    - The property `rendering/async_upload_enabled` of `GaussianSplatWorld3D` has no effect either.
  - A frame without anything to draw reports `COMMON.SKIP.RESIDENT_NOT_FEASIBLE.*` instead of `COMMON.SKIP.STREAMING_NOT_READY.*`.
  - A ray query past a world that is only in an old file no longer reports `partial`, because nothing of that world is still to come.
- **A world whose import fails is empty, and says why**. The importer wrote the old format for such a source, which nothing draws any
  more. Now the import reports an error and writes a world without splats, so scenes keep their reference. `GaussianSplatWorld3D` and
  the export name the reason, `hlod_reason` is `hlod_world_import_failed`, and a script finds it in
  `GaussianSplatWorld.metadata["gs_import_failure"]`. Saving a scene, `ResourceSaver`,
  `save_hlod_paged()` and `save_to_file()` refuse to write the empty world, so they leave the source alone, also after a script
  gave the world new data without splats (#1874).
  - Damaged files and Git LFS pointers whose file was not fetched are handled the same way. Their import failed before, and a scene
    that was saved then lost its world.
  - Repair the source and import it again: the world appears without a change to the scenes. After a full disk or a busy file the next
    three starts of the editor import it again by themselves.
  - The import option `hlod/world_format` is gone, because a package is the only output. A stored `Streamable Copy` is ignored, with a
    warning for each world.
- **`GaussianAnimationStateMachine` is deprecated**. Nothing ever drew it. `AnimationPlayer` is the way to animate splats.
  Projects and files that contain one still load, and nothing is removed.
- **A command line export ends with exit code 1 if it packs a world that the exported game cannot draw**: one in the old
  format, a streamed one without a tree, one without a valid import, or a paged package that the preset would encrypt. Up to
  now it printed the error and ended with 0, so build scripts passed. They now see the failure. The export's files are
  written as before. To export without such a world, name it in the preset's exclude filter.
- **Every `.gsplatworld` is imported again** (importer version 8 to 9), for two reasons:
  - Merged levels are baked with the new rule (#1741, below), so distant parts of a world are brighter than in a package of version 8.
    A source that already has an HLOD tree, or is a package itself, keeps its levels: build it again where it comes from.
  - More sources become packages, which the HLOD route draws next to splat objects: GSQ worlds whose exact package would need more
    than 1 GiB, GSQ worlds with metadata of the project, large worlds in old formats with such metadata, and large GSQ worlds with
    marked islands. They stayed in the old format before. Large GSQ worlds are packed as GSQ again, with 8 bits for the spherical
    harmonics; such a package is 11 to 13 percent larger than with the default bits. If the splats
    differ in area, alpha, brush values, palette or colour encoding, the package is exact.
  - GSQ sources over that size with finer parameters than the GSQ default had an exact package in version 8. They are packed as GSQ
    again now, with 8 bits for the spherical harmonics and the finer position step of the source.
  - When an automatic import cannot build the package, for example on a full disk, a package from the previous import of the same
    source stays, and an error says so. Without one the importer writes the empty world described above.
  - *What to do:* open the project once, commit the `.import` files if they changed, and export the game again. PLY and SPZ files are
    not imported again: they have no merged levels.
  - Still no package, but an empty world and an error that says why: worlds whose tree has instances, damaged files, worlds with more than 16 MiB
    of metadata (island ids do not count), with too many different regions in one place, or with a splat extremely far away, and
    imports that run out of memory, time or disk space.
- **A game can edit the splats of a shown world without losing the world.** This is for worlds in memory
  (`GaussianSplatWorld.gaussian_data`) up to 300,000 splats that have no HLOD tree of their own. After
  `GaussianData.commit_runtime_changes()` or a setter, the world left the HLOD route until `apply_world()` baked its tree again
  on the main thread, and beside splat objects it disappeared. Now a worker bakes the new tree, once for all edits of a frame,
  and the world before the edit is drawn until that is complete. A world that comes back to the screen earlier, for example
  after another one had its place, shows its state before the edit for that moment, too.
  - A world with a tree from `bake_hlod()` is drawn as it was before the edit until `bake_hlod()` runs again. It disappeared
    before.
  - Edits that are not committed (`set_runtime_*`, `apply_brush_stroke()`) are not drawn, as before, but they no longer take the
    world off the HLOD route.
  - `GaussianSplatWorld3D.get_edit_status()` and the signal `edit_status_changed` say what is drawn of an edit, so a script can wait
    for it. Experimental.
  - `save_hlod_paged()` refuses a world with edits that are not committed.
  - Render stats: `hlod_outdated_worlds` (worlds drawn as before an edit) and `hlod_uncommitted_edit_worlds`, each with a
    `_total`, `hlod_last_outdated_usec`, and `hlod_auto_tree_background_builds_total`. The node warns when a bake is refused.
    The refusal `hlod_auto_tree_source_edited` is gone.
- **Colors of runtime edits are visible colors now.** `GaussianData.set_runtime_color()`, `apply_color_range()` and
  `apply_brush_stroke()` wrote the color into the splat as a coefficient, so `Color.BLACK` became a middle grey, and the same color
  looked different on splats with another encoding. `commit_runtime_changes()` converts it now. *What to do:* a script that
  subtracted 0.5 to make up for it must pass the color itself. Splats with the legacy encoding can only show values between -0.25
  and 1.25; others become the nearest one.
  - Undoing a brush stroke (`restore_brush_stroke()`) before a commit gives back the exact splats and leaves no edit behind.
- `GaussianSplatWorld.save_hlod_paged()` says what to do when a world is over the 1 GiB limit in memory, not only its key
  (`hlod_cpu_admission_limit`).
- `GaussianSplatHlodAutoTree.build()` keeps the metadata a project stored in a world. It dropped every key but `regions` and
  `islands`. The only key that stays behind is `gs_generator`, the digests of a generated plain file.
- **Merged HLOD levels lose much less of the light of the leaves they replace** (#1741). An interior splat now carries
  the coverage of its members seen along its normal (estimated from their pairwise overlap), instead of
  `1 - exp(-M / C)`, which kept only 0.66 to 0.97 of it per merge, so coarse levels got darker level by level. The
  two largest axes may now widen up to 1.5x (before 1.25x) before opacity saturates at 0.99; the layer merges for
  thin sheets keep their 1.10 and 1.0 limits. Coarse levels of a dense ground still get somewhat darker, because a
  merged splat also spreads into neighbouring cells that are covered already; the ADR (§6.3) gives the measured
  numbers per level. Worlds must be baked again to see it; importer version 9 (above) imports them
  again. New bakes carry bake rule 5 (plain), 6 (layer) or 7 (quality) instead of
  1, 4 or 3, so old and new worlds can be told apart; worlds with the old numbers still load and draw as before.
  Beside a cell too full for one leaf, every neighbouring cell over a quarter leaf is now split once into leaves, so it
  gets one merged level of its own instead of keeping full detail whenever its neighbour refines; a compact cluster
  whose splats lie in one octant stays a leaf. As a consequence, an interior node can be as small as 4,097 splats. The
  refusal `hlod_region_encoding_merge_target_exceeded` (more than one distinct semantic region / DC encoding group per
  four splats of a node) can therefore hit such a node with 1,025 groups, where before it took 4,097. The message now
  names the node, its groups and the allowed number (#1837 tracks keeping such a node a leaf instead). The parent of
  beside cells can refuse too, since a beside cell hands it only a quarter of its splats; that needs hundreds of
  distinct regions in a few thousand splats.
- **Removed: the class `AssetDependencyManager`**. It was experimental and nothing in the engine used it. A script that creates it
  with `AssetDependencyManager.new()` has to drop it; there is no replacement. Its methods go with it: `register_asset`,
  `unregister_asset`, `get_asset_id_from_path`, `get_asset_path_from_id`, `has_asset`, `add_dependency`, `remove_dependency`,
  `get_dependencies_array`, `get_dependents_array`, `detect_dependency_cycles`, `has_circular_dependency`, `validate_asset`,
  `validate_all_assets`, `set_current_project`, `get_current_project`, `get_asset_id_string` and `print_dependency_report`.
- **`GaussianSplatWorld3D.max_render_distance` defaults to `0` (no limit) instead of 1,000 m, and the HLOD route uses
  it as set** (#1815). On the HLOD route the value had no effect until now; a default of 1,000 m would have cut every open
  world larger than that. Who is affected: a scene that set a value now sees nodes beyond it disappear on the HLOD route,
  and that value is no longer divided by `lod_bias` there (the bias acts through the pixel error). `0` is the way back to
  no limit. Placed objects drawn next to a world use the world's value for their per-splat
  limit (radial, divided by `lod_bias`, as before). With the new default they are no longer dropped beyond 1,000 m:
  an object 1,200 m away is now drawn unless the scene sets a limit.
- **A `.gsplatworld` import writes a paged V4 package by default; every world is imported again** (importer version 7 to 8).
  Up to now a normal import wrote a streamable copy that the HLOD route refuses: the world was visible alone and
  disappeared as soon as a `GaussianSplatNode3D` was in the scene. The default now draws on the HLOD route next to objects.
  - *What to do:* open the project once so that the editor imports the worlds again, commit the `.import` files, and export
    the game again. Imports take longer than before and need temporary disk space; docs/features/large-worlds.md has numbers.
    Check worlds whose node is moved, turned or scaled: an upgraded world follows its node's transform, version 7 drew it at
    the positions in the file.
  - The import option is now `hlod/world_format`. Values stored under `hlod/output_format` are ignored, because version 7
    stored `Streamable Copy` for every world; the importer prints one warning per world. The option is gone by now, see above.
  - A source that cannot become a package gave a world in the old format in version 8. Now it gives an empty world, see above.
  - An import that fails, for example because another program holds the file open, leaves a world that does not load, as any failed import in
    Godot does. Remove the cause, select the file and press Reimport in the Import dock.
  - Plain v3 sources, uncompressed or GSQ, are built out of core with bounded memory, so the 1 GiB snapshot limit does not
    apply to them. Uncompressed ones of up to 96 MiB of splats are built in memory, which is faster and writes the same bytes.
    Sources with a tree, compressed ones, version 1 and uncompressed worlds with world metadata that the out-of-core builder
    does not forward are built in memory, up to that limit, and large ones one at a time. Over the limit, a source with a tree,
    a compressed one or one of an old version is first written again as a temporary plain file and then built out of core.
  - Splats that PLY side data marks as islands are in the package like all others. The marks stay in the source file, and a
    warning says so. A world that an earlier build of version 8 kept in the old format for its islands needs a Reimport.
  - Splats that are not finite numbers are left out of the package, with a warning that has their number and the first indices.
    More than one in 1000 (and more than 16), or more than 1024 in a row, mean a damaged file, which
    gives the empty world. Splats of which only the normal, area or a brush value is not finite
    stay, with zero there.
  - A GSQ source is stored exactly, in a package 5 to 8 times as large, if that is estimated at 1 GiB or less (about 2.8
    million splats of SH degree 3) or if it has finer parameters than the GSQ default. A larger one stays in the old format bit
    for bit, with a warning, because packing GSQ again changes colours visibly; docs/features/large-worlds.md has the
    measurement. `Paged V4 Package` packs it again, with a warning.
- **Worlds the HLOD route cannot draw are reported in the editor and on export**. `GaussianSplatWorld3D` shows a configuration
  warning for a world in the old streamable format, a streamed world without a tree, one too large for the automatic tree and
  one with an animation state machine. The export reports the same worlds, worlds without a valid import, and paged packages
  that the preset would encrypt, as errors of the export.
- **The overlap sort uses a block radix sort for 64-bit keys**. One upfront histogram for all eight 8-bit digits,
  then per digit a count, a parallel scan over 4096-key blocks and a stable scatter (16 keys per thread), in place of
  sixteen 4-bit passes with a serial workgroup prefix and one key per thread. The sorted keys and values are
  bit-identical to the previous kernels. The instance depth pre-sort uses the same path when it sorts 64-bit keys.
  Devices without compute subgroup ballots, a subgroup size of at least 16, 256-thread workgroups, 16 KiB of shared
  memory or the dispatch width for the sorter's capacity keep the previous kernels, as does a device whose scatter
  pipeline does not fill 256 threads with whole subgroups (probed once per device; the reason is logged). The probe
  is read back without a stall: until its answer arrives, a few frames after the first sorter is built, the previous
  kernels run and the render stats report `overlap_sort_block_probe_pending`. With
  `subgroup_prefix_mode` set to force_off the previous kernels run. The render stats report the path as
  `overlap_sort_block_path`, and `overlap_sort_radix_bits`/`overlap_sort_pass_count` report 8 and 8 for it. An empty
  sort still dispatches one workgroup per kernel. The sort's VRAM estimate includes the path's 16 KiB of digit buffers.
- **Deprecated: `GaussianSplatRenderer.set_gaussian_data()` and the property `GaussianSplatRenderer.gaussian_data`**. They
  still work and log one warning per run; removal follows one release later at the earliest. Use a `GaussianSplatNode3D`
  (`splat_asset` or `set_splat_data()`) or a `GaussianSplatWorld3D`. `GaussianSplatWorld.set_gaussian_data()` stays.
- **The out-of-core HLOD builder reads uncompressed v3 worlds**. `GaussianSplatHlodAutoTree.build()` took only plain
  GSQ worlds; the format that `GaussianSplatWorld.save_to_file()` and the exports write was refused with
  `input_requires_plain_v3_gsq`. It now bakes to a V4 paged package without loading the world: the payload is read in runs of
  4096 splats, and every read is checked against the SHA-256 recorded at the start. SH, regions and opacity are kept as for
  GSQ input; GSQ input gives the same bytes as before. Inputs that stay refused have their own keys. A file whose
  splats are not in spatial order, which is usual for trained captures, is first written once as a sorted copy into
  the scratch directory instead of being read once per tile; docs/features/large-worlds.md has the disk it needs.
  Planning reads such a file once per level of dense cells, not once per dense cell.
- **Removed: `GaussianMemoryStream`, `StreamingPipeline` and `GPUBufferManager`** (#1763). No product code created these
  script classes; chunk uploads go through the streaming system's upload pipeline and the persistent atlas, and sort
  buffers belong to the sorting pipeline. Also removed: `GaussianStreamingSystem.attach_memory_stream()` and
  `GaussianStreamingSystem.get_task_debug_state()`. Alpha API, removed without deprecation
  (docs/development/api-stability.md). The `gaussian_splatting/memory_stream_*` performance monitors stay registered: `memory_stream_total_bytes_uploaded_mb` reports
  the real upload figure and the other eight return `-1` (unavailable). The renderer's deferred RID-free queue moved
  unchanged to `renderer/deferred_deletion_queue.h`.
- **Distant scans are no longer too bright and coarse** (#1737). New default: the opacity compensation for the 0.3 px²
  screen-space widening now applies to every scan, not only to assets recorded as trained with antialiasing. Worlds with
  merged HLOD levels are left out (#1741), and shadows do not change. `rendering/gaussian_splatting/rasterization/antialiasing_compensation`
  is now an enum: Automatic (`0`, default), Always (`1`), Off (`2`). Older project files stay readable: `true` means Always,
  which draws as before; `false` and a missing value mean Automatic, **which changes the image of scans seen from far away**.
  Off restores the earlier image. `GaussianSplatNode3D.rendering/antialiasing_compensation` still overrides it per node.
  See docs/features/large-worlds.md.
- **The world importer can write a paged V4 package** (N1b, #1549), the default since importer version 8 (see above). Paged V4
  Package bakes the source's tree and writes a paged package, which takes the HLOD route; the import metadata reads
  `output_format` `paged_v4`. Any failure (bake, snapshot, write, read-back, replace) fails the import with its cause at error
  level and leaves no half-written file. A package that is built in memory needs the world's HLOD snapshot to fit the route's
  1 GiB CPU limit (a synthetic SH0 world: 750,000 splats imported, 1,000,000 refused with `hlod_cpu_admission_limit`). The
  importer builds plain version 3 worlds out of core, without that limit.
- **Exported games stream V4 paged worlds from the PCK; an encrypted package is refused** (#1632, #1549). The export
  ships the imported package in the PCK, and the exported game reads node payloads from it on demand (verified on
  Windows with a synthetic world and an 8.05 M-splat scan). Supported pack modes: a plain PCK, and PCK encryption with
  the package excluded (`encryption_exclude_filters="*.gsplatworld"`). A package that is itself encrypted in the PCK is
  refused at load with `v4_encrypted_pack_unsupported`: Godot decrypts an encrypted entry whole into memory on every
  open, which would load the full world on every node read. The error output names the exclude filter. Engine delta:
  the read-only query `PackedData::is_path_encrypted()` (ENGINE_PATCHES.md). `tests/runtime/run_export_smoke.py
  --paged-world` checks all three modes; the Linux export smoke lane runs them.
- **V4 paged worlds import in the editor; a tree over a file-backed payload says why it is not on the HLOD route**
  (N1, #1549, #1503). The world importer refused every V4 paged package with `ERR_FILE_CORRUPT` (its v1-v3 header check ran
  before the loader), so a paged world loaded directly but never under `res://`. It now hands V4 to the strict paged reader
  and copies the package unchanged (`payload_mode` `paged_hlod`, `hlod_skip_reason` `paged_v4_source`); a damaged package
  fails with the reader's error and reason. Importer format version 7 brought this, so a V4 source whose import failed before
  imports again. A world whose HLOD tree is over a file-backed payload (what the importer wrote by default up to version 7,
  and writes as `Streamable Copy`) cannot be snapshotted by the route; it used to keep the chunk-streaming route
  silently. It still draws there, but now reports `hlod_reason` `hlod_file_backed_tree_needs_paged_bake`, is counted in the
  render stat `hlod_file_backed_tree_refusals_total`, and the node warns once with the way to a paged package
  (`save_hlod_paged()`). docs/features/large-worlds.md shows the import, convert and reimport flow.
- **A view the HLOD route refuses draws no world splat on a whole-tree world either** (one-route ADR §12.7, PR-11a-1).
  Path (c), the canonical GPU-culled whole-tree copy of the HLOD bundle, is deleted. A resident (whole-tree) HLOD world
  used to draw that copy in every view the route refused: a budget or ledger refusal (`route_memory_limit`,
  `hlod_view_size_memory_limit`, `tile_capacity_warmup_or_memory_limit`, `overlap_capacity_unavailable`, ...), an origin
  shift (`hlod_world_origin_shifted`), a non-identity or repeated instance transform
  (`unsupported_instance_transform_domain`) and non-main passes. It now behaves like a streamed world: the view draws no
  world splat, and the objects it already admitted still draw. A refusal before the objects are admitted (every budget and
  ledger key) draws nothing of the route. The world is not moved to streaming. Each refusal keeps its own key in
  `hlod_reason` and `hlod_last_refusal_reason`, is counted per key in the new render stat `hlod_refused_views_by_reason`
  (and in `hlod_refused_views`), and warns once per world and key. A multi-view (XR, `view_count != 1`) view has its own
  key `hlod_view_multiview_unsupported` and counter `hlod_multiview_refused_views` (it was `unsupported_view_or_material`
  at the route's gate; the renderer skips such viewports before any GPU work, #1160). The bundle holds only the relative
  copy, so a whole-tree world and an objects-only bundle allocate less device memory. The render stats
  `hlod_canonical_atlas_valid`, `hlod_canonical_atlas_rid` and `hlod_canonical_world_submission_active` are replaced by
  `hlod_relative_atlas_valid` and `hlod_relative_atlas_rid`.

- **A resident `GaussianSplatWorld3D` world without an HLOD tree gets one at submission and takes the HLOD route**
  (one-route ADR §12.7, PR-6, owner decision OD-1, case C2b). A world whose payload is in memory
  (`set_gaussian_data()`, not a streamed file) and has no tree used to draw on the chunk route. The node now bakes a
  private rule-1 tree (the same tree `GaussianSplatWorld.bake_hlod()` produces) without modifying the world resource,
  within a fixed budget: 300,000 splats (the bake is synchronous at submission; about 1.6 s measured on a dev build),
  a 1 GiB bake reservation and a 5 s deadline. Larger worlds are baked offline (`bake_hlod()` or the D2 auto tree).
  Over the budget, or when the bake or its snapshot fails, the world keeps its route and says why: `hlod_reason` is one of the `hlod_auto_tree_*` keys
  (docs/reference/hlod_refusal_owners.json), counted in the render stat `hlod_auto_tree_refusals_total`, and the node warns
  once. Render stats `hlod_auto_tree_builds_total` and `hlod_auto_tree_last_build_usec` report the bakes.
  Streamed worlds without a tree (C2a) are unchanged.
- **A `GaussianSplatWorld3D` with a rigid transform takes the HLOD route, placed by it** (one-route ADR §12.7, PR-8,
  CLN-RT03-1). Rotation, translation and a positive uniform scale used to refuse the route with
  `hlod_world_transform_unsupported` and draw the world on the chunk route at its authored world-space positions. Now the
  world's row carries the node transform: the main view, the cut (selected in the world's own frame), the splat shadow
  casters and wind/effectors follow it, and moving the node at runtime re-uploads the rows only (no bundle rebuild).
  Non-uniform scale, shear and reflections still refuse with `hlod_world_transform_unsupported`, counted in the render stat `hlod_world_transform_refusals_total`. The
  chunk-streaming and resident canonical routes still ignore the transform.
- **The canonical splat shadow pass is removed** (one-route ADR §12.7, PR-2). It ran the colour pipeline once per light
  view on renderers off the HLOD route and never rastered a caster (#1089). Such a renderer now refuses each shadow pass
  without running a pipeline: route label `SHADOW_SKIP_ROUTE_NOT_HLOD:<cause>`, render stats
  `shadow_route_not_hlod_passes` and `shadow_route_not_hlod_reason`, one warning per cause. What casts is unchanged:
  splats off the HLOD route cast no shadow before or after. The internal shadow-caster instance filter and its
  `shadow_instance_filter` refusal keys are gone; the refusal keys left have owners in
  `docs/reference/hlod_refusal_owners.json` (CLN-RT01). The pass serial `frame_count` no longer advances per shadow pass.
- **Behaviour change: node instances without a world cut take the HLOD route as an objects-only bundle** (ADR
  `docs/architecture/adr-one-route-many-producers.md` §12.7, owner decisions OD-2, 2026-11-27).
  - A scene whose `GaussianSplatNode3D` instances have no HLOD world next to them (no world, or a world without an HLOD
    runtime snapshot) now draws them on the HLOD route with an empty world row: no world cut, no world floor, the objects
    drawn whole. Their splat shadows use the HLOD splat caster; there is no canonical splat caster for them any more.
  - **`rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled = false` no longer keeps these objects off the HLOD
    route.** The setting is removed by now, see above.
  - Such a scene runs on the resident backend.
  - A world without an HLOD runtime snapshot was never drawn next to node instances on the canonical routes (its row is
    emitted only without node instances; measured on a GPU before this change). It is still not drawn, but it is now
    reported: the render stat `hlod_world_producer_reason` is `hlod_world_without_snapshot:<cause>`,
    `hlod_world_producer_dropped_frames` counts the main views that dropped it, and the renderer warns once per cause.
    A world without node instances is unchanged.
  - Views the HLOD route does not serve (orthographic, multi-view, non-main passes) drew the objects through the bundle's
    GPU-culled canonical copy; that copy is deleted since PR-11a-1 (see above).
- **Behaviour change: a world with an HLOD tree takes the HLOD route automatically** (ADR
  `docs/architecture/adr-one-route-many-producers.md` §4.7, decision 5).
  - A `GaussianSplatWorld3D` whose world carries an HLOD tree now draws on the HLOD route together with its
    `GaussianSplatNode3D` instances, with no project setting changed. The tree is one over a resident payload (from
    `GaussianSplatWorld.bake_hlod()` or a resident load) or a V4 paged package.
  - Imported `.gsplatworld` worlds take the route since importer version 8, which writes V4 packages (see above). The
    streamable copy that earlier versions wrote does not take it: the runtime cut needs a resident payload or a V4 package.
  - There is no opt-out: `rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled` and
    `rendering/gaussian_splatting/streaming/route_policy` are removed by now, see above.
  - Worlds without an HLOD tree are unchanged.
  - Some setups the HLOD route cannot serve: LOD off, wind or sphere effectors, painterly, the shadow instance filter,
    or a tree the runtime does not admit. If the world node sees the setup when it
    submits the world, the world is drawn directly from memory, without the HLOD route. It reports the
    cause in the render stat `hlod_reason` (`hlod_auto_route_unavailable:<cause>` or the admission
    reason) and prints a warning. A world with a transform the route cannot place is not drawn, see above. A V4 paged package is never loaded into memory for it.
  - Sticky demotion (removed by now, see above): some refusals only appear once the world is on the HLOD route, for example an orthographic,
    multi-view (XR) or painterly view. Others are a domain that starts later (painterly, the shadow instance filter,
    effector nodes, wind). If the world has no copy that serves
    the frame (a streamed or V4 paged world, or one too large for its whole tree), the first such refusal demotes it to
    the direct drawing from memory; a V4 paged world loads its payload into memory for it. The world reports `hlod_auto_route_demoted:<cause>` in `hlod_reason`, the renderer stat
    `hlod_auto_route_demotions` counts the demotions, and the world node warns once. The world stays demoted until
    `apply_world()` runs again; re-promotion on the fly is a follow-up. The frame that detects a refusal still draws only the
    objects; the world draws from the next frames on.
  - Memory: an HLOD world now holds its runtime snapshot on the CPU and its HLOD bundles on the GPU, in place of the
    chunk streamer's atlas.
- Benchmark scenes unified under single-process orchestrator
- Streaming path uses shared `gs::settings` helpers (ISSUE-018)
- Removed friend-only access in streaming orchestrator (ISSUE-019)
- Instance sort cache preserved across strict-mode toggles
- Aligned scons arguments between `gpu-tests` and `gpu-harness` lanes (#338)
- `REQUIRE_GPU_DEVICE()` owns its fallback `RenderingDevice` lifetime via `ScopedFallbackRD` (#340)
- RID-leak listener threshold raised to 4 MiB and the gate now fails on leaks (#341)
- Right-sized streaming persistent buffer (#344)

### Fixed

- **A splat world that is held in memory as a whole no longer stays dark after its memory budget is lowered.** If
  `rendering/gaussian_splatting/hlod/route_vram_budget_mb` was lowered while the camera was close to the world in a large view, the
  world could disappear until the budget was raised again. Now a budget that the world cannot be drawn with at that moment is refused
  with a warning, and the world keeps drawing under the old one. A refused budget can be set again after the old value was set in
  between, and it is taken if the view becomes smaller in the same frame and that leaves enough room (Refs #2063).
- **Splat shadows no longer vanish for one picture when a splat object with a new asset appears.** Adding such an object, or another
  automatic object detail, took away the shadows of all splat objects and of the splat world in the next picture, in every light.
- **Walls of large flat splats let less of the background through when the camera is close to them or looks along them.** Such splats
  were drawn smaller than they are. They now keep their full size on screen, and splats over more than 256 tiles are shared out
  in blocks, so that one of them no longer holds up the whole frame. 30 cm from generated walls a frame takes 1.4 to 3.4 instead of
  2.4 to 4.5 ms at 1080p. At 2160p one of four views is 0.8 ms faster and three are 0.8 to 2.0 ms slower, because more is drawn
  (RTX 3090). A scene of 30 ordinary objects is not slower. Each renderer whose tile grid has more than 256 tiles
  of 16 pixels takes 0.25 MiB more video memory for it, a smaller one 44 bytes (Refs #1554, #2011).
- **Faint splats keep their edges as the camera moves.** Overlapping splats could end in a straight line at a tile
  boundary when the raster rounded their opacity up. Tile selection now accounts for that rounding and the weight
  used to draw each pixel. Tiles in which a splat draws nothing are left out, so scenes of ordinary objects and
  worlds are 0.2 to 1.0 ms faster per frame (RTX 3090, 1080p and 2160p) (Refs #2058).
- **Splat objects next to a large splat world that is held in memory no longer slow down every frame.** Each object read all splats
  of the world three times per frame, so the time grew with the size of the world and the number of objects. Worlds loaded as a
  paged file, which is what an import gives, were not affected (Refs #2049).
- **Small files can no longer claim a huge amount of memory on load.** A `.gsif` file whose changes share payload bytes, or a
  `.gsplatworld` file whose chunks share index lists, is refused with `ERR_FILE_CORRUPT` and a message that names the file. The
  engine has never written such files, so saved files load as before.
- **Scene files with objects inside are refused.** `.gsf` and `.gsif` files hold plain values only. A file whose clips, metadata
  or asset references contain an `Object` is no longer loaded or validated and returns `ERR_UNAUTHORIZED`, because objects from
  a file can run code. Saving such a value fails with the same error and keeps the previous file. Files with plain values load
  as before. If you stored a resource in the metadata, store its path instead.
  The same goes for a container typed for objects, such as an empty `Array[Resource]`: it cannot be saved. Existing files with
  an empty one still load, with a warning that its object type is lost.
- **Changing a dynamic splat asset with its array setters shows in the next picture.** `set_positions()`, `set_sh_dc_coefficients()`
  and the others changed the asset, but every node went on drawing the old splats, without an error. Several setters in one frame
  cost one rebuild (Refs #2028).
- **A streamed splat world gets its memory for the real window from the start.** An unused 1280 x 720 buffer took part of a tight
  memory budget while the world loaded. Without it, a world that has to share a small budget shows more detail after loading. A
  world whose view leaves it no room is now drawn or refused by name, not left dark without a reason (Refs #2012).
- **A splat object swapped right after loading appears at once, also with a tight memory budget.** Before, the first picture after
  the swap could lack the new object. The first picture of an object made of large splats could lack some of them (Refs #1975).
- **Splat objects come back when one of two that share an asset gets another one, also with a tight memory budget.** Before, both
  could stay invisible: buffers of the old picture blocked the new one. Both can still be missing for up to three frames
  (Refs #1975).
- **Splat objects that all share one asset no longer vanish when it is swapped for one of the same size with a tight memory
  budget.** Before, they could be missing for up to three frames. An asset with a different number of splats can still leave
  such a gap (Refs #1975).
- **A splat asset that is reloaded shows its new content even when a new object does not fit in the memory budget in the same
  frame.** Before, the old content could stay in the picture (Refs #1975).
- **Two splat objects that share a large asset are both drawn completely with `enable_packed_stage_data`.** Before, one of them
  could lose splats when the two drew more than 65,535 splats together. The setting is off by default (Refs #1975).
- **Splats are back in the first picture after an empty view.** Before, a splat object that came back into range, or a region of
  a world that was shown again, was missing in the first picture. `get_render_stats()` counts the overlap records of such pictures
  separately in `sampled_unpaired_overlap_records_total` (Refs #1972, #1963).
- **The pause when a splat object is shown, hidden, added or removed is about a third shorter.** In a scene without a splat world
  with 70 different objects of 50,000 splats it went from about 2.2 to 1.4 seconds, and the main memory needed at its
  peak went down by 2 GB. The pause is still far too long for a game (Refs #2048).
- **The Hue Shift slider shows the degree sign correctly** in the colour grading Inspector (Refs #1214).

- **Large PLY loads report when they would use too much memory** (#762). The error gives the estimated peak and the load budget
  before the splats are allocated, and suggests freeing memory, splitting or downsampling the scan, or importing a paged world.
- **No more crash when a splat world is exchanged with a tight memory budget.** If the new world did not fit in the route's budget
  while the old one was still being freed, it was streamed first, and the program crashed a few frames later, when it would have
  fitted whole. The same could happen after a view had been larger for a while and the budget shrank.
- **A splat world is freed on the main thread also when its node is cleared right after an exchange.** Before, a worker could free
  it, together with its splats, if the game held neither any more.
- **A floor of small splats no longer shows through a rug or a mat lying on it, seen from a few metres away.** The depth of a
  splat at a pixel came from its footprint widened for antialiasing, so the widened part of a splat smaller than a pixel lay at
  the depth of its centre and covered the mesh in stripes. It now comes from the splat's own footprint, held at a limit for
  splats seen edge-on. In a generated test scene, a rug 6 m away was covered by 12.98 % before and 0.00 % now.
- **`get_render_stats()` describes a paged world correctly** (#1878). A `.gsplatworld` imported by the editor was reported with
  `payload_mode` `empty` and `total_splats` 0 while it was drawn. Now `payload_mode` is `hlod_paged_v4`, as in
  `GaussianSplatWorld.get_payload_mode()`, `payload_streamable` and `payload_source_active` are `true`,
  `payload_resident_only_reason` is empty, and `total_splats` is the number of splats in the file.
- **Reading a performance monitor can no longer meet a text that is being replaced** (#1030). With a separate render thread
  (`rendering/driver/threads/thread_model`), the `gaussian_splatting/...` monitors looked at two texts of the renderer before
  they waited for the frame being drawn. They now look at numbers only.
- **Glass in the first picture of a splat world is right within moments, also with a tight memory budget**. With little room in
  `rendering/gaussian_splatting/hlod/route_vram_budget_mb` the splats could cover the glass for a minute after the start (#1949)
- **Areas of very small splats are no longer black** (#1851). The HLOD cut can draw a node whose splats are all far below a
  pixel, next to a sibling the view still resolves. The tile binner dropped every splat under 0.3 px, so such areas showed
  black cells in a world. Now it thins small splats instead, up to a radius of about 0.9 px: it draws a share of at least a
  quarter, chosen by each splat's stable identity, with its opacity scaled so the area keeps its brightness, and corrects the
  energy of splats up to 1 px. Where many splats are that small this costs time: on a real capture of 400,000 splats seen
  from far away a frame takes 6.0 instead of 3.9 ms at 1080p and 4.5 instead of 3.9 ms at 2160p (RTX 3090); close up it costs
  about the same. Seen from far away after a near view it takes less than before (6.0 instead of 8.2 ms at 1080p), because
  the old cull kept drawing small splats it had drawn once. Such areas show a fine grain that shimmers while the camera
  moves: on generated test worlds, driving slowly forward, 7 to 11 % of the pixels of a formerly black area flicker (before:
  2 to 3 %, as the area was black; an 8x supersampled reference: none). Over the whole picture more pixels flicker weakly
  (78 instead of 67 to 72 %), the strongest flicker is weaker (99th percentile 2.3 instead of 2.7 to 3.0 of 255). A real
  capture seen from far away shimmers as before. The real fix is in the HLOD tree (#1883). `cull/tiny_splat_screen_radius`
  is now the edge of the thinning (a standard deviation; a radius of about three times the value); values below 0.1 turn the
  thinning off.
- **Editing the splats of a shown world from a thread no longer ends the program**. A world that is drawn from memory without a
  tree, for example one with more than 300,000 splats, could end the program when a script made it smaller at the wrong moment.
- **Splats no longer cover a flat mesh that lies on them** (#1922). A rug 2 cm above a splat floor was covered by up to 77 % of the
  floor's colour, and a picture on a splat wall, a door or the feet of a character were covered in the same way when seen at an
  angle. The renderer compared the depth of the mesh with the centre of each splat; now it also uses the depth of the splat at the pixel.
  A pane of glass close to splats is sorted by the same depth.
- **The visual QA check sees colour, depth order and brightness**. The similarity score of the QA scenes compared brightness
  only, on a small copy, averaged with the empty background: swapped colours, a reversed depth order or 30 percent less light
  passed. It now scores red, green and blue over the drawn part only, and a scene needs 0.9975 instead of 0.95 or 0.98. The new
  score found that the QA world file was about 1.5 times as bright as the same splats on a node; the file is baked again.
  The sample scene `public_evaluator.tscn` draws the same file and is darker now, too. The scenes that score now render at
  1920x1080 in any window. The stored QA scores are measured again with the new check. See
  [How the QA scenes score similarity](docs/testing/setup-guide.md#how-the-qa-scenes-score-similarity) (#1864)
- **Splats from a file without normals are lit by their own shape again** (#1862). A `.spz` file, or a `.ply` file without
  `nx`, `ny` and `nz`, that was loaded with `load_from_file()` gave every splat the normal (0, 0, 1), and splats that a
  script made without normals got (0, 1, 0). A real-time light then lit all of them as if they faced the same way, also in
  worlds that were baked from them. They now have a zero normal, which means "none", and the renderer takes the thinnest
  axis of each splat, as it always did for imported files.
  - *Files that you must make again:* a `.gsplatworld` or `.res` file that was made from such a source keeps the wrong
    normals, because they look like real ones. The same holds for a node that `set_splat_data()` filled and that is stored in
    a scene. Bake or save it again from its source. **On a rotated node such a file can look worse than before this update**:
    the error in the next entry often hid the wrong normals there, and now the light on it is flat. The log warns once for each
    world on the HLOD route that looks like such a file: all normals are the same, but the splats do not lie that way. A world
    that was turned before it was saved, a world off that route and a single object are not recognised.
  - *Round splats* have no thinnest axis. Without a normal they now take their Y axis; the renderer took X before, so a sun
    from above did not light round splats in imported files. Splats that a script made without scales or rotations look the
    same as before. Set normals if round splats should be lit from the side.
  - `.ply` and `.spz` files need nothing: an old `.gsplatcache` is read again from its source. A look that was tuned to the
    old light can change.
- **Stored normals turn with their node only** (#1862). As soon as a `GaussianSplatNode3D` or a world was rotated, each stored
  normal was also turned by the rotation of its own splat, so the light on it became noise.
- The Normals style of the asset thumbnail is no longer empty for splats without normals (#1862). A picture that is in the
  thumbnail cache already stays until the cache is cleared.
- **Glass, water and particles in front of splats are no longer painted over.** In Forward+, a transparent object in front of
  splats now blends over them, and a refraction shader sees them. Splats in front of a transparent object look as before, soft
  edges included, and so do all pictures without a transparent object. One limit remains: where an object reaches both in front
  of and behind splats that are half transparent, the picture is an approximation. The Mobile renderer still paints splats over
  transparent objects. See [Known limitations](docs/development/known-public-alpha-limitations.md). (#1859)
- **A changing resolution no longer makes a streamed splat world dark or coarse** (#1844). With dynamic resolution or a changing
  `scaling_3d_scale` under a tight memory budget the page pool was built anew at every change: at 1920 x 1080 with 500 MiB, 202 of
  300 pictures showed no splats. A view that fits into the memory it had at a larger size now draws into a part of it, and nothing
  is built. The larger textures are given back ten seconds after the last view that needed them, or at once when the world needs the
  room.
- **A large streamed splat world gives sorting memory back after a larger view** (#1727). The buffers that sort the splats only
  ever grew: a short look from close by, or a time at a higher resolution, kept its memory for as long as the world was drawn.
  Once the view has settled, they are exchanged for smaller ones, if both fit beside each other. A view that keeps growing and
  shrinking does so less and less often. This covers streamed worlds that may draw about 700,000 splats or more (`max_splats` and
  the world's own size). Smaller worlds, worlds loaded as a whole and scenes with splat objects only keep their buffers as before.
- **A streamed splat world gets its detail back once there is room again** (#1903, #1900). A world that replaced another one, or
  that was loaded again under a tight `route_vram_budget_mb`, could stay coarse for good: its memory for detail was sized while
  the old world still held its own, and never sized again. It now grows when enough room has come free.
- **A streamed splat world shows more detail under a tight `route_vram_budget_mb`** (#1939). The memory for loaded detail and the
  memory that sorts the splats now share what the budget leaves, by what the view really costs. Before, a large view could stay
  coarse beside mostly empty memory, and a higher `max_splats` could draw fewer splats. More splats take more time to draw. Under
  such a budget `max_splats` is an upper bound. Without a budget, and where everything fits, nothing changes.
- A world that was refused under a tight `route_vram_budget_mb` because its price was taken for the project's window stayed dark for
  good, also when it was drawn in a much smaller view, for example after it was loaded again. It is now asked again when the size of
  its view changes. (#1934)
- An edited streamed world could take a lower `route_vram_budget_mb` and then stay dark for good: the frame that released its old
  pages also released the view's own buffers, which cost more the second time. They now stay when the world fits beside them. (#1928)
- An edited streamed world that had taken a lower `route_vram_budget_mb` could stay dark after the next change of a setting
  (#1899).
- `duplicate()` of a `GaussianSplatWorld` gave an empty world, and `duplicate()` of a `GaussianData` one without splats
  (#1801). The copy now has the splats, the HLOD tree and the file sources. After `duplicate(true)` its splats are its own.
- Baking a world whose PLY side data has regions or wind, but no islands, no longer reserves 512 bytes per splat for the holes
  that islands leave. Such worlds were refused from about 8 million splats on.
- `GaussianData.get_aabb()` could read splats that another thread was replacing.
- An intact world could be refused as damaged (`v4_reopen_stored_body_digest`) when a coordinate of a splat was exactly -0.0 and
  the package was built out of core without GSQ. The import then kept the old format, which is not drawn next to splat objects.
- **A splat world gives its GPU memory back with a separate render thread**. With `rendering/driver/threads/thread_model`
  set to separate, as in the starter template, every level that was freed, cleared or replaced left its buffers behind, about
  230 bytes for each splat. ([#1858](https://github.com/klausi3D/godotGS/issues/1858))
- **`GaussianSplatWorld3D.clear_world()` lowers the GPU memory and no longer stops the picture**. It built a sorter for 5 million splats
  that nothing used: about 17 ms and 114 MB. Called from another thread, it could
  leave a copy of the splats behind until the next world.
  ([#1876](https://github.com/klausi3D/godotGS/issues/1876))
- **The release candidate gate reads the runtime report and the production evidence summary** (#1863). It only compared their
  file hashes, so a release could pass with a runtime report in which every test had failed. Now every GDScript scenario
  of the `release-ci` profile must have passed on the release commit, every readiness flag must be true, a report that
  contradicts itself is refused, and the GPU and benchmark reports that are hashed must be the ones that are read.
  `run_runtime_validation.py` writes `schema`, `commit` and `godot_version` into its report for this, and `collect_production_evidence.ps1` writes `godot_version` and the commit of the
  runtime report it used. For those who prepare a release: older runtime reports and evidence summaries are refused.
- **`get_statistics()` no longer crashes the engine with a separate render thread**. With `rendering/driver/threads/thread_model`
  set to separate, as in the starter template, a script that asked in every frame crashed the engine within seconds: the render
  thread was replacing the values while they were copied. `GaussianSplatNode3D.get_statistics()`,
  `GaussianSplatRenderer.get_render_stats()` and eight other queries now wait for the frame that is being drawn. So ask a few
  times per second, not in every frame, and only from the main thread. The starter template asked in every frame while it
  waited for the bounds of the splats; it now asks ten times per second. The other thread models were not affected.
- **The `overlap_sort_*` render stats describe the overlap sort**. They could describe the depth pre-sort (32-bit
  keys) instead, and stayed stale in frames without the pre-sort. They now come from the tile renderer's overlap sorter first.
- The HLOD cut honours `max_render_distance`: its far plane moves in to the limit along the view direction, so nodes entirely beyond it are no longer selected, streamed, charged to the overlap budget and drawn. Orthographic views and shadow views have no limit; nodes cross the limit whole, without a fade, so a coarse node that reaches inside the limit is drawn completely. The depth pass no longer also culls the world's splats by distance; that second limit divided by `lod_bias` and also cut orthographic views. Placed objects in the same view keep their per-splat distance limit.
- **A dim or switched-off light no longer leaves black shadows on splats**. The shadow of a light took the captured colour of a
  splat away without regard to the light's energy: a sun all of it, a lamp as much as its distance allows. So a lamp dimmed to
  0 still left a dark spot (#1860). The shadow now removes only the share that the light's energy and colour give: for a white
  sun all of it from energy 0.5 on, half at energy 0.25, nothing at 0. A light colour with no channel at full brightness counts
  like a lower energy. White lights of energy 0.5 or more keep their shadows; with weaker or darker lights the shadows on
  splats get lighter, and with physical light units the exposed brightness counts. The shadow of a negative light removes no
  colour any more. Large splats of a world now keep the sharp, per-pixel edge of the sun's shadow inside the shadow of a lamp,
  too. [The rule](docs/architecture/lighting-system.md#shadows-on-the-captured-colour).
- **Fading a splat world keeps its shadow and no longer loads the world again in every frame**. Changing `opacity`,
  `hlod_tau_px`, `lod_bias`, the render distance, frustum culling, wind or effectors of a `GaussianSplatWorld3D` submitted
  the whole world again. The shadow was missing for as long as the value changed.
  They also work after `max_splat_count` or `lod_enabled` was refused for lack of memory: each of them used to be refused
  with it, and the world stopped following its node.
- **Moving splats no longer run ahead of the scene with a separate render thread**. With
  `rendering/driver/threads/thread_model` set to separate, as in the starter template, splat objects, worlds and effectors
  could be drawn at the pose of the next frame, and the meshes beside them at the pose of this one. All of them show the same
  instant now, including colours, region overrides and visibility. docs/development/known-public-alpha-limitations.md names
  the cases that remain.
- **A level change no longer loses the new splat world**. A `GaussianSplatWorld3D` added while another one still existed was
  never drawn, not even after the other one was gone. That hit the usual `old.queue_free()` and `add_child(new)` in one
  frame. The new world is drawn at once now if the old one is about to be freed, and otherwise as soon as it is freed, leaves
  the tree or is cleared. That also holds if the memory budget has no room for both. Until then a warning names both nodes.
  The drawn world keeps its place when it is reparented, or cleared and set again in one go. A world that moves to a
  `SubViewport` with its own World3D is drawn there; before, it kept the renderer of the old one.
- **Lights brighten splats as they brighten meshes**. The light of a lamp or sun was added to the display-encoded colour of a splat,
  so splats turned white at normal energies: a light grey of 0.8 at energy 0.5, a medium grey of 0.5 at energy 2 (#1861). Light,
  ambient light, shadows and region emission now work in linear light, as on a mesh. With the new default they reach white at 0.66 and 3.7,
  twice the energy adds twice the light, and lamps fall off as on the mesh beside them. **Lit scenes with splats change:**
  - **The default of `direct_light_scale` is 1 instead of 0.5**, so a light adds as much to a splat as to a mesh. A project that
    never set it gets the new value; set 0.5 for half of the light.
  - With the captured colour on (`indirect_sh_scale` 1, the default) lights add less and wash out less, also with the new default.
    If you had lowered `direct_light_scale` or your lights against the white, raise them again.
  - With `indirect_sh_scale` 0 or little more, dim light and ambient light get **brighter**: at `direct_light_scale` 1 a sun of
    energy 0.25 shows the light grey as 0.42 and no longer as 0.20. Light stronger than a sun of energy 1 gets less bright there.
    If you had raised your lights until splats matched the meshes, lower them again.
  - Shadows get lighter, full ones too, wherever ambient light, a dim lamp or a part of the captured colour is left in them.
  - The colour of `set_emissive()` is now read as an encoded colour, like the emission colour of a mesh material, and added in
    linear light. The same values give a different picture, also without lights: the glow adds less on splats that are not black.

  Scenes without lights, shadows and emission keep every pixel, except for ambient light with `indirect_sh_scale` below 1.
  Splats still get no brighter than white, so they do not glow like a mesh in strong light.
  [How light is added](docs/architecture/lighting-system.md#light-in-linear-space).
- **Saving a scene no longer overwrites the source file of an imported world**. After a `.gsplatworld` was imported again
  while a scene showed it, the next scene save wrote the loaded world over the source file. A world imported as a paged V4
  package has no splats in memory, so an empty world of about 240 bytes replaced the source; a streamable import replaced it
  with its own baked copy. A reimported world no longer counts as changed. Saving a changed imported world, PLY or SPZ is
  refused with a message that says how to keep the change, and leaves the file as it is. A script that builds a new world can
  still write it over an existing file.
- **`ResourceSaver.save()` no longer writes an empty world and reports success**. A `.tres` or `.res` of a
  `GaussianSplatWorld` never held its splats. The save now fails with a message that names what works. The same holds for a
  `.gsplatworld` of a paged world. Scenes and resources that refer to a world file are saved as before. A world that has no
  file and is stored inside a scene is covered by the next entry.
- **Saving a scene no longer loses splats without a word** (#1795). A `GaussianSplatWorld` or `GaussianData` that has no file
  of its own was stored in the scene without its splats. A `GaussianSplatWorld3D` with such a world now shows a configuration
  warning, and "Save World as File" in its inspector writes it to a `.gsplatworld` file next to the scene. Every save of a scene
  or resource, by the editor, a script or a game, prints an error that names the nodes and what is lost. `GaussianSplatAsset`
  was never affected.
- Changing `rendering/gaussian_splatting/lod/max_distance` (or the quality tier behind it) while the game runs had no effect on renderers without a streaming system. The culler now takes the new value on its next frame. `GaussianSplatWorld3D` and splat nodes set their own draw distance and are not affected.
- A hidden `GaussianSplatWorld3D` (its own `visible`, or a hidden parent) was still drawn when visible splat nodes shared its renderer. On the HLOD route it now draws and casts nothing while hidden, and shows again without rebuilding its bundle. Render stats `hlod_world_hidden` and `hlod_world_hidden_frames` report it. While hidden, the world keeps its bundle, its atlas pages and its splat reserve in VRAM. A streamed world stops streaming, and staged edits wait until the world is shown again (#1719).
- Splats vanished when the camera's view angle was below 28 degrees on either axis (zoom, scopes, narrow portrait windows). They are drawn now, and a perspective view that is refused for its focal length says so once (#1745).
- **A growing sort storage no longer stalls a frame on shader compilation.** Every new radix sorter compiled its compute shaders from
  source again, also when only its capacity had changed. Sorters with the same device, digit width, key width, workgroup size and
  subgroup use now share them. Growing from 113 to 451 MiB at 4K took 16 to 24 ms in the frame it happened in, now 4 to 6 ms (RTX 3090).
- Duplicated mike version/alias in docs deploy workflow
- GDScript const compatibility in benchmark scripts
- Missing `ColorGradingResource` include and `batches_completed` getter
- Trailing whitespace in sorting pipeline
- CPU fallback and OneSweep support in sorting validation
- Compositor R/W hazard from compute `imageLoad` on live destination (scratch-copy path) — #256 black-blocks regression (#332)
- doctest argv ownership in GPU test harness via RAII (`gs_gpu_test_runner.cpp`, `tests/test_main.cpp`) (#339)
