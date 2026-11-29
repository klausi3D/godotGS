#pragma once

#include "../lod/lod_config.h"

#include "core/config/project_settings.h"

// One-route PR-6 (owner decision OD-1): a resident world without an HLOD tree now gets an in-core tree at submission and
// takes the HLOD route. A test whose property is the chunk-streaming or the canonical resident route of such a world pins
// the documented opt-out, rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled = false ("exact old routing",
// lod/hlod_auto_route.h), for its own scope; the property and its thresholds are unchanged. The new default is covered
// by the resident auto-tree cases of test_hlod_auto_route.cpp and the GPU proof in test_hlod_resident_main_view.gd. Goes
// away with the opt-out (one-route PR-11) and the chunk route (PR-13).
struct GsTestHlodCutOptOut {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	bool had = false;
	Variant previous;
	GsTestHlodCutOptOut() {
		if (!ps) {
			return;
		}
		had = ps->has_setting(LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH);
		previous = had ? ps->get_setting(LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH) : Variant();
		ps->set_setting(LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH, false);
	}
	~GsTestHlodCutOptOut() {
		if (!ps) {
			return;
		}
		if (had) {
			ps->set_setting(LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH, previous);
		} else {
			ps->clear(LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH);
		}
	}
	GsTestHlodCutOptOut(const GsTestHlodCutOptOut &) = delete;
	GsTestHlodCutOptOut &operator=(const GsTestHlodCutOptOut &) = delete;
};
