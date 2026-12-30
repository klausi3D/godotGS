#include "gpu_sorting_config.h"
#include "gpu_sorting_constants.h"
#include "sorting_settings_utils.h"
#include "sorting_config.h"
#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "../logger/gs_logger.h"

namespace {
// Read max_overlap_records_adaptive_min defensively. The setting feeds an unsigned
// field, so a negative project value would wrap to a huge number and — via the
// accessor's upper clamp to max_overlap_records — pin the adaptive floor at the hard
// cap, silently disabling the shrink it is meant to bound. Read as signed and clamp to
// a sane lower bound (>=1) before narrowing.
uint32_t _load_adaptive_min(ProjectSettings *p_ps, const String &p_path, int64_t p_default) {
    const int64_t raw = int64_t(p_ps->get_setting(p_path, p_default));
    return uint32_t(CLAMP(raw, int64_t(1), int64_t(UINT32_MAX)));
}
} // namespace

// Project settings paths
const String GPUSortingConfig::SECTION_PATH = "rendering/gaussian_splatting/gpu_sorting/";
const String GPUSortingConfig::TARGET_TIME_PATH = "rendering/gaussian_splatting/diagnostics/sort_target_time_ms";
const String GPUSortingConfig::DEPRECATED_SORTING_TARGET_TIME_PATH = "rendering/gaussian_splatting/sorting/target_sort_time_ms";
const String GPUSortingConfig::LEGACY_TARGET_TIME_PATH = SECTION_PATH + "target_sort_time_ms";
const String GPUSortingConfig::MAX_ELEMENTS_PATH = SECTION_PATH + "max_sort_elements";
const String GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH = SECTION_PATH + "max_overlap_records";
const String GPUSortingConfig::BOUNDED_BUFFER_SHRINK_PATH = SECTION_PATH + "bounded_buffer_shrink_enabled";
const String GPUSortingConfig::ADAPTIVE_OVERLAP_BUDGET_PATH = SECTION_PATH + "adaptive_overlap_budget_enabled";
const String GPUSortingConfig::MAX_OVERLAP_RECORDS_ADAPTIVE_MIN_PATH = SECTION_PATH + "max_overlap_records_adaptive_min";
const String GPUSortingConfig::MAX_RASTER_SPLATS_PER_TILE_PATH = SECTION_PATH + "max_raster_splats_per_tile";
const String GPUSortingConfig::RADIX_BITS_PATH = SECTION_PATH + "radix_bits";
const String GPUSortingConfig::WORKGROUP_SIZE_PATH = SECTION_PATH + "workgroup_size";
const String GPUSortingConfig::KEY_BITS_PATH = SECTION_PATH + "key_bits";
const String GPUSortingConfig::TILE_BITS_PATH = SECTION_PATH + "tile_bits";
const String GPUSortingConfig::DEPTH_BITS_PATH = SECTION_PATH + "depth_bits";
const String GPUSortingConfig::ENABLE_TIE_BREAKER_PATH = SECTION_PATH + "enable_tie_breaker";
const String GPUSortingConfig::PERFORMANCE_LOGGING_PATH = SECTION_PATH + "enable_performance_logging";
const String GPUSortingConfig::LOG_INTERVAL_PATH = SECTION_PATH + "performance_log_interval";
const String GPUSortingConfig::BANDWIDTH_MONITORING_PATH = SECTION_PATH + "enable_bandwidth_monitoring";
const String GPUSortingConfig::DEBUG_VALIDATE_PREFIX_PATH = SECTION_PATH + "debug_validate_prefix";
const String GPUSortingConfig::ENABLE_PREFIX_READBACK_PATH = SECTION_PATH + "enable_prefix_readback";
const String GPUSortingConfig::PROFILING_PRESERVE_TIMESTAMPS_PATH = SECTION_PATH + "profiling_preserve_gpu_timestamps";
const String GPUSortingConfig::ENABLE_COMPUTE_RASTER_PATH = SECTION_PATH + "enable_compute_raster";
const String GPUSortingConfig::STRICT_GLOBAL_SORT_PATH = "rendering/gaussian_splatting/sorting/strict_global_sort";
const String GPUSortingConfig::VALIDATE_SORTED_OUTPUT_PATH = "rendering/gaussian_splatting/sorting/validate_sorted_output";
const String GPUSortingConfig::ENABLE_STAGE_TIMESTAMPS_PATH = SECTION_PATH + "enable_stage_timestamps";
const String GPUSortingConfig::SUBGROUP_PREFIX_MODE_PATH = SECTION_PATH + "subgroup_prefix_mode";
const String GPUSortingConfig::GPU_PRESET_PATH = SECTION_PATH + "gpu_preset";

// Global instance
GPUSortingConfig g_gpu_sorting_config;

