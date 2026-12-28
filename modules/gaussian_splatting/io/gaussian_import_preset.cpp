#include "gaussian_import_preset.h"

#include "core/math/math_funcs.h"
#include "core/string/string_name.h"
#include "core/string/translation.h"

int gaussian_import_splat_count(int p_original_count, int p_max_splats, double p_density) {
    if (p_original_count <= 0) {
        return 0;
    }
    const int limit = p_max_splats > 0 ? MIN(p_original_count, p_max_splats) : p_original_count;
    const int sampled = int(Math::round(p_original_count * CLAMP(p_density, 0.1, 1.0)));
    return CLAMP(sampled, 1, limit);
}

static Vector<GaussianImportPresetDefinition> &_gaussian_import_presets() {
    static Vector<GaussianImportPresetDefinition> presets;
    if (presets.is_empty()) {
        // Ultra is intentionally FIRST so it is the default preset for new
        // .ply/.spz imports — Godot uses preset index 0 as the default options
        // for a freshly imported file. Ultra keeps every splat
        // (max_splats = 0, density_multiplier = 1.0), so imported assets are not
        // pruned unless the user explicitly picks a lighter preset per asset.
        GaussianImportPresetDefinition ultra;
        ultra.id = "ultra";
        ultra.display_name = RTR("Ultra Quality");
        ultra.max_splats = 0;
        ultra.density_multiplier = 1.0;
        ultra.enable_lod = true;
        ultra.optimize_for_gpu = true;
        ultra.thumbnail_style = 2; // normals style
        ultra.include_statistics = true;
        ultra.include_memory_estimate = true;
        ultra.default_thumbnail_size = 192;
        ultra.default_asset_type = 0;
        presets.push_back(ultra);

        GaussianImportPresetDefinition mobile;
        mobile.id = "mobile";
        mobile.display_name = RTR("Mobile");
        mobile.max_splats = 250000;
        mobile.density_multiplier = 0.4;
        mobile.enable_lod = true;
        mobile.optimize_for_gpu = true;
        mobile.thumbnail_style = 1; // density
        mobile.include_statistics = true;
        mobile.include_memory_estimate = true;
        mobile.default_thumbnail_size = 96;
        mobile.default_asset_type = 0;
        presets.push_back(mobile);

        GaussianImportPresetDefinition desktop;
        desktop.id = "desktop";
        desktop.display_name = RTR("Desktop");
        desktop.max_splats = 750000;
        desktop.density_multiplier = 0.7;
        desktop.enable_lod = true;
        desktop.optimize_for_gpu = true;
        desktop.thumbnail_style = 0; // color
        desktop.include_statistics = true;
        desktop.include_memory_estimate = true;
        desktop.default_thumbnail_size = 128;
        desktop.default_asset_type = 0;
        presets.push_back(desktop);

        GaussianImportPresetDefinition high;
        high.id = "high";
        high.display_name = RTR("High Quality");
        high.max_splats = 1000000;
        high.density_multiplier = 1.0;
        high.enable_lod = true;
        high.optimize_for_gpu = true;
        high.thumbnail_style = 0;
        high.include_statistics = true;
        high.include_memory_estimate = true;
        high.default_thumbnail_size = 160;
        high.default_asset_type = 0;
        presets.push_back(high);

        GaussianImportPresetDefinition development;
        development.id = "development";
        development.display_name = RTR("Development");
        development.max_splats = 0;
        development.density_multiplier = 1.0;
        development.enable_lod = false;
        development.optimize_for_gpu = false;
        development.thumbnail_style = 3; // heatmap
        development.include_statistics = true;
        development.include_memory_estimate = true;
        development.default_thumbnail_size = 128;
        development.default_asset_type = 1; // dynamic asset for iteration
        presets.push_back(development);
    }
    return presets;
}

const Vector<GaussianImportPresetDefinition> &gaussian_get_import_presets() {
    return _gaussian_import_presets();
}

int gaussian_find_import_preset_index(const String &p_id) {
    const Vector<GaussianImportPresetDefinition> &presets = _gaussian_import_presets();
    String lower = p_id.to_lower();
    for (int i = 0; i < presets.size(); i++) {
        if (presets[i].id == lower) {
            return i;
        }
    }
    return -1;
}

const GaussianImportPresetDefinition &gaussian_get_import_preset_by_index(int p_index) {
    const Vector<GaussianImportPresetDefinition> &presets = _gaussian_import_presets();
    int clamped = CLAMP(p_index, 0, presets.size() - 1);
    return presets[clamped];
}

const GaussianImportPresetDefinition &gaussian_get_import_preset_by_name(const String &p_name) {
    int idx = gaussian_find_import_preset_index(p_name);
    if (idx < 0) {
        return gaussian_get_import_preset_by_index(0); // fallback to the default (ultra) — never prune on an unknown id
    }
    return gaussian_get_import_preset_by_index(idx);
}
