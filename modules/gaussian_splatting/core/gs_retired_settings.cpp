#include "gs_retired_settings.h"

#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/templates/local_vector.h"

static const char *PREFIX = "rendering/gaussian_splatting/";

// Every setting of this module that the project knows, feature overrides included.
static LocalVector<String> known_settings(const ProjectSettings *p_settings) {
	List<PropertyInfo> properties;
	p_settings->get_property_list(&properties);
	LocalVector<String> names;
	for (const PropertyInfo &property : properties) {
		if (property.name.begins_with(PREFIX)) {
			names.push_back(property.name);
		}
	}
	return names;
}

// A feature override ("<key>.windows") counts too: a project may set nothing else, or set it for another platform only.
static bool is_key_or_override(const String &p_name, const String &p_key) {
	return p_name == p_key || p_name.begins_with(p_key + ".");
}

void gs_retired_settings::warn_if_set(const ProjectSettings *p_settings) {
	if (!p_settings) {
		return;
	}
	const String prefix = PREFIX;
	const LocalVector<String> names = known_settings(p_settings);
	String found;
	for (const Entry &entry : LIST) {
		const String key = prefix + entry.key;
		for (const String &name : names) {
			if (!is_key_or_override(name, key)) {
				continue;
			}
			found += "\n  " + name;
			if (entry.replacement) {
				found += " (use " + prefix + entry.replacement + ")";
			}
			if (String(entry.key) == "lod/hlod_runtime_cut_enabled") {
				found += " (all worlds take the HLOD route now, so a project that had set it to false looks different)";
			}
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
	const String prefix = PREFIX;
	const LocalVector<String> names = known_settings(p_settings);
	String found;
	for (const Entry &entry : CHUNK_ROUTE_LIST) {
		const String key = prefix + entry.key;
		const Variant default_value = p_settings->property_get_revert(key);
		for (const String &name : names) {
			if (!is_key_or_override(name, key) || p_settings->get_setting(name) == default_value) {
				continue;
			}
			found += "\n  " + name;
			if (entry.replacement) {
				found += " (use " + prefix + entry.replacement + ")";
			}
		}
	}
	if (!found.is_empty()) {
		WARN_PRINT("This project sets Gaussian Splatting settings of the older chunk-streaming route, which draws nothing any more. They have no "
				   "effect, and their values are not carried over; a memory limit has to be set again. See the changelog." + found);
	}
}
