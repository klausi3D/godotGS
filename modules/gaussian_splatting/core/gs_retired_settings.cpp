#include "gs_retired_settings.h"

#include "core/config/project_settings.h"
#include "core/error/error_macros.h"

void gs_retired_settings::warn_if_set(const ProjectSettings *p_settings) {
	if (!p_settings) {
		return;
	}
	const String prefix = "rendering/gaussian_splatting/";
	String found;
	for (const Entry &entry : LIST) {
		const String key = prefix + entry.key;
		if (!p_settings->has_setting(key)) {
			continue;
		}
		found += "\n  " + key;
		if (entry.replacement) {
			found += " (use " + prefix + entry.replacement + ")";
		}
	}
	if (!found.is_empty()) {
		WARN_PRINT("This project sets Gaussian Splatting settings that were removed and have no effect. Delete them from project.godot:" + found);
	}
}

void gs_retired_settings::warn_if_chunk_route_set(const ProjectSettings *p_settings) {
	if (!p_settings) {
		return;
	}
	const String prefix = "rendering/gaussian_splatting/";
	String found;
	for (const Entry &entry : CHUNK_ROUTE_LIST) {
		const StringName key = prefix + entry.key;
		if (!p_settings->has_setting(key) || p_settings->get_setting_with_override(key) == p_settings->property_get_revert(key)) {
			continue;
		}
		found += "\n  " + String(key);
		if (entry.replacement) {
			found += " (use " + prefix + entry.replacement + ")";
		}
	}
	if (!found.is_empty()) {
		WARN_PRINT("This project sets Gaussian Splatting settings of the older chunk-streaming route, which draws nothing any more. They have no "
				   "effect, and their values are not carried over; a memory limit has to be set again. See the changelog." + found);
	}
}