void GPUSortingConfig::load_from_project_settings() {
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps) {
        return;
    }

    // Check if a preset is specified first
    String preset_name = ps->get_setting(GPU_PRESET_PATH, "");
    if (!preset_name.is_empty() && preset_name != "custom") {
        if (apply_preset(preset_name)) {
            // Preset applied successfully — load only debug/logging/profiling
            // overrides that are orthogonal to the sort layout. Per Codex P2 on
            // PR #325: reading key_bits / tile_bits / depth_bits /
            // enable_tie_breaker here would silently promote the
            // preset's layout back to the GLOBAL_DEF defaults, overriding a
            // preset's intentional layout choice. (max_raster_splats_per_tile is
            // read below behind a 0 "auto" sentinel, which cannot promote a
            // GLOBAL_DEF default over the preset; #1137.) Every preset now uses 64-bit
            // keys (the only shippable layout); 32-bit keys are reachable ONLY via
            // gpu_sorting/preset="custom", which falls through to the manual config
            // block below and reads every knob individually. This keeps the
            // flickering 32-bit depth-key path an explicit opt-in, never a silent
            // default or preset side effect.
            enable_performance_logging = ps->get_setting(PERFORMANCE_LOGGING_PATH, enable_performance_logging);
            performance_log_interval = ps->get_setting(LOG_INTERVAL_PATH, performance_log_interval);
            enable_bandwidth_monitoring = ps->get_setting(BANDWIDTH_MONITORING_PATH, enable_bandwidth_monitoring);
            debug_validate_prefix = ps->get_setting(DEBUG_VALIDATE_PREFIX_PATH, debug_validate_prefix);
            enable_prefix_readback = ps->get_setting(ENABLE_PREFIX_READBACK_PATH, enable_prefix_readback);
            profiling_preserve_gpu_timestamps = ps->get_setting(PROFILING_PRESERVE_TIMESTAMPS_PATH, profiling_preserve_gpu_timestamps);
            enable_compute_raster = ps->get_setting(ENABLE_COMPUTE_RASTER_PATH, enable_compute_raster);
            strict_global_sort = ps->get_setting(STRICT_GLOBAL_SORT_PATH, strict_global_sort);
            validate_sorted_output = ps->get_setting(VALIDATE_SORTED_OUTPUT_PATH, validate_sorted_output);
            enable_stage_timestamps = ps->get_setting(ENABLE_STAGE_TIMESTAMPS_PATH, enable_stage_timestamps);
            subgroup_prefix_mode = static_cast<uint8_t>(ps->get_setting(SUBGROUP_PREFIX_MODE_PATH, int(subgroup_prefix_mode)));
            // bounded_buffer_shrink / adaptive_overlap_budget / adaptive_min govern
            // scratch-buffer reclaim, NOT the sort LAYOUT (key/tile/depth bits), so a
            // project override must win under a named preset too. No preset customizes
            // them (apply_preset copies the struct defaults — now ON per GS-PERF-S2 — as
            // the baseline above), so reading with the current value as default keeps the
            // default-ON reclaim under every preset while still honoring an explicit
            // project override in either direction.
            bounded_buffer_shrink_enabled = ps->get_setting(BOUNDED_BUFFER_SHRINK_PATH, bounded_buffer_shrink_enabled);
            adaptive_overlap_budget_enabled = ps->get_setting(ADAPTIVE_OVERLAP_BUDGET_PATH, adaptive_overlap_budget_enabled);
            max_overlap_records_adaptive_min = _load_adaptive_min(ps, MAX_OVERLAP_RECORDS_ADAPTIVE_MIN_PATH, max_overlap_records_adaptive_min);
            // Honor an EXPLICITLY-overridden project max_overlap_records even
            // under a named preset. The preset supplies the per-tile overlap-sort
            // budget as a DEFAULT, but a value the project author set on purpose
            // is intentional and must win — otherwise the preset silently over- or
            // under-sizes the overlap sort buffers (the "high" budget of 100M
            // records is ~0.75 GiB of keys alone, 2.6 GiB across keys/values/radix
            // scratch, 28 B/record). max_overlap_records is GLOBAL_DEF'd with a 0 "auto"
            // sentinel (see initialize_gpu_sorting_config): 0 keeps the preset's
            // budget, any positive value is an explicit override. Detecting
            // explicitness by sentinel — not by value-equality against 100M — lets
            // a project pin ANY budget, including exactly 100M, on top of a preset
            // whose budget differs.
            const int64_t project_overlap = ps->get_setting(MAX_OVERLAP_RECORDS_PATH, 0);
            if (project_overlap > 0) {
                max_overlap_records = uint32_t(project_overlap);
            }
            // #1137: the per-tile raster cap follows the same sentinel rule. It is GLOBAL_DEF'd
            // as 0 ("auto": keep the preset's cap); a positive project value is an explicit
            // override and wins under a named preset too. Before #1137 the setting was
            // registered as 65536 and never read under a preset, so the editor showed 65536
            // while the default "high" preset rasterized at most 12288 records per tile.
            const int64_t project_raster_cap = ps->get_setting(MAX_RASTER_SPLATS_PER_TILE_PATH, 0);
            if (project_raster_cap > 0) {
                max_raster_splats_per_tile = uint32_t(MIN(project_raster_cap, int64_t(UINT32_MAX)));
            }
            if (enable_performance_logging) {
                print_config_summary();
            }
            return;
        }
        // Fall through to manual config if preset not recognized
    }

    // Load individual settings (custom configuration)
    // Resolving legacy aliases inspects ProjectSettings metadata (including
    // is_builtin_setting) which, unlike get_setting, is not locked. Off the
    // main thread use the last published value of this logging target.
    target_sort_time_ms = Thread::is_main_thread() ? gs::sorting_settings::get_target_sort_time_ms(ps, 2.0f)
                                                  : SortingStrategyConfig::load_from_project_settings().target_sort_time_ms;
    bool has_elements = ps->has_setting(MAX_ELEMENTS_PATH);
    // 0 is the "auto" sentinel (see initialize_gpu_sorting_config); a project
    // that does not pin a budget falls back to the historical 100M default.
    const int64_t overlap_setting = ps->get_setting(MAX_OVERLAP_RECORDS_PATH, 0);
    bool has_overlap = (overlap_setting > 0);
    max_sort_elements = ps->get_setting(MAX_ELEMENTS_PATH, 50000000);
    max_overlap_records = has_overlap ? uint32_t(overlap_setting) : 100000000u;
    // 0 is the "auto" sentinel (#1137); without a preset, auto means the historical 65536.
    const int64_t raster_cap_setting = ps->get_setting(MAX_RASTER_SPLATS_PER_TILE_PATH, 0);
    max_raster_splats_per_tile = (raster_cap_setting > 0) ? uint32_t(MIN(raster_cap_setting, int64_t(UINT32_MAX))) : 65536u;
    // Default ON (GS-PERF-S2); the struct default is the source of truth for the fallback.
    bounded_buffer_shrink_enabled = ps->get_setting(BOUNDED_BUFFER_SHRINK_PATH, bounded_buffer_shrink_enabled);
    adaptive_overlap_budget_enabled = ps->get_setting(ADAPTIVE_OVERLAP_BUDGET_PATH, adaptive_overlap_budget_enabled);
    max_overlap_records_adaptive_min = _load_adaptive_min(ps, MAX_OVERLAP_RECORDS_ADAPTIVE_MIN_PATH, 100000);
    GS_LOG_GPU_SORT_INFO(vformat("[GPUSortingConfig] LOADED: max_sort_elements=%d max_overlap_records=%d (has_elements=%d has_overlap=%d)",
            max_sort_elements, max_overlap_records, int(has_elements), int(has_overlap)));

    radix_bits = ps->get_setting(RADIX_BITS_PATH, GPUSortingConstants::DEFAULT_RADIX_BITS);
    workgroup_size = ps->get_setting(WORKGROUP_SIZE_PATH, GPUSortingConstants::DEFAULT_RADIX_WORKGROUP_SIZE);
    // Fallbacks MUST match the registered GLOBAL_DEF (and the shippable
    // contract): 64/32/32. The old 32/16/16 fallbacks were the known-bad
    // flicker config (GS-298) and would be silently selected by any read that
    // happened before GLOBAL_DEF registration. See GPUSortingConstants.
    key_bits = ps->get_setting(KEY_BITS_PATH, GPUSortingConstants::DEFAULT_KEY_BITS);
    tile_bits = ps->get_setting(TILE_BITS_PATH, GPUSortingConstants::DEFAULT_TILE_BITS);
    depth_bits = ps->get_setting(DEPTH_BITS_PATH, GPUSortingConstants::DEFAULT_DEPTH_BITS);
    enable_tie_breaker = ps->get_setting(ENABLE_TIE_BREAKER_PATH, false);

    enable_performance_logging = ps->get_setting(PERFORMANCE_LOGGING_PATH, false);
    performance_log_interval = ps->get_setting(LOG_INTERVAL_PATH, 100);
    enable_bandwidth_monitoring = ps->get_setting(BANDWIDTH_MONITORING_PATH, true);
    debug_validate_prefix = ps->get_setting(DEBUG_VALIDATE_PREFIX_PATH, false);
    enable_prefix_readback = ps->get_setting(ENABLE_PREFIX_READBACK_PATH, false);
    profiling_preserve_gpu_timestamps = ps->get_setting(PROFILING_PRESERVE_TIMESTAMPS_PATH, false);
    enable_compute_raster = ps->get_setting(ENABLE_COMPUTE_RASTER_PATH, false);
    strict_global_sort = ps->get_setting(STRICT_GLOBAL_SORT_PATH, true);
    validate_sorted_output = ps->get_setting(VALIDATE_SORTED_OUTPUT_PATH, false);
    enable_stage_timestamps = ps->get_setting(ENABLE_STAGE_TIMESTAMPS_PATH, true);
    subgroup_prefix_mode = static_cast<uint8_t>(ps->get_setting(SUBGROUP_PREFIX_MODE_PATH, int(SUBGROUP_PREFIX_AUTO)));

    if (enable_performance_logging) {
        print_config_summary();
    }
}

