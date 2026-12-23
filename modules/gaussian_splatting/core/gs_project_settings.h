/**
 * @file gs_project_settings.h
 * @brief Shared ProjectSettings helper utilities for the Gaussian Splatting module.
 *
 * This header provides canonical, type-safe accessors for reading Godot
 * ProjectSettings values.  It replaces the many per-file static copies of
 * _get_bool_setting / _ps_get_uint / _ps_get_float that were duplicated
 * across the module.
 *
 * Usage:
 *   #include "core/gs_project_settings.h"
 *   bool val = gs::settings::get_bool(ps, "rendering/gaussian_splatting/debug/enable_all_debug", false);
 */

#ifndef GS_PROJECT_SETTINGS_H
#define GS_PROJECT_SETTINGS_H

#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/math/math_funcs.h"
#include "core/math/vector3.h"
#include "core/variant/variant.h"

namespace gs_low_pass {

// rendering/gaussian_splatting/rasterization/antialiasing_compensation. The key was a bool before #1737: a stored false
// reads as AUTOMATIC, a stored true as ALWAYS.
enum Mode {
	MODE_AUTOMATIC = 0, // Every source except a world with merged HLOD levels (#1741).
	MODE_ALWAYS = 1, // Every source whose asset does not record classic training (the old `true`).
	MODE_OFF = 2, // Only sources recorded as trained with antialiasing (the old `false`).
};

} // namespace gs_low_pass

