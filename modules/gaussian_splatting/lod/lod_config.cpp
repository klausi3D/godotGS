#include "lod_config.h"
#include "../core/gs_project_settings.h"
#include "../core/quality_tier_config.h"
#include "core/config/project_settings.h"
#include "core/math/math_funcs.h"
#include "core/object/callable_method_pointer.h"
#include "../logger/gs_logger.h"
#include <atomic>

namespace {
// Same latch as sh_config_reload_if_settings_changed().
std::atomic<bool> lod_config_reload_pending{ false };
std::atomic<bool> lod_config_listener_connected{ false };

void _lod_config_on_project_settings_changed() {
    lod_config_reload_pending.store(true, std::memory_order_release);
}

void _lod_config_connect_settings_listener() {
    if (lod_config_listener_connected.load(std::memory_order_acquire)) {
        return;
    }
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps) {
        return;
    }
    Callable callback = callable_mp_static(&_lod_config_on_project_settings_changed);
    if (!ps->is_connected("settings_changed", callback)) {
        ps->connect("settings_changed", callback);
    }
    lod_config_listener_connected.store(true, std::memory_order_release);
}

} // namespace

// Static path constants
const String LODConfig::ENABLED_PATH = LOD_CONFIG_ENABLED_PATH;
const String LODConfig::MAX_DISTANCE_PATH = LOD_CONFIG_MAX_DISTANCE_PATH;
const String LODConfig::BASE_THRESHOLD_PATH = LOD_CONFIG_BASE_THRESHOLD_PATH;

// Global configuration instance
LODConfig g_lod_config;

void LODConfig::load_from_project_settings() {
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps) {
        return;
    }

    auto get_bool = [ps](const StringName &name, bool fallback) -> bool {
        if (!ps->has_setting(name)) return fallback;
        Variant value = ps->get_setting_with_override(name);
        if (value.get_type() == Variant::BOOL) {
            return value.operator bool();
        }
        if (value.get_type() == Variant::INT) {
            return value.operator int64_t() != 0;
        }
        return fallback;
    };

    auto get_float = [ps](const StringName &name, float fallback) -> float {
        if (!ps->has_setting(name)) return fallback;
        Variant value = ps->get_setting_with_override(name);
        if (value.get_type() == Variant::FLOAT) {
            return static_cast<float>(value.operator double());
        }
        if (value.get_type() == Variant::INT) {
            return static_cast<float>(value.operator int64_t());
        }
        return fallback;
    };

    enabled = get_bool(LOD_CONFIG_ENABLED_PATH, enabled);

    // Sentinel-based tier seeding for max_distance and base_threshold.
    // -1.0f means "not explicitly set by user" -- check active tier.
    float raw_max_distance = get_float(LOD_CONFIG_MAX_DISTANCE_PATH, -1.0f);
    float raw_base_threshold = get_float(LOD_CONFIG_BASE_THRESHOLD_PATH, -1.0f);

    // Resolve sentinels via tier config.
    const String tier_preset = ps->get_setting("rendering/gaussian_splatting/quality/tier_preset", "custom");
    QualityTierConfig tier_config;
    bool has_tier = get_quality_tier_config(tier_preset, tier_config);

    if (raw_max_distance < 0.0f) {
        max_distance = (has_tier && tier_config.lod_max_distance > 0.0f) ? tier_config.lod_max_distance : 100.0f;
    } else {
        max_distance = raw_max_distance;
    }

    if (raw_base_threshold < 0.0f) {
        base_threshold = (has_tier && tier_config.lod_base_threshold > 0.0f) ? tier_config.lod_base_threshold : 10.0f;
    } else {
        base_threshold = raw_base_threshold;
    }

    // Validate and clamp values
    max_distance = MAX(base_threshold * 2.0f, max_distance);
    base_threshold = MAX(1.0f, base_threshold);
}