void GPUSortingConfig::save_to_project_settings() const {
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps) {
        return;
    }

    ps->set_setting(TARGET_TIME_PATH, target_sort_time_ms);
    // Migrate away from the deprecated alias spellings so a persisted config
    // does not keep re-triggering the read-time deprecation warning.
    if (ps->has_setting(DEPRECATED_SORTING_TARGET_TIME_PATH)) {
        ps->clear(DEPRECATED_SORTING_TARGET_TIME_PATH);
    }
    if (ps->has_setting(LEGACY_TARGET_TIME_PATH)) {
        ps->clear(LEGACY_TARGET_TIME_PATH);
    }
    ps->set_setting(MAX_ELEMENTS_PATH, max_sort_elements);
    ps->set_setting(MAX_OVERLAP_RECORDS_PATH, max_overlap_records);
    ps->set_setting(BOUNDED_BUFFER_SHRINK_PATH, bounded_buffer_shrink_enabled); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION
    ps->set_setting(ADAPTIVE_OVERLAP_BUDGET_PATH, adaptive_overlap_budget_enabled); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION
    ps->set_setting(MAX_OVERLAP_RECORDS_ADAPTIVE_MIN_PATH, max_overlap_records_adaptive_min); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION
    ps->set_setting(MAX_RASTER_SPLATS_PER_TILE_PATH, max_raster_splats_per_tile);

    ps->set_setting(RADIX_BITS_PATH, radix_bits);
    ps->set_setting(WORKGROUP_SIZE_PATH, workgroup_size);
    ps->set_setting(KEY_BITS_PATH, key_bits);
    ps->set_setting(TILE_BITS_PATH, tile_bits);
    ps->set_setting(DEPTH_BITS_PATH, depth_bits);
    ps->set_setting(ENABLE_TIE_BREAKER_PATH, enable_tie_breaker);

    ps->set_setting(PERFORMANCE_LOGGING_PATH, enable_performance_logging);
    ps->set_setting(LOG_INTERVAL_PATH, performance_log_interval);
    ps->set_setting(BANDWIDTH_MONITORING_PATH, enable_bandwidth_monitoring);
    ps->set_setting(DEBUG_VALIDATE_PREFIX_PATH, debug_validate_prefix);
    ps->set_setting(ENABLE_PREFIX_READBACK_PATH, enable_prefix_readback);
    ps->set_setting(PROFILING_PRESERVE_TIMESTAMPS_PATH, profiling_preserve_gpu_timestamps);
    ps->set_setting(ENABLE_COMPUTE_RASTER_PATH, enable_compute_raster);
    ps->set_setting(STRICT_GLOBAL_SORT_PATH, strict_global_sort); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION
    ps->set_setting(VALIDATE_SORTED_OUTPUT_PATH, validate_sorted_output); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION
    ps->set_setting(ENABLE_STAGE_TIMESTAMPS_PATH, enable_stage_timestamps); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION
    ps->set_setting(SUBGROUP_PREFIX_MODE_PATH, int(subgroup_prefix_mode)); // GS_CI_ALLOW_RENDER_PATH_SETTING_MUTATION

    ps->save();

    GS_LOG_GPU_SORT_INFO("[GPU Sorting Config] Configuration saved to project settings");
}

void GPUSortingConfig::reset_to_defaults() {
    target_sort_time_ms = 2.0f;
    max_sort_elements = 50000000;
    max_overlap_records = 100000000;
    max_raster_splats_per_tile = 65536;
    radix_bits = GPUSortingConstants::DEFAULT_RADIX_BITS;
    workgroup_size = GPUSortingConstants::DEFAULT_RADIX_WORKGROUP_SIZE;
    // 64-bit keys (32 tile + 32 depth) are the only shippable layout; 32-bit (16 depth bits)
    // bands/flickers on real-scan content (GS-298). reset_to_defaults() is also the recovery
    // path used by initialize_gpu_sorting_config() after a validation failure, so it must NOT
    // yield the 32-bit layout without an explicit gpu_preset="custom" opt-in.
    key_bits = 64;
    tile_bits = 32;
    depth_bits = 32;
    enable_tie_breaker = false;
    enable_performance_logging = false;
    performance_log_interval = 100;
    enable_bandwidth_monitoring = true;
    debug_validate_prefix = false;
    enable_prefix_readback = false;  // Disabled by default; GPU-driven pipeline uses indirect dispatch
    profiling_preserve_gpu_timestamps = false;
    enable_compute_raster = false;
    strict_global_sort = true;
    validate_sorted_output = false;
    enable_stage_timestamps = true;
    subgroup_prefix_mode = SUBGROUP_PREFIX_AUTO;
    bounded_buffer_shrink_enabled = true; // Default ON (GS-PERF-S2)
    adaptive_overlap_budget_enabled = true; // Default ON (GS-PERF-S2)
    max_overlap_records_adaptive_min = 100000;

    GS_LOG_GPU_SORT_INFO("[GPU Sorting Config] Reset to default configuration");
}

