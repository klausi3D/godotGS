#ifndef GS_RETIRED_SETTINGS_H
#define GS_RETIRED_SETTINGS_H

class ProjectSettings;

// Project settings that were removed. ProjectSettings keeps an unknown key silently, so a project that still sets one
// would never learn that it does nothing.
namespace gs_retired_settings {

struct Entry {
	const char *key; // Below rendering/gaussian_splatting/; a full path here would read as a live setting to the manifest check.
	const char *replacement; // Same form, or nullptr when there is none.
};

// Must match retired_settings in config/project_settings_public_api_baseline.json
// (tests/check_project_settings_manifest.py compares both).
inline constexpr Entry LIST[] = {
	{ "compression/adaptive_chunk_size", nullptr },
	{ "compression/max_chunk_size", nullptr },
	{ "compression/min_chunk_size", nullptr },
	{ "debug/enable_mainloop_probes", nullptr },
	{ "debug/layout_hint_validation_strict", nullptr },
	{ "lod/hlod_runtime_cut_enabled", nullptr },
	{ "max_gpu_buffer_count", nullptr },
	{ "pipeline/enable_two_stage_sort", nullptr },
	{ "pipeline/sh_amortization_disable_on_visibility_change", nullptr },
	{ "pipeline/sh_amortization_visibility_threshold", nullptr },
	{ "sorting/hybrid_batch_size", nullptr },
	{ "sorting/hybrid_trigger_elements", nullptr },
	{ "sorting/onesweep_max_elements", nullptr },
	{ "streaming/async_io_enabled", nullptr },
	{ "streaming/layout_hint_validation_strict", nullptr },
	{ "streaming/route_policy", nullptr },
	{ "streaming/sh_progressive_load", nullptr },
};

// Settings that are still registered, but that only the chunk-streaming route read. Its code is deleted, so they do nothing; they
// go in a later change. test_config_validation.h requires every registered
// streaming/ setting to be here.
inline constexpr Entry CHUNK_ROUTE_LIST[] = {
	{ "lod/blend_distance", nullptr },
	{ "lod/blend_enabled", nullptr },
	{ "lod/diagnostic_logging", nullptr },
	{ "lod/hysteresis_zone", nullptr },
	{ "lod/num_levels", nullptr },
	{ "lod/opacity_fade_enabled", nullptr },
	{ "lod/sh_reduction_enabled", nullptr },
	{ "lod/splat_skip_enabled", nullptr },
	{ "streaming/async_pack_enabled", nullptr },
	{ "streaming/auto_regulate_enabled", nullptr },
	{ "streaming/chunk_frustum_culling_enabled", nullptr },
	{ "streaming/chunk_frustum_padding", nullptr },
	{ "streaming/eviction_hysteresis_frames", nullptr },
	{ "streaming/max_chunk_loads_per_frame", nullptr },
	{ "streaming/max_chunks_in_vram", nullptr },
	{ "streaming/max_evictions_per_frame", nullptr },
	{ "streaming/max_pack_jobs_in_flight", nullptr },
	{ "streaming/max_prefetch_chunk_scan_per_frame", nullptr },
	{ "streaming/max_prefetch_loads_per_frame", nullptr },
	{ "streaming/max_sync_fallback_loads_per_frame", nullptr },
	{ "streaming/max_sync_fallback_queue_size", nullptr },
	{ "streaming/max_upload_mb_per_frame", nullptr },
	{ "streaming/max_upload_mb_per_second", nullptr },
	{ "streaming/max_upload_mb_per_slice", nullptr },
	{ "streaming/max_visible_chunk_scan_per_frame", nullptr },
	{ "streaming/min_chunks_in_vram", nullptr },
	{ "streaming/pack_worker_threads", nullptr },
	{ "streaming/predictive_prefetch_enabled", nullptr },
	{ "streaming/prefetch_lookahead_distance", nullptr },
	{ "streaming/queue_pressure_candidate_scan_throttle_enabled", nullptr },
	{ "streaming/queue_pressure_candidate_scan_throttle_min_queue_depth", nullptr },
	{ "streaming/queue_pressure_prefetch_scan_cap", nullptr },
	{ "streaming/queue_pressure_visible_scan_cap", nullptr },
	{ "streaming/regulation_step_percent", nullptr },
	{ "streaming/validate_upload_payload_checksums", nullptr },
	{ "streaming/vram_budget_mb", "hlod/route_vram_budget_mb" },
	{ "streaming/vram_warning_threshold_percent", nullptr },
	{ "streaming/zero_visible_recovery_cooldown_frames", nullptr },
	{ "streaming/zero_visible_recovery_log_interval_frames", nullptr },
	{ "streaming/zero_visible_recovery_mode", nullptr },
	{ "streaming/zero_visible_recovery_trigger_frames", nullptr },
};

// Prints one warning that lists every retired setting the project still sets; silent when there is none.
// Called once at startup, after the module's settings are registered.
void warn_if_set(const ProjectSettings *p_settings);
// The same for the settings of the chunk-streaming route: those with another value than their default. Called after the manager
// has registered them.
void warn_if_chunk_route_set(const ProjectSettings *p_settings);

} // namespace gs_retired_settings

#endif // GS_RETIRED_SETTINGS_H