namespace gs {

static constexpr int GS_MIN_MAX_SPLAT_COUNT = 1000;  // Minimum allowed quality/max_splat_count floor.

// Canonical user-facing lod_bias range for the scene-facing nodes
// (GaussianSplatNode3D / GaussianSplatWorld3D). Single source of truth for the
// setter CLAMP and the editor PROPERTY_HINT_RANGE so they can never drift.
// The low-level GaussianSplatRenderer intentionally accepts a wider internal
// range ([0.01, 8.0]) as a permissive superset — node values are always
// pre-clamped to this range before reaching it, so the renderer's range never
// narrows a node value; it only allows programmatic/preset callers a wider span.
static constexpr float GS_LOD_BIAS_MIN = 0.1f;
static constexpr float GS_LOD_BIAS_MAX = 4.0f;
// Keep this hint string numerically equal to [GS_LOD_BIAS_MIN, GS_LOD_BIAS_MAX]
// (PROPERTY_HINT_RANGE needs a compile-time string literal, so it can't embed
// the constexpr floats directly).
#define GS_LOD_BIAS_HINT_RANGE "0.1,4.0,0.1"

namespace settings {

// Keep the project setting path and the node property names distinct and canonical. Node properties are row-local
// opt-ins, while get_wind_settings() is the sole reader of the project-wide wind family.
inline constexpr const char *WIND_ENABLED_PATH = "rendering/gaussian_splatting/animation/wind_enabled";
inline constexpr const char *WIND_STRENGTH_PATH = "rendering/gaussian_splatting/animation/wind_strength";
inline constexpr const char *WORLD_WIND_MODE_PROPERTY = "wind_mode";
inline constexpr const char *WORLD_WIND_INTENSITY_PROPERTY = "wind_intensity";
inline constexpr const char *REGION_WIND_ENABLED_PROPERTY = "wind_enabled";
// Authoring-volume and PLY property name, not a project setting.
inline constexpr const char *WIND_WEIGHT_PROPERTY = "wind_weight";

/**
 * @brief Read a boolean from ProjectSettings with type coercion.
 *
 * Handles BOOL, INT (non-zero == true) and FLOAT (non-zero-approx == true).
 * Returns @p p_fallback when @p p_ps is null, the setting does not exist, or the
 * stored type cannot be coerced.
 */
static inline bool get_bool(ProjectSettings *p_ps, const StringName &p_name, bool p_fallback) {
	ERR_FAIL_NULL_V(p_ps, p_fallback);

	if (!p_ps->has_setting(p_name)) {
		return p_fallback;
	}

	Variant value = p_ps->get_setting_with_override(p_name);
	if (value.get_type() == Variant::BOOL) {
		return (bool)value;
	}
	if (value.get_type() == Variant::INT) {
		return value.operator int64_t() != 0;
	}
	if (value.get_type() == Variant::FLOAT) {
		return !Math::is_zero_approx((float)value.operator double());
	}

	return p_fallback;
}

/**
 * @brief Read an unsigned 32-bit integer from ProjectSettings with type coercion.
 *
 * Handles INT and FLOAT types.  Negative values fall back to @p p_fallback.
 */
static inline uint32_t get_uint(ProjectSettings *p_ps, const StringName &p_name, uint32_t p_fallback) {
	if (!p_ps || !p_ps->has_setting(p_name)) {
		return p_fallback;
	}

	Variant value = p_ps->get_setting_with_override(p_name);
	if (value.get_type() == Variant::INT) {
		int64_t v = value.operator int64_t();
		return v < 0 ? p_fallback : uint32_t(v);
	}
	if (value.get_type() == Variant::FLOAT) {
		double v = value.operator double();
		return v < 0.0 ? p_fallback : uint32_t(Math::round(v));
	}

	return p_fallback;
}

/**
 * @brief Read a float from ProjectSettings with type coercion.
 *
 * Handles FLOAT and INT types.
 */
static inline float get_float(ProjectSettings *p_ps, const StringName &p_name, float p_fallback) {
	if (!p_ps || !p_ps->has_setting(p_name)) {
		return p_fallback;
	}

	Variant value = p_ps->get_setting_with_override(p_name);
	if (value.get_type() == Variant::FLOAT) {
		return (float)value.operator double();
	}
	if (value.get_type() == Variant::INT) {
		return (float)value.operator int64_t();
	}

	return p_fallback;
}

/**
 * @brief Read a signed integer from ProjectSettings with type coercion.
 *
 * Unlike get_uint, preserves negative values (needed for sentinel defaults).
 * Handles INT, FLOAT, and BOOL (for backward-compatible bool-to-int migration).
 */
static inline int get_int(ProjectSettings *p_ps, const StringName &p_name, int p_fallback) {
	if (!p_ps || !p_ps->has_setting(p_name)) {
		return p_fallback;
	}
	Variant value = p_ps->get_setting_with_override(p_name);
	if (value.get_type() == Variant::INT) {
		return static_cast<int>(value.operator int64_t());
	}
	if (value.get_type() == Variant::FLOAT) {
		return static_cast<int>(Math::round(value.operator double()));
	}
	if (value.get_type() == Variant::BOOL) {
		return value.operator bool() ? 1 : 0;
	}
	return p_fallback;
}

/**
 * @brief Convenience: check whether "all debug" is enabled for the GS module.
 */
static inline bool is_all_debug_enabled(ProjectSettings *p_ps) {
	return get_bool(p_ps, "rendering/gaussian_splatting/debug/enable_all_debug", false);
}

/**
 * @brief Project mode of the low-pass opacity compensation (#1173, #1737).
 *
 * `rendering/gaussian_splatting/rasterization/antialiasing_compensation`, see
 * gs_low_pass::Mode. Project files from before #1737 store a bool: false reads as
 * automatic, true as always. An unknown value or no ProjectSettings reads as the
 * default, automatic.
 */
static inline gs_low_pass::Mode get_antialiasing_compensation_mode(ProjectSettings *p_ps) {
	const int mode = get_int(p_ps, "rendering/gaussian_splatting/rasterization/antialiasing_compensation", gs_low_pass::MODE_AUTOMATIC);
	return mode == gs_low_pass::MODE_ALWAYS || mode == gs_low_pass::MODE_OFF ? gs_low_pass::Mode(mode) : gs_low_pass::MODE_AUTOMATIC;
}

/**
 * @brief Check whether data-level debug logging is enabled.
 */
static inline bool is_data_log_enabled() {
#ifdef GS_SILENCE_LOGS
	return false;
#else
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!ps) {
		return false;
	}
	if (is_all_debug_enabled(ps)) {
		return true;
	}
	return get_bool(ps, "rendering/gaussian_splatting/debug/enable_data_logging", false);
#endif
}

/**
 * @brief Check whether per-frame debug logging is enabled.
 */
static inline bool is_frame_log_enabled() {
#ifdef GS_SILENCE_LOGS
	return false;
#else
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!ps) {
		return false;
	}
	if (is_all_debug_enabled(ps)) {
		return true;
	}
	return get_bool(ps, "rendering/gaussian_splatting/debug/enable_frame_logging", false);
#endif
}