bool GPUSortingConfig::validate() const {
    // Absolute ceiling on sort elements: 500M * 8 bytes/element = 4.0 GB for the
    // 64-bit-key RadixSort temp keys, below RenderingDevice's uint32_t buffer-size
    // limit. This scalar alone is NOT sufficient — the histogram/wg-prefix buffers
    // scale with radix_bits/workgroup_size/key_bits and are the dominant term, so
    // the config-dependent check below must also pass. See
    // GPUSortingConstants::sort_path_max_buffer_bytes().
    const uint32_t MAX_SORT_ELEMENTS_LIMIT = 500000000;
    // Maximum overlap records budget: 200M records uses 5.2 GiB VRAM at the cap (28 B/record, BV-10).
    // Minimum: 100K records to ensure small scenes work.
    const uint32_t MIN_OVERLAP_RECORDS = 100000;
    const uint32_t MAX_OVERLAP_RECORDS_LIMIT = 200000000;
    const uint32_t MIN_RASTER_SPLATS_PER_TILE = 256;
    const uint32_t MAX_RASTER_SPLATS_PER_TILE = 65536;

    return target_sort_time_ms > 0.1f &&
           max_sort_elements > 1000 &&
           max_sort_elements <= MAX_SORT_ELEMENTS_LIMIT &&
           max_overlap_records >= MIN_OVERLAP_RECORDS &&
           max_overlap_records <= MAX_OVERLAP_RECORDS_LIMIT &&
           max_raster_splats_per_tile >= MIN_RASTER_SPLATS_PER_TILE &&
           max_raster_splats_per_tile <= MAX_RASTER_SPLATS_PER_TILE &&
           (radix_bits == 4 || radix_bits == 8) && // both supported; 4-bit is the default (8-bit measured slower, see gpu_sorting_constants.h); matches get_validation_errors
           (workgroup_size == 64 || workgroup_size == 128 || workgroup_size == 256 || workgroup_size == 512) &&
           (key_bits == 32 || key_bits == 64) &&
           (tile_bits + depth_bits > 0) &&
           (tile_bits + depth_bits <= key_bits) &&
           performance_log_interval > 0 &&
           subgroup_prefix_mode <= SUBGROUP_PREFIX_FORCE_OFF &&
           // Every sort-path buffer must fit RenderingDevice's uint32_t size
           // parameter. Checked last so the knob ranges above are already known
           // good when this runs.
           GPUSortingConstants::sort_path_allocation_fits_device_size(
                   uint64_t(max_sort_elements), radix_bits, workgroup_size, key_bits);
}

String GPUSortingConfig::get_validation_errors() const {
    String errors;

    if (target_sort_time_ms <= 0.1f) errors += "Target sort time must be > 0.1ms\n";
    if (max_sort_elements <= 1000) errors += "Max sort elements must be > 1000\n";
    if (max_sort_elements > 500000000) {
        errors += "Max sort elements must be <= 500,000,000 (prevents 64-bit key buffer size overflow)\n";
    }
    {
        // NOTE: unlike validate(), this runs UNCONDITIONALLY — it must produce a
        // message for exactly the malformed input it exists to report, so it can
        // never assume the knob ranges below have already been checked.
        // sort_path_max_buffer_bytes() is total for any input and returns
        // SORT_PATH_SIZE_UNSUPPORTED for a radix_bits it cannot size (formerly this
        // shifted by radix_bits here, which is UB for radix_bits >= 64).
        const uint64_t sort_buffer_bytes = GPUSortingConstants::sort_path_max_buffer_bytes(
                uint64_t(max_sort_elements), radix_bits, workgroup_size, key_bits);
        if (sort_buffer_bytes == GPUSortingConstants::SORT_PATH_SIZE_UNSUPPORTED) {
            // radix_bits is outside the supported set, so there is no meaningful
            // byte count to report; the dedicated radix_bits error below names the
            // actual problem. Emitting the sentinel as a size would be a lie.
        } else if (sort_buffer_bytes > uint64_t(UINT32_MAX)) {
            errors += vformat(
                    "Sort path allocation overflows the RenderingDevice buffer size type: "
                    "max_sort_elements=%d with radix_bits=%d, workgroup_size=%d, key_bits=%d needs a "
                    "%s-byte buffer (limit %s). Lower max_sort_elements, raise workgroup_size, or "
                    "lower radix_bits.\n",
                    max_sort_elements, radix_bits, workgroup_size, key_bits,
                    String::num_uint64(sort_buffer_bytes), String::num_uint64(uint64_t(UINT32_MAX)));
        }
    }
    if (max_overlap_records < 100000) {
        errors += "Max overlap records must be >= 100,000 (too low may cause render cutoff)\n";
    }
    if (max_overlap_records > 200000000) {
        errors += "Max overlap records must be <= 200,000,000 (exceeds practical VRAM limits)\n";
    }
    if (max_raster_splats_per_tile < 256) {
        errors += "Max raster splats per tile must be >= 256\n";
    }
    if (max_raster_splats_per_tile > 65536) {
        errors += "Max raster splats per tile must be <= 65,536\n";
    }
    if (radix_bits != 4 && radix_bits != 8) errors += "Radix bits must be 4 or 8\n";
    if (workgroup_size != 64 && workgroup_size != 128 && workgroup_size != 256 && workgroup_size != 512) {
        errors += "Workgroup size must be 64, 128, 256, or 512\n";
    }
    if (key_bits != 32 && key_bits != 64) {
        errors += "Key bits must be 32 or 64\n";
    }
    if (tile_bits + depth_bits == 0) {
        errors += "Tile/depth bit split must allocate at least one bit\n";
    } else if (tile_bits + depth_bits > key_bits) {
        errors += "Tile/depth bit split must fit within key_bits\n";
    }
    if (performance_log_interval <= 0) errors += "Performance log interval must be > 0\n";
    if (subgroup_prefix_mode > SUBGROUP_PREFIX_FORCE_OFF) {
        errors += "Subgroup prefix mode must be 0 (auto) or 1 (force_off)\n";
    }

    return errors;
}