void LODConfig::save_to_project_settings() const {
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps) {
        return;
    }

    ps->set_setting(LOD_CONFIG_ENABLED_PATH, enabled);
    ps->set_setting(LOD_CONFIG_MAX_DISTANCE_PATH, max_distance);
    ps->set_setting(LOD_CONFIG_BASE_THRESHOLD_PATH, base_threshold);
}

void LODConfig::reset_to_defaults() {
    enabled = true;
    max_distance = 100.0f;
    base_threshold = 10.0f;
}

bool LODConfig::validate() const {
    if (max_distance <= 0.0f) {
        return false;
    }
    if (base_threshold <= 0.0f || base_threshold >= max_distance) {
        return false;
    }
    return true;
}

bool lod_config_reload_if_settings_changed() {
    _lod_config_connect_settings_listener();
    if (!lod_config_reload_pending.exchange(false, std::memory_order_acq_rel)) {
        return false;
    }
    g_lod_config.load_from_project_settings();
    return true;
}

// Global initialization
void initialize_lod_config() {
    register_lod_project_settings();
    // Connect before the first load, so no change between here and the first reader is missed.
    _lod_config_connect_settings_listener();
    g_lod_config.load_from_project_settings();
    GS_LOG_STREAMING_INFO("[LOD] Configuration loaded from project settings");
}

void register_lod_project_settings() {
    // This function is called during module initialization to register
    // LOD-related project settings with default values
    GLOBAL_DEF(LOD_CONFIG_ENABLED_PATH, true);
    GLOBAL_DEF(LOD_CONFIG_MAX_DISTANCE_PATH, -1.0f);
    GLOBAL_DEF(LOD_CONFIG_BASE_THRESHOLD_PATH, -1.0f);

    // Legacy LOD settings (kept for compatibility)
    // Placed objects have no coarser cut to fill a rejected pixel-sized surface.
    // This diameter is independent of the resolution limit for world refinement.
    // -1 selects automatic coverage. Non-negative values always request a fixed cutoff.
    GLOBAL_DEF(LOD_CONFIG_MIN_SCREEN_SIZE_PIXELS_PATH, -1.0f);
    GLOBAL_DEF(LOD_CONFIG_BIAS_PATH, 1.0f);
    GLOBAL_DEF(LOD_CONFIG_HLOD_TAU_PATH, 1.0f);
    // S6 (ADR 6.7): the HLOD parent -> children switch is an opacity cross-fade over the refinement band. false restores
    // the hard switch with threshold hysteresis.
    GLOBAL_DEF(LOD_CONFIG_HLOD_CROSSFADE_PATH, true);
    // MF-1 (ADR beyond-VRAM I-8): the CPU memory, in MiB, loading a V4 paged world into memory may peak at. 0 = never.
    // The default mirrors gs::settings::HLOD_PAGED_MATERIALIZE_RAM_BUDGET_DEFAULT_MB.
    GLOBAL_DEF(LOD_CONFIG_HLOD_PAGED_MATERIALIZE_RAM_BUDGET_PATH, 2048);

    // Global importance-cull threshold behind the per-renderer
    // cull/importance_threshold override. GPUCuller reads this key
    // (interfaces/gpu_culler.cpp). The default is a -1 sentinel meaning
    // "auto": leave importance_cull_threshold to the runtime overflow
    // auto-tuner, exactly as before this key was registered (the raw read
    // used to fall back to the tuned member). Only an explicit override
    // (>= 0) pins a fixed threshold, so registration is behavior-neutral.
    GLOBAL_DEF("rendering/gaussian_splatting/lod/importance_threshold", -1.0f);
    if (ProjectSettings *ps = ProjectSettings::get_singleton()) {
        ps->set_custom_property_info(PropertyInfo(Variant::FLOAT,
                "rendering/gaussian_splatting/lod/importance_threshold",
                PROPERTY_HINT_RANGE, "-1.0,1.0,0.001"));
    }
}