/**
 * @brief Whether ANY debug logging (frame-level or data-level) is enabled.
 *
 * Canonical replacement for the per-file `all_debug || frame || data` gate
 * functions. Like is_frame_log_enabled()/is_data_log_enabled(), this honors the
 * GS_SILENCE_LOGS build flag (returns false in a silenced build), which the
 * old hand-rolled local copies did not.
 */
static inline bool is_any_debug_log_enabled() {
	return is_frame_log_enabled() || is_data_log_enabled();
}

// Streaming route policy constants.
enum GSStreamingRoutePolicy {
	GS_ROUTE_RESIDENT = 0,
	GS_ROUTE_STREAMING = 1,
};

struct GSSphereEffectorSettings {
	int max_effectors = 1;
	bool enabled = false;
	Vector3 center = Vector3();
	float radius = 0.0f;
	float strength = 0.0f;
	float falloff = 2.0f;
	float frequency = 2.0f;
	bool affect_position = true;
	bool affect_opacity = false;
	float opacity_strength = 1.0f;
	float target_opacity = 0.0f;
};

/**
 * @brief The eight `rendering/gaussian_splatting/animation/wind_*` settings.
 *
 * THE reader for the group. It used to be read in three places with three
 * hand-kept copies of the same StringName list -- the baseline parameter
 * producer and the cull/lighting signature hash (both in
 * renderer/render_pipeline_stages.cpp) and the depth/sort pass uniform fill
 * (interfaces/gpu_sorting_pipeline.cpp) -- and in **zero** places by the
 * painterly producer, which is #1018: painterly left `wind_time_seconds` at its
 * struct default `0.0f` forever, so per-node wind rendered frozen mid-sway
 * instead of animating.
 *
 * All three copies are gone. tests/ci/check_render_param_family_producers.py
 * rule 8 fails the build if a second file reads
 * `rendering/gaussian_splatting/animation/wind_*` again -- the sort-pass copy
 * survived the first version of that guard because it inspects TileRenderParams
 * producers and the sort pass fills InstanceDepthParamsGPU instead.
 *
 * Read it with get_wind_settings() and write it with
 * apply_wind_to_render_params() so a producer cannot populate half the group.
 */
struct GSWindSettings {
	bool enabled = false;
	Vector3 direction = Vector3(1.0f, 0.0f, 0.0f);
	float strength = 0.0f;
	float frequency = 1.0f;
	float spatial_frequency = 0.1f;
	float time_scale = 1.0f;
};

static inline GSWindSettings get_wind_settings(ProjectSettings *p_ps) {
	GSWindSettings settings;
	if (!p_ps) {
		return settings;
	}
	settings.enabled = get_bool(p_ps, WIND_ENABLED_PATH, settings.enabled);
	settings.direction.x = get_float(p_ps, "rendering/gaussian_splatting/animation/wind_direction_x", settings.direction.x);
	settings.direction.y = get_float(p_ps, "rendering/gaussian_splatting/animation/wind_direction_y", settings.direction.y);
	settings.direction.z = get_float(p_ps, "rendering/gaussian_splatting/animation/wind_direction_z", settings.direction.z);
	settings.strength = get_float(p_ps, WIND_STRENGTH_PATH, settings.strength);
	settings.frequency = get_float(p_ps, "rendering/gaussian_splatting/animation/wind_frequency", settings.frequency);
	settings.spatial_frequency = get_float(p_ps, "rendering/gaussian_splatting/animation/wind_spatial_frequency", settings.spatial_frequency);
	settings.time_scale = get_float(p_ps, "rendering/gaussian_splatting/animation/wind_time_scale", settings.time_scale);
	return settings;
}

/**
 * @brief The wind phase for a frame, in the one form every pass must agree on.
 *
 * @param p_animation_time_seconds FrameState::animation_time_seconds, sampled
 *        once per frame by RenderFrameContextManager. Every pass in a frame
 *        must be handed the SAME sample: a pass that re-reads the clock gets a
 *        different phase and the splat it deforms lands somewhere the depth
 *        sort did not put it.
 */