String GPUSortingConfig::get_portability_warnings() const {
    // #634: diagnostics for configs that PASS validate() but are non-portable, so
    // they must NOT change validate()/reset behavior (that would silently reset the
    // config and change sort selection). These are surfaced as non-fatal warnings at
    // the config-load sites (initialize_gpu_sorting_config + the runtime reload),
    // which only ever look at get_validation_errors() when validate() FAILS — leaving
    // the valid-but-non-portable case invisible without this separate surface.
    String warnings;

    // radix_bits and workgroup_size are each individually valid, but the RadixSort
    // scatter kernel's shared-memory footprint is a function of their PRODUCT. (8, 512)
    // needs 18432 bytes > the 16384-byte (16 KB) minimum Vulkan 1.1 guarantees, so the
    // configured footprint does not fit devices at that floor. RadixSort's probe
    // and initialization then fall back to workgroup_size 256 while retaining
    // radix/key precision; smaller groups cost more prefix work. An unsupported
    // radix_bits returns the fail-closed sentinel: that is a hard validation error
    // (reported by get_validation_errors + reset to defaults), not a portability issue,
    // so it produces no warning here.
    const uint32_t scatter_shared_bytes =
            GPUSortingConstants::radix_scatter_shared_memory_bytes(radix_bits, workgroup_size);
    if (scatter_shared_bytes != GPUSortingConstants::RADIX_SCATTER_SHARED_MEMORY_UNSUPPORTED &&
            scatter_shared_bytes > GPUSortingConstants::VULKAN_MIN_COMPUTE_SHARED_MEMORY_BYTES) {
        warnings += vformat(
                "radix_bits=%d x workgroup_size=%d needs %d bytes of compute shared memory, "
                "exceeding the %d-byte (16 KB) minimum guaranteed by Vulkan 1.1 (common Intel/AMD "
                "limit). On such devices RadixSort falls back to workgroup_size 256, "
                "which can increase sort time. Radix width and key precision are retained.\n",
                radix_bits, workgroup_size, scatter_shared_bytes,
                GPUSortingConstants::VULKAN_MIN_COMPUTE_SHARED_MEMORY_BYTES);
    }

    return warnings;
}

void GPUSortingConfig::log_performance_data(uint32_t element_count, float sort_time_ms, const String &algorithm) const {
    if (!enable_performance_logging) {
        return;
    }

    static uint32_t log_counter = 0;
    log_counter++;

    if (log_counter % performance_log_interval == 0) {
        float throughput_msps = element_count / sort_time_ms / 1000.0f;
        bool meets_target = sort_time_ms <= target_sort_time_ms;
        String status = meets_target ? "✓" : "⚠";

        GS_LOG_GPU_SORT_INFO(vformat("[GPU Sort Performance] %s %s: %d elements, %.2f ms, %.1f M splats/s (target: %.1f ms)",
                status, algorithm, element_count, sort_time_ms, throughput_msps, target_sort_time_ms));

    if (enable_bandwidth_monitoring) {
        const float key_bytes = float(key_bits) / 8.0f;
        const float value_bytes = float(sizeof(uint32_t));
        float data_size_mb = (element_count * (key_bytes + value_bytes) * 2.0f) / (1024.0f * 1024.0f);
        float bandwidth_gbps = data_size_mb / sort_time_ms;
        GS_LOG_GPU_SORT_INFO(vformat("[GPU Sort Performance] Bandwidth: %.1f GB/s (%.1f MB transferred, key_bits=%d)",
                bandwidth_gbps, data_size_mb, key_bits));
    }
    if (profiling_preserve_gpu_timestamps) {
        GS_LOG_GPU_SORT_INFO("[GPU Sorting Config] Profiling mode: prefix readback skipped to preserve GPU timestamps (overlap count estimated)");
    }
}
}

void GPUSortingConfig::print_config_summary() const {
    GS_LOG_GPU_SORT_INFO("[GPU Sorting Config] ========== Configuration Summary ==========");
    GS_LOG_GPU_SORT_INFO(vformat("[GPU Sorting Config] Active Preset: %s", get_current_preset_name()));
    GS_LOG_GPU_SORT_INFO(vformat("[GPU Sorting Config] Performance Target: %.1f ms per sort (instance/depth max %d elements)",
            target_sort_time_ms, max_sort_elements));
    // VRAM at the cap for the overlap sort: primary keys and values, radix temp and radix histograms.
    const uint64_t overlap_bytes = GPUSortingConstants::overlap_sort_total_bytes(max_overlap_records, radix_bits, workgroup_size, key_bits);
    const float overlap_vram_mb = float(overlap_bytes) / (1024.0f * 1024.0f);
    const float bytes_per_record = max_overlap_records > 0 ? float(overlap_bytes) / float(max_overlap_records) : 0.0f;
    GS_LOG_GPU_SORT_INFO(vformat("[GPU Sorting Config] Overlap Budget: %d records (~%.0f MB VRAM at the cap, %.1f B/record incl. radix temp and histograms; allocated on demand)",
            max_overlap_records, overlap_vram_mb, bytes_per_record));
    GS_LOG_GPU_SORT_INFO(vformat("[GPU Sorting Config] Raster Tile Cap: %d splats/tile", max_raster_splats_per_tile));
    GS_LOG_GPU_SORT_INFO(vformat("[GPU Sorting Config] Radix Configuration: %d-bit radix, workgroup size %d",
            radix_bits, workgroup_size));
    GS_LOG_GPU_SORT_INFO(vformat("[GPU Sorting Config] Key Layout: key_bits=%d, tile_bits=%d, depth_bits=%d, tie_breaker=%s",
            key_bits, tile_bits, depth_bits, enable_tie_breaker ? "enabled" : "disabled"));
    GS_LOG_GPU_SORT_INFO(vformat("[GPU Sorting Config] Performance Logging: %s (interval: %d frames, bandwidth: %s)",
            enable_performance_logging ? "enabled" : "disabled",
            performance_log_interval,
            enable_bandwidth_monitoring ? "on" : "off"));
    if (debug_validate_prefix) {
        GS_LOG_GPU_SORT_INFO("[GPU Sorting Config] Debug: prefix validation is ENABLED (will stall for buffer readback)");
    }
    if (enable_prefix_readback) {
        GS_LOG_GPU_SORT_INFO("[GPU Sorting Config] Prefix readback enabled (debug/validation mode; causes GPU stall)");
    } else {
        GS_LOG_GPU_SORT_INFO("[GPU Sorting Config] GPU-driven indirect dispatch enabled (no CPU readback stall)");
    }
    if (enable_compute_raster) {
        GS_LOG_GPU_SORT_INFO("[GPU Sorting Config] Compute rasterizer enabled (experimental)");
    }
    GS_LOG_GPU_SORT_INFO(vformat("[GPU Sorting Config] Strict global sort: %s | sorted-output validation: %s | stage timestamps: %s | subgroup prefix mode: %d",
            strict_global_sort ? "enabled" : "disabled",
            validate_sorted_output ? "enabled" : "disabled",
            enable_stage_timestamps ? "enabled" : "disabled",
            int(subgroup_prefix_mode)));
    GS_LOG_GPU_SORT_INFO("[GPU Sorting Config] ================================================");
}

