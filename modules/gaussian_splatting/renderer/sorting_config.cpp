#include "sorting_config.h"

#include "../core/gs_project_settings.h"
#include "../core/module_string_names.h"
#include "sorting_settings_utils.h"
#include "core/config/project_settings.h"
#include "core/math/math_funcs.h"
#include "core/object/callable_method_pointer.h"
#include "core/object/message_queue.h"
#include "core/os/mutex.h"
#include "core/os/thread.h"
#include "core/variant/variant.h"

namespace {
// Project settings helpers provided by gs_project_settings.h (gs::settings namespace).
static uint32_t _get_uint_setting(ProjectSettings *ps, const StringName &name, uint32_t fallback) {
    return gs::settings::get_uint(ps, name, fallback);
}

static float _get_float_setting(ProjectSettings *ps, const StringName &name, float fallback) {
    return gs::settings::get_float(ps, name, fallback);
}

static bool _get_bool_setting(ProjectSettings *ps, const StringName &name, bool fallback) {
    return gs::settings::get_bool(ps, name, fallback);
}

static int _get_int_setting(ProjectSettings *ps, const StringName &name, int fallback) {
    return static_cast<int>(gs::settings::get_uint(ps, name, static_cast<uint32_t>(fallback)));
}
} // namespace

namespace {
// Only the value and the identity of its ProjectSettings are protected here.
// Never call ProjectSettings, connect signals or wait for the renderer under this lock.
static Mutex g_sort_config_mutex;
static SortingStrategyConfig g_cached_sort_config;
static ObjectID g_sort_settings_owner;

static SortingStrategyConfig _read_sort_config(ProjectSettings *ps) {
    SortingStrategyConfig config;
    config.bitonic_max_elements = _get_uint_setting(ps, "rendering/gaussian_splatting/sorting/bitonic_max_elements", config.bitonic_max_elements);
    config.radix_max_elements = _get_uint_setting(ps, "rendering/gaussian_splatting/sorting/radix_max_elements", config.radix_max_elements);
    config.history_size = _get_uint_setting(ps, "rendering/gaussian_splatting/sorting/history_size", config.history_size);
    config.log_interval_frames = _get_uint_setting(ps, "rendering/gaussian_splatting/sorting/log_interval_frames", config.log_interval_frames);
    config.target_sort_time_ms = gs::sorting_settings::get_target_sort_time_ms(ps, config.target_sort_time_ms);
    config.log_metrics = _get_bool_setting(ps, "rendering/gaussian_splatting/sorting/log_metrics", config.log_metrics);
    config.force_algorithm = static_cast<SortingStrategyConfig::ForcedAlgorithm>(_get_int_setting(ps,
            "rendering/gaussian_splatting/sorting/force_algorithm",
            static_cast<int>(config.force_algorithm)));
    config.force_cpu_sort = _get_bool_setting(ps, "rendering/gaussian_splatting/sorting/force_cpu_sort", config.force_cpu_sort);

    config.sanitize();
    return config;
}

static void _on_sort_settings_changed() {
    // The engine delivers settings_changed on the main thread. A manual emit
    // elsewhere must not run the unlocked setting metadata lookups there.
    if (!Thread::is_main_thread()) {
        // call_deferred() could enqueue on the same worker's thread-local queue.
        CallQueue *queue = MessageQueue::get_main_singleton();
        ERR_FAIL_NULL_MSG(queue, "Cannot publish sorting settings without a main-thread queue.");
        const Error err = queue->push_callable(callable_mp_static(&_on_sort_settings_changed));
        ERR_FAIL_COND_MSG(err != OK, "Could not queue sorting settings on the main thread.");
        return;
    }
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps || !gs::get_module_string_names()) {
        return; // A deferred notification can outlive module shutdown.
    }
    const SortingStrategyConfig config = _read_sort_config(ps);
    const ObjectID owner = ps->get_instance_id();
    MutexLock lock(g_sort_config_mutex);
    g_cached_sort_config = config;
    g_sort_settings_owner = owner;
}
} // namespace

void SortingStrategyConfig::initialize_from_project_settings() {
    ERR_FAIL_COND(!Thread::is_main_thread());
    ProjectSettings *ps = ProjectSettings::get_singleton();
    ERR_FAIL_NULL(ps);
    const Callable callback = callable_mp_static(&_on_sort_settings_changed);
    if (!ps->is_connected("settings_changed", callback)) {
        const Error err = ps->connect("settings_changed", callback);
        ERR_FAIL_COND(err != OK);
    }
    _on_sort_settings_changed();
}

void SortingStrategyConfig::sanitize() {
    if (bitonic_max_elements == 0) {
        bitonic_max_elements = 1;
    }

    if (radix_max_elements < bitonic_max_elements) {
        radix_max_elements = bitonic_max_elements;
    }

    if (history_size == 0) {
        history_size = 120;
    }

    if (log_interval_frames == 0) {
        log_interval_frames = 60;
    }

    if (target_sort_time_ms < 0.0f) {
        target_sort_time_ms = 0.0f;
    }

    const int force_algorithm_value = static_cast<int>(force_algorithm);
    if (force_algorithm_value < static_cast<int>(ForcedAlgorithm::AUTO) ||
            force_algorithm_value > static_cast<int>(ForcedAlgorithm::ONESWEEP)) {
        force_algorithm = ForcedAlgorithm::AUTO;
    }
}

String SortingStrategyConfig::describe_thresholds() const {
    return vformat("bitonic≤%d | radix≤%d",
            bitonic_max_elements,
            radix_max_elements);
}

bool SortingStrategyConfig::is_algorithm_forced() const {
    return force_algorithm != ForcedAlgorithm::AUTO;
}

String SortingStrategyConfig::get_forced_algorithm_name() const {
    switch (force_algorithm) {
        case ForcedAlgorithm::AUTO:
            return "auto";
        case ForcedAlgorithm::RADIX:
            return "radix";
        case ForcedAlgorithm::BITONIC:
            return "bitonic";
        case ForcedAlgorithm::ONESWEEP:
            return "onesweep";
    }
    return "auto";
}

SortingStrategyConfig SortingStrategyConfig::load_from_project_settings() {
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (!ps || !gs::get_module_string_names()) {
        return SortingStrategyConfig();
    }
    const ObjectID owner = ps->get_instance_id();
    {
        MutexLock lock(g_sort_config_mutex);
        if (g_sort_settings_owner == owner) {
            return g_cached_sort_config;
        }
    }
    // Early callers can precede configuration registration. Don't cache
    // defaults or consult ProjectSettings metadata from another thread.
    return Thread::is_main_thread() ? _read_sort_config(ps) : SortingStrategyConfig();
}
