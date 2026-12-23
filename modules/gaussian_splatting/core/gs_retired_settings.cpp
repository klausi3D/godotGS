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