// ============================================================================
// GPU Performance Tier Presets
// ============================================================================

GPUSortingConfig GPUSortingConfig::preset_low() {
    GPUSortingConfig config;

    // Performance targets - conservative for integrated/low-end GPUs
    config.target_sort_time_ms = 4.0f;       // Relaxed timing target
    config.max_sort_elements = 1000000;      // 1M splats max
    config.max_overlap_records = 10000000;   // 10M overlap records (~120 MB VRAM)
    config.max_raster_splats_per_tile = 4096;

    // Radix parameters - smaller workgroups for better occupancy
    config.radix_bits = GPUSortingConstants::DEFAULT_RADIX_BITS; // 4-bit radix (DEFAULT_RADIX_BITS); 8-bit measured slower for our workload
    config.workgroup_size = 128;             // Smaller workgroups for limited compute units

    // Key layout - 64-bit keys. The 32-bit quantized depth key is the ONLY way a
    // user could SILENTLY select the flickering/banding path: 32-bit keys give just
    // 16 depth bits, which band and flicker on real-scan content (see project memory
    // "64-bit sort keys are the only shippable config"). preset_low must therefore
    // keep full-precision 64-bit keys; the modest extra VRAM (8-byte vs 4-byte keys)
    // is acceptable on low-end GPUs versus shipping visibly wrong images. 32-bit keys
    // remain reachable only via an EXPLICIT gpu_preset="custom" + key_bits=32 opt-in,
    // never as a default or preset side effect.
    config.key_bits = 64;                    // 64-bit keys: full depth precision, no banding
    config.tile_bits = 32;                   // 32 bits for tile_id
    config.depth_bits = 32;                  // 32 bits for depth
    config.enable_tie_breaker = false;       // Disable to save bits
    // Performance monitoring - minimal overhead
    config.enable_performance_logging = false;
    config.performance_log_interval = 200;
    config.enable_bandwidth_monitoring = false;
    config.debug_validate_prefix = false;
    config.enable_prefix_readback = false;
    config.profiling_preserve_gpu_timestamps = false;
    config.enable_compute_raster = false;
    config.strict_global_sort = true;
    config.validate_sorted_output = false;
    config.enable_stage_timestamps = true;
    config.subgroup_prefix_mode = SUBGROUP_PREFIX_AUTO;

    return config;
}

GPUSortingConfig GPUSortingConfig::preset_medium() {
    GPUSortingConfig config;

    // Performance targets - balanced
    config.target_sort_time_ms = 2.5f;       // Reasonable timing target
    config.max_sort_elements = 5000000;      // 5M splats max
    config.max_overlap_records = 30000000;   // 30M overlap records (~360 MB VRAM)
    config.max_raster_splats_per_tile = 8192;

    // Radix parameters - standard configuration
    config.radix_bits = GPUSortingConstants::DEFAULT_RADIX_BITS; // 4-bit radix (DEFAULT_RADIX_BITS); 8-bit measured slower for our workload
    config.workgroup_size = GPUSortingConstants::DEFAULT_RADIX_WORKGROUP_SIZE; // Standard workgroup size

    // Key layout - 64-bit for precision
    config.key_bits = 64;
    config.tile_bits = 32;                   // 32 bits for tile_id
    config.depth_bits = 32;                  // 32 bits for depth
    config.enable_tie_breaker = false;       // Usually not needed
    // Performance monitoring - basic
    config.enable_performance_logging = false;
    config.performance_log_interval = 100;
    config.enable_bandwidth_monitoring = true;
    config.debug_validate_prefix = false;
    config.enable_prefix_readback = false;
    config.profiling_preserve_gpu_timestamps = false;
    config.enable_compute_raster = false;
    config.strict_global_sort = true;
    config.validate_sorted_output = false;
    config.enable_stage_timestamps = true;
    config.subgroup_prefix_mode = SUBGROUP_PREFIX_AUTO;

    return config;
}

GPUSortingConfig GPUSortingConfig::preset_high() {
    GPUSortingConfig config;

    // Performance targets - aggressive
    config.target_sort_time_ms = 2.0f;       // Tight timing target
    config.max_sort_elements = 30000000;     // 30M splats max
    config.max_overlap_records = 100000000;  // 100M overlap records (~1.2 GB VRAM)
    // #1461: 24576 (was 16384 since #1444, 12288 before); raised with owner approval. At 16384 the
    // densest shared_layers_t0 tile held 18,311 records (19,046 on the migration arm). The rasterizer
    // walks a tile in SPLATS_PER_TILE batches, so the cap bounds raster time for the densest tile, not
    // shared memory. It stays >= the largest legal HLOD node (gs_hlod::kMaxNodeSplats = 16384).
    config.max_raster_splats_per_tile = 24576;

    // Radix parameters - optimized for throughput
    config.radix_bits = GPUSortingConstants::DEFAULT_RADIX_BITS; // 4-bit radix (DEFAULT_RADIX_BITS); 8-bit measured slower (larger histograms, lower occupancy)
    config.workgroup_size = GPUSortingConstants::DEFAULT_RADIX_WORKGROUP_SIZE; // Standard workgroup size

    // Key layout - full precision
    config.key_bits = 64;
    config.tile_bits = 32;                   // 32 bits for tile_id
    config.depth_bits = 32;                  // 32 bits for depth
    config.enable_tie_breaker = false;       // Disable unless depth collisions are an issue
    // Performance monitoring - enabled for optimization
    config.enable_performance_logging = false;
    config.performance_log_interval = 100;
    config.enable_bandwidth_monitoring = true;
    config.debug_validate_prefix = false;
    config.enable_prefix_readback = false;
    config.profiling_preserve_gpu_timestamps = false;
    config.enable_compute_raster = false;    // Enable when stable
    config.strict_global_sort = true;
    config.validate_sorted_output = false;
    config.enable_stage_timestamps = true;
    config.subgroup_prefix_mode = SUBGROUP_PREFIX_AUTO;

    return config;
}