static inline float compute_wind_time_seconds(const GSWindSettings &p_settings, double p_animation_time_seconds) {
	return float(p_animation_time_seconds * double(MAX(p_settings.time_scale, 0.0f)));
}

/**
 * @brief The six `rendering/gaussian_splatting/lighting/*` settings. #851.
 *
 * THE reader for the group. The baseline parameter producer and the lighting
 * signature hash each kept a hand-written copy of this list, and the painterly
 * producer read none of it, so under painterly all six settings were silently
 * inert. Read it here and write it with apply_lighting_to_render_params()
 * (renderer/tile_render_types.h) so the parameters and the render-cache
 * signature cannot disagree about a value.
 */
struct GSLightingSettings {
	float direct_light_scale = 0.5f;
	float indirect_sh_scale = 1.0f;
	float shadow_strength = 1.0f;
	float shadow_receiver_bias_scale = 0.2f;
	float shadow_receiver_bias_min = 0.0f;
	float shadow_receiver_bias_max = 0.0f;
};

static inline GSLightingSettings get_lighting_settings(ProjectSettings *p_ps) {
	GSLightingSettings settings;
	if (!p_ps) {
		return settings;
	}
	settings.direct_light_scale = get_float(p_ps, "rendering/gaussian_splatting/lighting/direct_light_scale", settings.direct_light_scale);
	settings.indirect_sh_scale = get_float(p_ps, "rendering/gaussian_splatting/lighting/indirect_sh_scale", settings.indirect_sh_scale);
	settings.shadow_strength = get_float(p_ps, "rendering/gaussian_splatting/lighting/shadow_strength", settings.shadow_strength);
	settings.shadow_receiver_bias_scale = get_float(p_ps, "rendering/gaussian_splatting/lighting/shadow_receiver_bias_scale", settings.shadow_receiver_bias_scale);
	settings.shadow_receiver_bias_min = get_float(p_ps, "rendering/gaussian_splatting/lighting/shadow_receiver_bias_min", settings.shadow_receiver_bias_min);
	settings.shadow_receiver_bias_max = get_float(p_ps, "rendering/gaussian_splatting/lighting/shadow_receiver_bias_max", settings.shadow_receiver_bias_max);
	return settings;
}

static inline const char *get_streaming_route_policy_token(int p_policy) {
	switch (p_policy) {
		case GS_ROUTE_RESIDENT:
			return "resident";
		case GS_ROUTE_STREAMING:
			return "streaming";
		default:
			return "unknown";
	}
}

static inline const char *get_streaming_route_policy_source(ProjectSettings *p_ps) {
	if (!p_ps) {
		return "default_fallback";
	}
	if (!p_ps->has_setting("rendering/gaussian_splatting/streaming/route_policy")) {
		return "default_fallback";
	}
	return "route_policy";
}

/**
 * @brief Resolve the effective streaming route policy.
 *
 * Scope: **world submissions only.** Consumed by GaussianSplatWorld3D when it
 * builds its WorldSubmission's residency hint (streaming vs resident backend).
 *
 * GaussianSplatNode3D (direct per-instance content) always publishes
 * SUBMISSION_RESIDENCY_HINT_RESIDENT regardless of this setting; do not treat
 * route_policy as a project-wide backend knob. If per-node backend steering is
 * ever needed, introduce a narrow per-world-group setting rather than
 * broadening this one.
 *
 * A world that takes the automatic HLOD route (lod/hlod_auto_route.h) gets
 * the resident hint whatever this says; route_policy decides every other world.
 */
static inline int get_streaming_route_policy(ProjectSettings *p_ps) {
	if (!p_ps) {
		return GS_ROUTE_STREAMING; // safe fallback: preserve existing behavior
	}
	return (int)get_uint(p_ps, "rendering/gaussian_splatting/streaming/route_policy",
			(uint32_t)GS_ROUTE_STREAMING);
}

