#ifndef LOD_CONFIG_H
#define LOD_CONFIG_H

#include "core/string/ustring.h"
#include "core/config/project_settings.h"

/**
 * @file lod_config.h
 * @brief Distances of the Gaussian Splatting LOD, from the project settings.
 */

// Project settings paths for LOD configuration
#define LOD_CONFIG_SECTION "rendering/gaussian_splatting/lod/"
#define LOD_CONFIG_AUTOMATIC_OBJECT_DETAIL_PATH LOD_CONFIG_SECTION "automatic_object_detail"
#define LOD_CONFIG_HLOD_TAU_PATH LOD_CONFIG_SECTION "hlod_tau_px"
#define LOD_CONFIG_HLOD_CROSSFADE_PATH LOD_CONFIG_SECTION "hlod_crossfade_enabled"
#define LOD_CONFIG_HLOD_PAGED_MATERIALIZE_RAM_BUDGET_PATH LOD_CONFIG_SECTION "hlod_paged_materialize_ram_budget_mb"
#define LOD_CONFIG_ENABLED_PATH LOD_CONFIG_SECTION "enabled"
#define LOD_CONFIG_MAX_DISTANCE_PATH LOD_CONFIG_SECTION "max_distance"
#define LOD_CONFIG_BASE_THRESHOLD_PATH LOD_CONFIG_SECTION "base_threshold"
#define LOD_CONFIG_MIN_SCREEN_SIZE_PIXELS_PATH LOD_CONFIG_SECTION "min_screen_size_pixels"
#define LOD_CONFIG_BIAS_PATH LOD_CONFIG_SECTION "bias"

/**
 * @struct LODConfig
 * @brief Runtime configuration for distance-based LOD selection.
 */
struct LODConfig {
    // Core LOD settings
    bool enabled = true;              // Enable distance-based LOD
    float max_distance = 100.0f;      // Maximum render distance
    float base_threshold = 10.0f;     // max_distance is at least twice this

    // Project settings integration
    void load_from_project_settings();
    void save_to_project_settings() const;
    void reset_to_defaults();

    // Validation
    bool validate() const;

    // Constants for project settings paths
    static const String ENABLED_PATH;
    static const String MAX_DISTANCE_PATH;
    static const String BASE_THRESHOLD_PATH;
};

// Global configuration instance
extern LODConfig g_lod_config;

// Configuration management functions
void initialize_lod_config();
void register_lod_project_settings();
// Reloads g_lod_config once after any ProjectSettings settings_changed signal. GPUCuller calls it
// when it reads g_lod_config, so a runtime lod/ or tier change also reaches renderers that own no
// streaming system. Values set directly in code survive until the next change. Returns true when it
// reloaded.
bool lod_config_reload_if_settings_changed();

#endif // LOD_CONFIG_H