GPUSortingConfig GPUSortingConfig::preset_ultra() {
    GPUSortingConfig config;

    // Performance targets - maximum capacity
    config.target_sort_time_ms = 1.5f;       // Aggressive timing target
    config.max_sort_elements = 50000000;     // 50M splats max
    config.max_overlap_records = 150000000;  // 150M overlap records (~1.8 GB VRAM)
    // #1461: 24576 (was 16384), raised only so that the preset order stays monotonic with "high".
    config.max_raster_splats_per_tile = 24576;

    // Radix parameters - maximum throughput
    config.radix_bits = GPUSortingConstants::DEFAULT_RADIX_BITS; // 4-bit radix (DEFAULT_RADIX_BITS); 8-bit measured slower for our workload
    config.workgroup_size = GPUSortingConstants::DEFAULT_RADIX_WORKGROUP_SIZE; // Reduced to device-supported size at RadixSort init

    // Key layout - maximum precision with tie-breaker
    config.key_bits = 64;
    config.tile_bits = 32;                   // 32 bits for tile_id
    config.depth_bits = 32;                  // 32 bits for depth
    config.enable_tie_breaker = true;        // Enable for maximum sort stability
    // Performance monitoring - full diagnostics available
    config.enable_performance_logging = false;  // User can enable
    config.performance_log_interval = 50;
    config.enable_bandwidth_monitoring = true;
    config.debug_validate_prefix = false;
    config.enable_prefix_readback = false;
    config.profiling_preserve_gpu_timestamps = false;
    config.enable_compute_raster = false;       // Enable when stable
    config.strict_global_sort = true;
    config.validate_sorted_output = false;
    config.enable_stage_timestamps = true;
    config.subgroup_prefix_mode = SUBGROUP_PREFIX_AUTO;

    return config;
}

bool GPUSortingConfig::apply_preset(const String &p_preset_name) {
    String preset_lower = p_preset_name.to_lower().strip_edges();

    GPUSortingConfig new_config;
    bool recognized = false;

    if (preset_lower == "low" || preset_lower == "performance") {
        new_config = preset_low();
        recognized = true;
    } else if (preset_lower == "medium" || preset_lower == "balanced") {
        new_config = preset_medium();
        recognized = true;
    } else if (preset_lower == "high" || preset_lower == "quality") {
        new_config = preset_high();
        recognized = true;
    } else if (preset_lower == "ultra" || preset_lower == "maximum") {
        new_config = preset_ultra();
        recognized = true;
    }

    if (recognized) {
        // Apply all settings from preset
        target_sort_time_ms = new_config.target_sort_time_ms;
        max_sort_elements = new_config.max_sort_elements;
        max_overlap_records = new_config.max_overlap_records;
        max_raster_splats_per_tile = new_config.max_raster_splats_per_tile;
        radix_bits = new_config.radix_bits;
        workgroup_size = new_config.workgroup_size;
        key_bits = new_config.key_bits;
        tile_bits = new_config.tile_bits;
        depth_bits = new_config.depth_bits;
        enable_tie_breaker = new_config.enable_tie_breaker;
        enable_performance_logging = new_config.enable_performance_logging;
        performance_log_interval = new_config.performance_log_interval;
        enable_bandwidth_monitoring = new_config.enable_bandwidth_monitoring;
        debug_validate_prefix = new_config.debug_validate_prefix;
        enable_prefix_readback = new_config.enable_prefix_readback;
        profiling_preserve_gpu_timestamps = new_config.profiling_preserve_gpu_timestamps;
        enable_compute_raster = new_config.enable_compute_raster;
        strict_global_sort = new_config.strict_global_sort;
        validate_sorted_output = new_config.validate_sorted_output;
        enable_stage_timestamps = new_config.enable_stage_timestamps;
        subgroup_prefix_mode = new_config.subgroup_prefix_mode;
        // Scratch-buffer reclaim knobs are part of the preset's complete state too;
        // copy them so switching presets on a reused config cannot leave a stale custom
        // value enabled. No preset customizes them (all keep the struct defaults — ON per
        // GS-PERF-S2), so this establishes the default-ON baseline a project override
        // builds on in either direction.
        bounded_buffer_shrink_enabled = new_config.bounded_buffer_shrink_enabled;
        adaptive_overlap_budget_enabled = new_config.adaptive_overlap_budget_enabled;
        max_overlap_records_adaptive_min = new_config.max_overlap_records_adaptive_min;

        GS_LOG_GPU_SORT_INFO(vformat("[GPU Sorting Config] Applied '%s' preset (max %d elements, %d-bit keys, workgroup %d)",
                preset_lower, max_sort_elements, key_bits, workgroup_size));
        return true;
    }

    GS_LOG_GPU_SORT_ERROR(vformat("[GPU Sorting Config] Unknown preset '%s'. Valid presets: low, medium, high, ultra", p_preset_name));
    return false;
}

String GPUSortingConfig::get_current_preset_name() const {
    // Check against known presets
    GPUSortingConfig low = preset_low();
    GPUSortingConfig medium = preset_medium();
    GPUSortingConfig high = preset_high();
    GPUSortingConfig ultra = preset_ultra();

    // Compare key parameters to identify preset
    auto matches = [this](const GPUSortingConfig &p_preset) -> bool {
        return max_sort_elements == p_preset.max_sort_elements &&
               key_bits == p_preset.key_bits &&
               workgroup_size == p_preset.workgroup_size &&
               tile_bits == p_preset.tile_bits &&
               depth_bits == p_preset.depth_bits;
    };

    if (matches(low)) {
        return "low";
    } else if (matches(medium)) {
        return "medium";
    } else if (matches(high)) {
        return "high";
    } else if (matches(ultra)) {
        return "ultra";
    }

    return "custom";
}

