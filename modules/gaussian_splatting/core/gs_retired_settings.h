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
	{ "max_gpu_buffer_count", nullptr },
	{ "pipeline/enable_two_stage_sort", nullptr },
	{ "pipeline/sh_amortization_disable_on_visibility_change", nullptr },
	{ "pipeline/sh_amortization_visibility_threshold", nullptr },
	{ "sorting/hybrid_batch_size", nullptr },
	{ "sorting/hybrid_trigger_elements", nullptr },
	{ "sorting/onesweep_max_elements", nullptr },
	{ "streaming/async_io_enabled", nullptr },
	{ "streaming/sh_progressive_load", nullptr },
};

// Prints one warning that lists every retired setting the project still sets; silent when there is none.
// Called once at startup, after the module's settings are registered.
void warn_if_set(const ProjectSettings *p_settings);

} // namespace gs_retired_settings

#endif // GS_RETIRED_SETTINGS_H