static inline GSSphereEffectorSettings get_sphere_effector_settings(ProjectSettings *p_ps, bool p_warn_on_clamp = false) {
	GSSphereEffectorSettings settings;
	if (!p_ps) {
		return settings;
	}

	const int requested_max_effectors = get_int(p_ps, "rendering/gaussian_splatting/effects/max_effectors", settings.max_effectors);
	settings.max_effectors = CLAMP(requested_max_effectors, 0, 1);
	if (p_warn_on_clamp && requested_max_effectors > 1) {
		WARN_PRINT_ONCE("[GaussianSplatting] Only one sphere effector is currently supported. "
				"'rendering/gaussian_splatting/effects/max_effectors' was clamped to 1.");
	}

	settings.enabled = get_bool(p_ps, "rendering/gaussian_splatting/effects/sphere_effector_enabled", settings.enabled);
	settings.center.x = get_float(p_ps, "rendering/gaussian_splatting/effects/sphere_effector_center_x", settings.center.x);
	settings.center.y = get_float(p_ps, "rendering/gaussian_splatting/effects/sphere_effector_center_y", settings.center.y);
	settings.center.z = get_float(p_ps, "rendering/gaussian_splatting/effects/sphere_effector_center_z", settings.center.z);
	settings.radius = MAX(get_float(p_ps, "rendering/gaussian_splatting/effects/sphere_effector_radius", settings.radius), 0.0f);
	settings.strength = get_float(p_ps, "rendering/gaussian_splatting/effects/sphere_effector_strength", settings.strength);
	settings.falloff = MAX(get_float(p_ps, "rendering/gaussian_splatting/effects/sphere_effector_falloff", settings.falloff), 0.001f);
	settings.frequency = MAX(get_float(p_ps, "rendering/gaussian_splatting/effects/sphere_effector_frequency", settings.frequency), 0.1f);
	settings.affect_position = get_bool(p_ps, "rendering/gaussian_splatting/effects/sphere_effector_affect_position", settings.affect_position);
	settings.affect_opacity = get_bool(p_ps, "rendering/gaussian_splatting/effects/sphere_effector_affect_opacity", settings.affect_opacity);
	settings.opacity_strength = CLAMP(
			get_float(p_ps, "rendering/gaussian_splatting/effects/sphere_effector_opacity_strength", settings.opacity_strength),
			0.0f, 1.0f);
	settings.target_opacity = CLAMP(
			get_float(p_ps, "rendering/gaussian_splatting/effects/sphere_effector_target_opacity", settings.target_opacity),
			0.0f, 1.0f);
	settings.enabled = settings.enabled && settings.max_effectors > 0;
	return settings;
}

// The automatic HLOD route (lod/hlod_auto_route.h): on unless the project opts out. The fallback matches the
// registration in lod/lod_config.cpp.
inline bool get_hlod_runtime_cut_enabled(ProjectSettings *p_ps) {
    return get_bool(p_ps, "rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled", true);
}

// S6 cross-fade of HLOD transitions (ADR 6.7); the fallback matches the registration in lod/lod_config.cpp.
inline bool get_hlod_crossfade_enabled(ProjectSettings *p_ps) {
    return get_bool(p_ps, "rendering/gaussian_splatting/lod/hlod_crossfade_enabled", true);
}

// MF-1 (ADR beyond-VRAM I-8: no silent whole-world materialization): the bytes loading a V4 paged world into memory
// (GaussianSplatWorld::materialize_paged_resident) may peak at. 0 (or a negative value) = never load a paged world.
// The fallback matches the registration in lod/lod_config.cpp.
static constexpr int HLOD_PAGED_MATERIALIZE_RAM_BUDGET_DEFAULT_MB = 2048;
inline uint64_t get_hlod_paged_materialize_ram_budget_bytes(ProjectSettings *p_ps) {
    const int mb = get_int(p_ps, "rendering/gaussian_splatting/lod/hlod_paged_materialize_ram_budget_mb", HLOD_PAGED_MATERIALIZE_RAM_BUDGET_DEFAULT_MB);
    return mb <= 0 ? 0u : uint64_t(mb) << 20;
}

inline float get_hlod_tau_px(ProjectSettings *p_ps) {
    const float tau = get_float(p_ps, "rendering/gaussian_splatting/lod/hlod_tau_px", 1.0f);
    if (!Math::is_finite(tau) || tau <= 0.0f) {
        WARN_PRINT_ONCE("Invalid HLOD pixel threshold; using the documented 1px default.");
        return 1.0f;
    }
    return tau;
}

} // namespace settings
} // namespace gs

#endif // GS_PROJECT_SETTINGS_H