void initialize_gpu_sorting_config() {
	ProjectSettings *ps = ProjectSettings::get_singleton();

	// Register settings with GLOBAL_DEF so they can be read from project.godot
	GLOBAL_DEF_BASIC(PropertyInfo(Variant::STRING, GPUSortingConfig::GPU_PRESET_PATH,
			PROPERTY_HINT_ENUM, "custom,low,medium,high,ultra"), "high");
	gs::sorting_settings::register_canonical_target_sort_time_setting(ps, 2.0f);
	GLOBAL_DEF(GPUSortingConfig::MAX_ELEMENTS_PATH, 50000000);
    // max_overlap_records uses 0 as an "auto" sentinel: 0 inherits the active
    // gpu_preset's overlap budget; any positive value is an explicit project
    // override that wins even under a named preset (see load_from_project_settings).
    GLOBAL_DEF(GPUSortingConfig::MAX_OVERLAP_RECORDS_PATH, 0);
    // Default ON (GS-PERF-S2). Registered from the struct default (like the neighboring
    // GLOBAL_DEFs) so the header is the single source of truth: GLOBAL_DEF registers the
    // setting, and get_setting(PATH, fallback) then returns THIS registered default for
    // any project that does not explicitly override it — the member fallback in the
    // loaders never wins once the setting is registered, so this literal is what governs
    // the shipped default. Overridable to false from project.godot in both directions.
    GLOBAL_DEF(GPUSortingConfig::BOUNDED_BUFFER_SHRINK_PATH, g_gpu_sorting_config.bounded_buffer_shrink_enabled);
    GLOBAL_DEF(GPUSortingConfig::ADAPTIVE_OVERLAP_BUDGET_PATH, g_gpu_sorting_config.adaptive_overlap_budget_enabled);
    GLOBAL_DEF(GPUSortingConfig::MAX_OVERLAP_RECORDS_ADAPTIVE_MIN_PATH, 100000);
    // 0 = "auto": the active gpu_preset's per-tile raster cap (65536 under "custom"); any
    // positive value is an explicit override that wins under a named preset too (#1137).
    GLOBAL_DEF(GPUSortingConfig::MAX_RASTER_SPLATS_PER_TILE_PATH, 0);
    GLOBAL_DEF(GPUSortingConfig::RADIX_BITS_PATH, GPUSortingConstants::DEFAULT_RADIX_BITS);
    GLOBAL_DEF(GPUSortingConfig::WORKGROUP_SIZE_PATH, GPUSortingConstants::DEFAULT_RADIX_WORKGROUP_SIZE);
    GLOBAL_DEF(GPUSortingConfig::KEY_BITS_PATH, GPUSortingConstants::DEFAULT_KEY_BITS);
    GLOBAL_DEF(GPUSortingConfig::TILE_BITS_PATH, GPUSortingConstants::DEFAULT_TILE_BITS);
    GLOBAL_DEF(GPUSortingConfig::DEPTH_BITS_PATH, GPUSortingConstants::DEFAULT_DEPTH_BITS);
    GLOBAL_DEF(GPUSortingConfig::ENABLE_TIE_BREAKER_PATH, false);
    GLOBAL_DEF(GPUSortingConfig::PERFORMANCE_LOGGING_PATH, g_gpu_sorting_config.enable_performance_logging);
    GLOBAL_DEF(GPUSortingConfig::LOG_INTERVAL_PATH, g_gpu_sorting_config.performance_log_interval);
    GLOBAL_DEF(GPUSortingConfig::BANDWIDTH_MONITORING_PATH, g_gpu_sorting_config.enable_bandwidth_monitoring);
    GLOBAL_DEF(GPUSortingConfig::ENABLE_COMPUTE_RASTER_PATH, g_gpu_sorting_config.enable_compute_raster);
    GLOBAL_DEF(GPUSortingConfig::STRICT_GLOBAL_SORT_PATH, g_gpu_sorting_config.strict_global_sort);
    // sorting/validate_sorted_output is a debug validation lever (monotonicity check
    // that forces a sync stall), not a general runtime control; it is labeled debug
    // in the manifest. NOTE: ProjectSettings does NOT honor PROPERTY_USAGE_NO_EDITOR
    // -- _get_property_list() overwrites the usage flags -- so it stays editor-visible;
    // set_as_internal() would be required to truly hide it (tracked in #491). See #173.
    GLOBAL_DEF(GPUSortingConfig::VALIDATE_SORTED_OUTPUT_PATH, g_gpu_sorting_config.validate_sorted_output);
    // gpu_sorting/enable_stage_timestamps is a per-stage GPU-timestamp profiling lever,
    // not a rendering control; labeled diagnostic in the manifest, editor-visible (see
    // the NO_EDITOR note above / #491). See #173.
    GLOBAL_DEF(GPUSortingConfig::ENABLE_STAGE_TIMESTAMPS_PATH, g_gpu_sorting_config.enable_stage_timestamps);
    GLOBAL_DEF(PropertyInfo(Variant::INT, GPUSortingConfig::SUBGROUP_PREFIX_MODE_PATH,
            PROPERTY_HINT_ENUM, "Auto,Force Off"), int(g_gpu_sorting_config.subgroup_prefix_mode));
#ifdef DEBUG_ENABLED
    // Debug-only prefix readback/validation and timestamp-preservation levers (each
    // forces a synchronous GPU stall), registered in DEBUG builds only and labeled
    // debug/diagnostic in the manifest. They remain editor-visible in dev builds
    // (ProjectSettings does not honor NO_EDITOR; see #491). See #173.
    GLOBAL_DEF(GPUSortingConfig::ENABLE_PREFIX_READBACK_PATH, g_gpu_sorting_config.enable_prefix_readback);
    GLOBAL_DEF(GPUSortingConfig::DEBUG_VALIDATE_PREFIX_PATH, g_gpu_sorting_config.debug_validate_prefix);
    GLOBAL_DEF(GPUSortingConfig::PROFILING_PRESERVE_TIMESTAMPS_PATH, g_gpu_sorting_config.profiling_preserve_gpu_timestamps);
#endif
    
    g_gpu_sorting_config.load_from_project_settings();

    if (!g_gpu_sorting_config.validate()) {
        GS_LOG_GPU_SORT_ERROR("[GPU Sorting Config] Invalid configuration detected:");
        GS_LOG_GPU_SORT_ERROR(g_gpu_sorting_config.get_validation_errors());
        GS_LOG_GPU_SORT_INFO("[GPU Sorting Config] Resetting to defaults...");
        g_gpu_sorting_config.reset_to_defaults();
        g_gpu_sorting_config.save_to_project_settings();
    } else {
        // #634: the config is valid but may be non-portable (e.g. radix_bits=8 x
        // workgroup_size=512 needs 18 KB scatter shared memory). Surface it as a
        // non-fatal warning here — get_validation_errors() above is only consulted on
        // the failure path, so this is the reachable point for a valid-but-non-portable
        // config. The runtime sorter probe already degrades gracefully.
        const String portability_warnings = g_gpu_sorting_config.get_portability_warnings();
        if (!portability_warnings.is_empty()) {
            GS_LOG_GPU_SORT_WARN(portability_warnings);
        }
    }
    SortingStrategyConfig::initialize_from_project_settings();
}

void log_sorting_performance(uint32_t element_count, float sort_time_ms, const String &algorithm) {
    g_gpu_sorting_config.log_performance_data(element_count, sort_time_ms, algorithm);
}
