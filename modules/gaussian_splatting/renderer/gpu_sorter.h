#ifndef GPU_SORTER_H
#define GPU_SORTER_H

// =============================================================================
// GPU Sorting Algorithms
// =============================================================================
// Three sorting backends are provided.  Each targets a different sweet-spot on
// the latency/throughput/capability curve:
//
// 1. BitonicSort - O(n log^2 n) parallel comparison sort.
//    - Simple, reliable, no auxiliary memory beyond the input buffers.
//    - Best for small datasets (< ~64 K elements) where launch overhead
//      dominates and the extra passes are negligible.
//    - Does NOT support indirect dispatch (element count must be known on CPU).
//
// 2. RadixSort - O(n) linear-time 4/8-bit radix sort.  ** RECOMMENDED DEFAULT **
//    - Supports indirect dispatch (GPU-driven element count).
//    - Supports 64-bit sort keys.
//    - Best general-purpose choice: high throughput, pipelined, indirect-capable.
//    - GPUSorterFactory::ALGORITHM_AUTO selects this for most workloads.
//
// 3. OneSweepSort - O(n) single-pass radix sort with chained decoupled look-back.
//    - Lowest theoretical constant factor for very large datasets (> 1 M).
//    - Does NOT support indirect dispatch (lacks GPU-driven element count path).
//    - More complex; requires chained-scan buffer and careful tuning.
//    - Prefer RadixSort unless benchmarks prove OneSweep is faster for the
//      target workload and indirect dispatch is not required.
//
// Use GPUSorterFactory to create instances.  ALGORITHM_AUTO will probe device
// capabilities and fall back through RadixSort -> BitonicSort as needed.
// =============================================================================

#include "core/object/ref_counted.h"
#include "core/variant/dictionary.h"
#include "core/templates/local_vector.h"
#include "servers/rendering/rendering_device.h"
#include "gpu_pass_timing.h"
#include "gpu_radix_block_sort.h"
#include "gpu_sorting_constants.h"
#include <atomic>
#include <chrono>
#include <functional>

// Forward declarations
class RenderingDevice;

struct SortKeyConfig {
    uint32_t key_bits = 64;     // Total bits in sort key (32 or 64)
    uint32_t tile_bits = 32;    // Bits reserved for tile_id
    uint32_t depth_bits = 32;   // Bits reserved for depth key
    bool enable_tie_breaker = false; // Reserve low bits for splat_id tie-break
    bool require_stable = false; // Force stable sorting (Radix only)

    static SortKeyConfig from_settings();
};

// Capability metadata for sorter algorithms - enables filtering without instantiation
struct SorterCapabilities {
    uint32_t required_workgroup_size = GPUSortingConstants::DEFAULT_WORKGROUP_SIZE;  // Minimum workgroup size required
    uint32_t max_supported_key_bits = 64;    // Maximum key bits supported
    bool supports_indirect = false;          // Can use GPU-driven element count
    bool supports_64bit_keys = false;        // Supports 64-bit sort keys
    bool requires_power_of_two = false;      // Requires power-of-two element count
};

// Sorting performance metrics
// NOTE: Timing values measure CPU-side command recording/submission time, NOT actual
// GPU execution time. Godot's RenderingDevice does not currently expose per-dispatch
// GPU timestamp queries. BitonicSort attempts to use capture_timestamp() for GPU timing
// when available, but OneSweep and RadixSort async paths report CPU recording time only.
// TODO: Replace with GPU timestamps when RenderingDevice exposes per-dispatch query API.
struct SortingMetrics {
    // CPU-side time to record/submit sort commands (not GPU execution time).
    // For BitonicSort, this may reflect actual GPU time when capture_timestamp() succeeds.
    float last_sort_time_ms = 0.0f;
    float avg_sort_time_ms = 0.0f;
    float peak_sort_time_ms = 0.0f;
    uint32_t total_sorts = 0;
    // Count of sorts that executed with the opt-in 32-bit sort-key path (degraded
    // 16-bit depth precision). 64-bit is the only shippable config; a non-zero
    // value here means the degraded path engaged at runtime. Unit-testable signal.
    uint32_t total_32bit_sorts = 0;
    uint32_t async_sorts = 0;
    float async_speedup = 1.0f;
    uint64_t total_elements_sorted = 0;
    float bandwidth_utilization = 0.0f; // Percentage of theoretical max
    uint32_t fallback_events = 0;
    String last_fallback_reason;
    Dictionary fallback_reason_counts;

    // Metadata for the most recently submitted sort. For GPU-driven indirect
    // sorts, last_element_count remains 0 unless the CPU path already had a
    // count; last_element_count_known makes that contract explicit.
    uint32_t last_element_count = 0;
    bool last_element_count_known = false;
    uint32_t last_key_bits = 0;
    uint32_t last_radix_bits = 0;
    uint32_t last_pass_count = 0;
    bool last_sort_indirect = false;
    bool last_sort_async = false;
    // RadixSort: the last sort ran the block path (gpu_radix_block_sort.h), whose digits last_radix_bits/last_pass_count report.
    bool last_sort_block_path = false;
    // RadixSort: the last sort ran the legacy kernels because the block path's scatter layout probe had not answered yet.
    bool last_sort_block_probe_pending = false;
};

enum class SortPreflightError : uint8_t {
    NONE = 0,
    INVALID_KEYS_BUFFER,
    INVALID_VALUES_BUFFER,
    INVALID_COUNT_BUFFER,
    INVALID_ELEMENT_COUNT,
    ELEMENT_COUNT_EXCEEDS_CAPACITY,
    UNSUPPORTED_KEY_FORMAT,
    RESOURCE_DEVICE_UNAVAILABLE,
    SUBMISSION_DEVICE_UNAVAILABLE,
};

struct SortPreflightResult {
    SortPreflightError code = SortPreflightError::NONE;
    Error error = OK;
    String message;

    bool is_ok() const { return code == SortPreflightError::NONE; }
};

// Helper for consistent metrics tracking.
class SortingMetricsCollector {
public:
    void record_sort(uint32_t element_count, float time_ms, bool used_gpu,
            uint32_t key_bits = 0, uint32_t radix_bits = 0, uint32_t pass_count = 0,
            bool indirect = false, bool sort_async = false, bool element_count_known = true);
    void record_async_sort(uint32_t element_count, float time_ms,
            uint32_t key_bits = 0, uint32_t radix_bits = 0, uint32_t pass_count = 0,
            bool indirect = false, bool element_count_known = true);
    void record_fallback(const String &reason);
    void set_last_sort_block_path(bool p_block) { metrics.last_sort_block_path = p_block; }
    void set_last_sort_block_probe_pending(bool p_pending) { metrics.last_sort_block_probe_pending = p_pending; }
    SortingMetrics get_metrics() const {
        SortingMetrics result = metrics;
        result.fallback_reason_counts = metrics.fallback_reason_counts.duplicate(true); // record_fallback() writes into ours (#1030).
        return result;
    }
    float last_sort_time_ms() const { return metrics.last_sort_time_ms; }
    uint32_t total_sorts() const { return metrics.total_sorts; }
    void set_bandwidth_utilization(float utilization) { metrics.bandwidth_utilization = utilization; }
    void set_async_speedup(float speedup) { metrics.async_speedup = speedup; }
    void reset() { metrics = SortingMetrics(); }

private:
    SortingMetrics metrics;
};

// GPU timestamp range covering a single sort dispatch. Populated by sorters
// that bracket their compute work in capture_timestamp() calls; consumers can
// resolve the duration via the same path used by other tile passes. Default
// instance is invalid (valid=false) and reads zero duration.
struct LastSortGpuTimestamp {
    RenderingDevice *device = nullptr;
    uint32_t start_index = 0;
    uint32_t end_index = 0;
    bool valid = false;
};

// Abstract interface for GPU sorting algorithms
class IGPUSorter : public RefCounted {
    GDCLASS(IGPUSorter, RefCounted);

protected:
    RenderingDevice *rd = nullptr;
    RenderingDevice *local_rd = nullptr;
    SortingMetricsCollector metrics_collector;
    std::atomic<bool> is_sorting{false};
    uint32_t max_elements = 0;

    // Frame serial used in GPU timestamp labels for the next sort dispatch.
    // Caller (tile renderer) sets this so the sort timestamps share a serial
    // with the surrounding pass timestamps and resolve to the same frame entry.
    uint64_t pending_frame_label_serial = 0;
    // GPU timestamp label prefix of this sorter's indirect sort. The tile renderer's overlap sorter
    // keeps "TileOverlapSort_"; the depth pre-sort sorter of GPUSortingPipeline uses "GSPreSort_"
    // (BV-04b), so the two sorts never land in the same timing slot.
    String timestamp_label_prefix = "TileOverlapSort_";
    GaussianSplatting::GpuPassTiming::Pass dispatch_timing_pass = GaussianSplatting::GpuPassTiming::PASS_OVERLAP_SORT;
    std::function<bool(RenderingDevice *, RenderingDevice::ComputeListID)> post_sort_recorder; // #1544, see set_post_sort_recorder

    // CPU-side timing utilities for measuring command recording/submission time.
    // WARNING: These measure wall-clock time on the CPU, NOT actual GPU execution time.
    // GPU sort dispatches run asynchronously on the GPU after submission; the real GPU
    // execution time can only be measured via GPU timestamp queries.
    // TODO: Replace with RenderingDevice GPU timestamps when per-dispatch queries are available.
    std::chrono::high_resolution_clock::time_point sort_start_time;

    void start_cpu_record_timing() {
        sort_start_time = std::chrono::high_resolution_clock::now();
    }

    float end_cpu_record_timing() {
        auto end = std::chrono::high_resolution_clock::now();
        auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end - sort_start_time);
        return duration.count() / 1000.0f; // Convert to milliseconds
    }

    static void _bind_methods() {}

public:
    virtual ~IGPUSorter() = default;

    // Core sorting interface
    virtual Error initialize(RenderingDevice *p_rd, uint32_t p_max_elements) = 0;
    virtual void shutdown() = 0;

    // Synchronous sorting
    virtual Error sort(RID keys_buffer, RID values_buffer, uint32_t count) = 0;
    // GPU-driven element count (reads count from IndirectDispatchLayout::element_count).
    // Count buffer layout: dispatch_xyz[3] (12 bytes) + element_count (4 bytes).
    virtual Error sort_indirect(RID keys_buffer, RID values_buffer, RID count_buffer) { return ERR_UNAVAILABLE; }
    // Async variant - returns timeline value without CPU blocking. Use for pipelined rendering.
    virtual uint64_t sort_indirect_async(RID keys_buffer, RID values_buffer, RID count_buffer) { return 0; }

    // Asynchronous sorting with compute queue
    virtual uint64_t sort_async(RID keys_buffer, RID values_buffer, uint32_t count) = 0;
    virtual bool is_ready() const = 0;
    virtual void wait_for_completion() = 0;

    // Set the frame serial used to label this sorter's next GPU-timestamp
    // capture. The tile renderer calls this immediately before invoking
    // sort_indirect_async so the begin/end labels match the surrounding pass
    // labels for the same frame and resolve into the same frame entry. Sorters
    // that do not emit GPU timestamps may ignore this.
    virtual void set_pending_frame_label_serial(uint64_t p_frame_serial) {
        pending_frame_label_serial = p_frame_serial;
    }
    void set_timestamp_label_prefix(const String &p_prefix) { timestamp_label_prefix = p_prefix; }
    void set_dispatch_timing_pass(GaussianSplatting::GpuPassTiming::Pass p_pass) { dispatch_timing_pass = p_pass; }
    const String &get_timestamp_label_prefix() const { return timestamp_label_prefix; }

    // #1544: work recorded into the indirect sort's own compute list after the last scatter pass, once
    // the sorted keys and values are in the caller's buffers, and before the sort's _End timestamp (so
    // its GPU time is part of the sort's). The tile renderer uses it for the total-order pass. Returns
    // whether it recorded anything. Only RadixSort's indirect path calls it; the caller checks that it
    // ran, so a sorter that ignores it is visible, not silent. Cleared by the caller after the sort.
    using PostSortRecorder = std::function<bool(RenderingDevice *, RenderingDevice::ComputeListID)>;
    void set_post_sort_recorder(PostSortRecorder p_recorder) { post_sort_recorder = std::move(p_recorder); }

    // Last completed sort dispatch's GPU-timestamp range. Default-invalid for
    // sorters that don't capture timestamps. Consumers may resolve the
    // duration directly via the rendering device the sort dispatched on.
    virtual LastSortGpuTimestamp get_last_sort_gpu_timestamp() const { return {}; }

    // Performance queries
    virtual float get_last_sort_time_ms() const { return metrics_collector.last_sort_time_ms(); }
    virtual SortingMetrics get_metrics() const { return metrics_collector.get_metrics(); }
    virtual void reset_metrics() { metrics_collector.reset(); }
    virtual void record_fallback_reason(const String &reason) { metrics_collector.record_fallback(reason); }

    // Algorithm-specific info
    virtual String get_algorithm_name() const = 0;
    // #1544 (A2b-1): whether this sorter's algorithm keeps equal keys in input order. The sort order
    // contract (sort_order_contract.h) reads this from the sorter that actually ran, so it refuses an
    // unstable sort instead of only preferring a stable one. Unknown means unstable: the default is false.
    virtual bool is_stable_sort() const { return false; }
    virtual uint32_t get_max_elements() const { return max_elements; }
    // Successful live owned buffer payload allocations only; input keys/values are borrowed.
    // false means unknown ownership/generation, never a zero-byte admission.
    virtual bool get_allocated_buffer_bytes(uint64_t &r_bytes) const { r_bytes = 0; return false; }
    virtual bool supports_non_power_of_two() const = 0;
    // DEPRECATED: prefer algorithm-specific benchmarks via get_metrics().
    // The returned float is a unitless relative indicator (lower = fewer passes):
    //   0.5 = O(n log^2 n) parallel (BitonicSort)
    //   1.0 = O(n) linear (RadixSort / OneSweepSort)
    // These values do NOT reflect real-world throughput.  Use SortingMetrics
    // (last_sort_time_ms, bandwidth_utilization) for actual performance data.
    virtual float get_theoretical_complexity() const = 0;

    // Capability queries - override in subclasses for algorithm-specific behavior
    virtual bool supports_indirect() const { return false; }
    virtual bool supports_true_async() const { return false; }

    // Key configuration (default no-op for algorithms that don't need it)
    virtual void set_key_config(const SortKeyConfig &p_cfg) {}
    virtual SortPreflightError get_last_preflight_error() const { return SortPreflightError::NONE; }
};

// Bitonic Sort implementation - Simple and reliable
class BitonicSort : public IGPUSorter {
    GDCLASS(BitonicSort, IGPUSorter);

private:
    struct BitonicParams {
        uint32_t stage = 0;
        uint32_t pass_in_stage = 0;
        uint32_t num_elements = 0;
        uint32_t block_size = 0;
    };

    // Shader resources
    RID bitonic_shader;
    RID bitonic_pipeline;
    RID uniform_set;
    RenderingDevice *uniform_owner = nullptr;
    uint64_t uniform_owner_generation = 0; // ISSUE-010: device instance ID at time of assignment
    RenderingDevice *pipeline_device = nullptr;
    RenderingDevice *resource_device = nullptr;
    uint64_t resource_device_generation = 0; // ISSUE-010: device instance ID at time of assignment

    // Async compute resources
    std::atomic<uint64_t> timeline_value{0};
    uint64_t current_sort_value = 0;

    // Local size configuration
    static constexpr uint32_t WORKGROUP_SIZE = GPUSortingConstants::DEFAULT_WORKGROUP_SIZE;
    static constexpr uint32_t MAX_SHARED_ELEMENTS = 2048; // Limited by shared memory

    // Helper methods
    uint32_t next_power_of_two(uint32_t n) const;
    void dispatch_bitonic_pass(RenderingDevice *p_rd, RenderingDevice::ComputeListID p_command_list, uint32_t stage, uint32_t pass, uint32_t num_elements);

protected:
    static void _bind_methods();

public:
    BitonicSort();
    ~BitonicSort() override;
    bool get_allocated_buffer_bytes(uint64_t &r_bytes) const override;

    // IGPUSorter implementation
    Error initialize(RenderingDevice *p_rd, uint32_t p_max_elements) override;
    void shutdown() override;

    Error sort(RID keys_buffer, RID values_buffer, uint32_t count) override;
    uint64_t sort_async(RID keys_buffer, RID values_buffer, uint32_t count) override;

    bool is_ready() const override;
    void wait_for_completion() override;

    String get_algorithm_name() const override { return "Bitonic Sort"; }
    bool supports_non_power_of_two() const override { return true; } // We pad internally
    float get_theoretical_complexity() const override { return 0.5f; } // O(log^2 n) parallel
    bool supports_indirect() const override { return false; } // Bitonic does not support indirect
    bool supports_true_async() const override { return false; }

    // Static capability probe - check if algorithm is supported without instantiation
    static bool is_supported(RenderingDevice *p_rd);
    static SorterCapabilities get_capabilities();
};

// Radix Sort implementation - Future upgrade
class RadixSort : public IGPUSorter {
    GDCLASS(RadixSort, IGPUSorter);

private:
    SortKeyConfig key_config;
    // Radix sort shader resources
    struct RadixVariant {
        // Placeholders; the real values are always assigned per build_variant()
        // (radix_size = 1<<radix_bits, num_passes = ceil(key_bits/radix_bits)). Default is 4-bit.
        uint32_t radix_bits = 4;
        uint32_t radix_size = 16;
        uint32_t num_passes = 8;
        RID histogram_shader;
        RID scatter_shader;
        RID histogram_pipeline;
        RID scatter_pipeline;
        RID wg_prefix_shader;
        RID wg_prefix_pipeline;
        RID bin_prefix_shader;
        RID bin_prefix_pipeline;
    };

    struct PassUniformSets {
        RID histogram_even;
        RID histogram_odd;
        RID wg_prefix;
        RID bin_prefix;
        RID scatter_even;
        RID scatter_odd;
    };

    // The compiled kernels. Their source depends on this key and never on the capacity, so all sorters of one key share them: a sorter
    // built to replace another (a grown record storage) compiles nothing. Counted under one mutex. The last user frees them, on the
    // thread it shuts down on, as every sorter freed its own before. Buffers and uniform sets stay each sorter's own.
    struct KernelKey {
        uint64_t device_id = 0; // Never reused by another device.
        uint32_t radix_bits = 0;
        uint32_t key_bits = 0;
        uint32_t workgroup_size = 0;
        bool subgroups = false;
        bool serial_scatter = false; // Tests only.
        bool operator==(const KernelKey &p_other) const {
            return device_id == p_other.device_id && radix_bits == p_other.radix_bits && key_bits == p_other.key_bits &&
                    workgroup_size == p_other.workgroup_size && subgroups == p_other.subgroups && serial_scatter == p_other.serial_scatter;
        }
    };
    struct Kernels {
        KernelKey key;
        uint32_t users = 0;
        LocalVector<RadixVariant> variants;
        RID indirect_dispatch_shader;
        RID indirect_dispatch_pipeline;
        gs_radix_block_sort::Pipelines block; // 64-bit keys only, built by the first sorter that may use it.
    };
    Kernels *kernels = nullptr;
    static LocalVector<Kernels *> &_kernel_sets();
    Error _acquire_kernels(RenderingDevice *p_rd, const KernelKey &p_key);
    bool _ensure_block_kernels(RenderingDevice *p_rd);
    static void _release_kernels(Kernels *&r_kernels, RenderingDevice *p_rd); // `p_rd` null: the device is gone, and its RIDs with it.
    static Error _build_indirect_dispatch(RenderingDevice *p_rd, Kernels &r_kernels);
    bool _has_block_kernels() const;

    // Intermediate buffers
    RID histogram_buffer;
    RID wg_prefix_buffer;
    RID bin_counts_buffer;
    RID bin_prefix_buffer;
    RID temp_keys_buffer;
    RID temp_values_buffer;

    // Async compute resources
    std::atomic<uint64_t> timeline_value{0};
    uint64_t current_sort_value = 0;

    // Uniform sets for GPU binding
    LocalVector<RID> uniform_sets;
    RenderingDevice *uniform_owner = nullptr;
    uint64_t uniform_owner_generation = 0; // ISSUE-010: device instance ID at time of assignment
    RenderingDevice *resource_device = nullptr;
    uint64_t resource_device_generation = 0; // ISSUE-010: device instance ID at time of assignment

    uint32_t workgroup_size = GPUSortingConstants::DEFAULT_RADIX_WORKGROUP_SIZE;
    uint32_t histogram_stride = 0;
    uint32_t workgroup_stride = 0;
    uint32_t max_workgroups = 0;
    uint32_t max_radix_size = 16;
    uint32_t max_num_passes = 8;
    uint32_t primary_radix_bits = GPUSortingConstants::DEFAULT_RADIX_BITS;
    uint32_t secondary_radix_bits = 0;
    uint32_t secondary_threshold = 0;
    uint32_t key_stride_words = 1;
    uint32_t key_stride_bytes = sizeof(uint32_t);
    bool use_64bit_keys = false;
    bool subgroups_available = false;
    SortPreflightError last_preflight_error = SortPreflightError::NONE;

    // GPU-driven indirect buffer for sort_indirect (stores element count per IndirectDispatchLayout)
    RID indirect_count_buffer;
    RID indirect_dispatch_args_buffer;

    // Block path for 64-bit keys (gpu_radix_block_sort.h): this sorter's digit buffers, kDigits x kRadix words each. Invalid without the path.
    RID block_digit_histogram;
    RID block_digit_offsets;
    void _free_block_buffers(RenderingDevice *p_rd);
    String block_sort_unavailable_reason;
    bool last_sort_used_block_path = false;
    // The scatter pipeline's probed layout (0: not probed). The probe is read asynchronously, once per device and scatter
    // source (review of #1814): until its answer is there the sorter runs the legacy kernels and reports the probe pending.
    // Mutable: has_block_path() and the sort pick the answer up from the device entry when it lands.
    mutable uint32_t block_probe_subgroups = 0;
    mutable uint32_t block_probe_subgroup_size = 0;
    mutable bool block_probe_pending = false;
    mutable String block_probe_pending_reason;
    uint64_t block_probe_device_id = 0;
    uint32_t block_probe_source_hash = 0;
    String _probe_block_scatter_layout(RenderingDevice *p_rd, bool p_force_serial_scatter);
    void _poll_block_probe(bool p_from_sort = false) const;
    bool _block_path_ready() const;
    struct BlockSortSets {
        RID clear;
        RID digit_histogram;
        RID digit_scan;
        RID count_even;
        RID count_odd;
        RID block_scan;
        RID scatter_even;
        RID scatter_odd;
    };
    Error _create_block_sort_sets(RenderingDevice *p_rd, RID p_keys, RID p_values, RID p_count, BlockSortSets &r_sets);

    // GPU timestamp range covering the most recent sort_indirect_async dispatch.
    // Captured on the device that ran the sort; stays invalid on early-exit paths.
    LastSortGpuTimestamp last_sort_gpu_timestamp;

protected:
    static void _bind_methods();

    Error create_variant(RenderingDevice *device, uint32_t radix_bits);
    Error _create_pass_uniform_sets(RenderingDevice *resource_rd, const RadixVariant *variant, RID keys_buffer, RID values_buffer,
            RID count_buffer, const String &label_prefix, PassUniformSets &r_sets);
    void _reset_pass_uniform_sets(PassUniformSets &p_sets);
    const RadixVariant *get_variant(uint32_t radix_bits) const;
    const RadixVariant *select_variant(uint32_t element_count) const;
    uint32_t get_workgroup_count(uint32_t element_count) const;
    uint64_t _sort_async_internal(RID keys_buffer, RID values_buffer, uint32_t count, RID p_wait_semaphore,
            uint64_t p_wait_value, RID p_signal_semaphore, uint64_t p_signal_value_override);
    uint64_t _sort_indirect_internal(RID keys_buffer, RID values_buffer, RID count_buffer);
    SortPreflightResult _validate_sort_preflight(RID keys_buffer, RID values_buffer, uint32_t count, RID count_buffer, bool p_indirect) const;
    void _cleanup_partial_init(RenderingDevice *p_rd);  // Phase 2: Cleanup on init failure

public:
    RadixSort();
    ~RadixSort() override;
    bool get_allocated_buffer_bytes(uint64_t &r_bytes) const override;

    Error initialize(RenderingDevice *p_rd, uint32_t p_max_elements) override;
    void shutdown() override;

    Error sort(RID keys_buffer, RID values_buffer, uint32_t count) override;
    Error sort_indirect(RID keys_buffer, RID values_buffer, RID count_buffer) override;
    uint64_t sort_indirect_async(RID keys_buffer, RID values_buffer, RID count_buffer) override;
    uint64_t sort_async(RID keys_buffer, RID values_buffer, uint32_t count) override;
    uint64_t sort_async_with_timeline(RID keys_buffer, RID values_buffer, uint32_t count, RID p_wait_semaphore,
            uint64_t p_wait_value, RID p_signal_semaphore, uint64_t p_signal_value);

    bool is_ready() const override;
    void wait_for_completion() override;

    String get_algorithm_name() const override { return "Radix Sort"; }
    // LSD radix: each scatter ranks a workgroup's keys per digit in lane order and places workgroups in
    // order, one key per thread (the dispatch covers the element count), so equal keys keep input order.
    bool is_stable_sort() const override;
    bool supports_non_power_of_two() const override { return true; }
    float get_theoretical_complexity() const override { return 1.0f; } // O(n) parallel
    bool supports_indirect() const override { return true; } // RadixSort supports indirect
    bool supports_true_async() const override { return true; }
    SortPreflightError get_last_preflight_error() const override { return last_preflight_error; }
    LastSortGpuTimestamp get_last_sort_gpu_timestamp() const override { return last_sort_gpu_timestamp; }

    void set_key_config(const SortKeyConfig &p_cfg) { key_config = p_cfg; }

    // Keeps a sorter's kernels while it is shut down before its replacement exists.
    class KernelHold {
        Kernels *held = nullptr;
        RenderingDevice *device = nullptr;
    public:
        explicit KernelHold(const Ref<IGPUSorter> &p_sorter);
        ~KernelHold();
        KernelHold(const KernelHold &) = delete;
        KernelHold &operator=(const KernelHold &) = delete;
    };

#ifdef TESTS_ENABLED
    // Compute shaders this file and the block path compiled so far, and kernel sets alive now (both process-wide).
    static uint32_t get_kernel_compiles_for_testing();
    static uint32_t get_kernel_sets_for_testing();
    // Serial GPU tests can lower admission limits on a real device. These ceilings
    // never raise a hardware capability; the scoped fixture restores prior values.
    class ScopedDeviceLimitsForTesting {
        uint64_t previous_size_x;
        uint64_t previous_invocations;
        uint64_t previous_shared_memory;
        uint64_t previous_count_x;
    public:
        ScopedDeviceLimitsForTesting(uint64_t p_size_x, uint64_t p_invocations, uint64_t p_shared_memory,
                uint64_t p_count_x = UINT64_MAX);
        ~ScopedDeviceLimitsForTesting();
        ScopedDeviceLimitsForTesting(const ScopedDeviceLimitsForTesting &) = delete;
        ScopedDeviceLimitsForTesting &operator=(const ScopedDeviceLimitsForTesting &) = delete;
    };
    uint32_t get_effective_workgroup_size_for_testing() const { return workgroup_size; }
    // Sorts with the legacy kernels while alive (the block path's bit-identity oracle).
    class ScopedLegacyKernelsForTesting {
        bool previous;
    public:
        ScopedLegacyKernelsForTesting();
        ~ScopedLegacyKernelsForTesting();
        ScopedLegacyKernelsForTesting(const ScopedLegacyKernelsForTesting &) = delete;
        ScopedLegacyKernelsForTesting &operator=(const ScopedLegacyKernelsForTesting &) = delete;
    };
    // Builds the block scatter with FORCE_SERIAL_SCATTER (its partial-subgroup branch) while alive.
    class ScopedSerialScatterForTesting {
        bool previous;
    public:
        ScopedSerialScatterForTesting();
        ~ScopedSerialScatterForTesting();
        ScopedSerialScatterForTesting(const ScopedSerialScatterForTesting &) = delete;
        ScopedSerialScatterForTesting &operator=(const ScopedSerialScatterForTesting &) = delete;
    };
    // Replaces the scatter layout probe's answer while alive (no dispatch, no cache).
    class ScopedBlockProbeResultForTesting {
        bool previous_override;
        uint32_t previous_subgroups;
        uint32_t previous_subgroup_size;
    public:
        ScopedBlockProbeResultForTesting(uint32_t p_num_subgroups, uint32_t p_subgroup_size);
        ~ScopedBlockProbeResultForTesting();
        ScopedBlockProbeResultForTesting(const ScopedBlockProbeResultForTesting &) = delete;
        ScopedBlockProbeResultForTesting &operator=(const ScopedBlockProbeResultForTesting &) = delete;
    };
    // Real probe dispatches so far (process-wide): once per device and scatter source.
    static uint32_t get_block_probe_dispatches_for_testing();
    // Forgets every probe answer and pending probe (process-wide), so the next build on a device probes again.
    static void reset_block_probe_cache_for_testing();
    // The probe entry for this device and the default scatter source: -1 none, 0 pending, 1 answered, 2 failed.
    static int get_block_probe_state_for_testing(RenderingDevice *p_rd);
    // Runs the probe's answer callback for this device and the default scatter source, as a readback would.
    static void deliver_block_probe_answer_for_testing(RenderingDevice *p_rd, uint32_t p_num_subgroups, uint32_t p_subgroup_size);
    // Drops every probe answer while alive, as if the readback never came back.
    class ScopedBlockProbeDropAnswerForTesting {
        bool previous;
    public:
        ScopedBlockProbeDropAnswerForTesting();
        ~ScopedBlockProbeDropAnswerForTesting();
        ScopedBlockProbeDropAnswerForTesting(const ScopedBlockProbeDropAnswerForTesting &) = delete;
        ScopedBlockProbeDropAnswerForTesting &operator=(const ScopedBlockProbeDropAnswerForTesting &) = delete;
    };
    // Replaces the probe's answer deadline (milliseconds, and sorts that waited for it) while alive.
    class ScopedBlockProbeDeadlineForTesting {
        uint32_t previous;
        uint32_t previous_sorts;
    public:
        ScopedBlockProbeDeadlineForTesting(uint32_t p_deadline_ms, uint32_t p_deadline_sorts);
        ~ScopedBlockProbeDeadlineForTesting();
        ScopedBlockProbeDeadlineForTesting(const ScopedBlockProbeDeadlineForTesting &) = delete;
        ScopedBlockProbeDeadlineForTesting &operator=(const ScopedBlockProbeDeadlineForTesting &) = delete;
    };
#endif
    // Whether this sorter's block path is ready (kernels built and the probe answered), why not, and whether the last
    // indirect sort used it. While the probe is pending the reason says so and the sorter runs the legacy kernels.
    bool has_block_path() const;
    bool is_block_probe_pending() const;
    String get_block_path_unavailable_reason() const;
    // The block scatter pipeline's probed gl_NumSubgroups and gl_SubgroupSize (0 when not probed).
    uint32_t get_block_probe_subgroups() const { return block_probe_subgroups; }
    uint32_t get_block_probe_subgroup_size() const { return block_probe_subgroup_size; }
    bool get_last_sort_used_block_path() const { return last_sort_used_block_path; }

    // Static capability probe - check if algorithm is supported without instantiation
    static bool is_supported(RenderingDevice *p_rd);
    static SorterCapabilities get_capabilities();
    // The workgroup size initialize() selects on this device for the configured radix (0: none fits). Histograms scale
    // with 1 / workgroup size, so pricing a sort before it exists must use this size, not the configured preference.
    static uint32_t device_workgroup_size(RenderingDevice *p_rd);
};

// OneSweep Sort - Ultimate performance for large datasets
class OneSweepSort : public IGPUSorter {
    GDCLASS(OneSweepSort, IGPUSorter);

private:
    // OneSweep shader resources
    RID global_histogram_shader;
    RID digit_binning_shader;
    RID chained_scan_shader;
    RID scatter_shader;
    RID global_histogram_pipeline;
    RID digit_binning_pipeline;
    RID chained_scan_pipeline;
    RID scatter_pipeline;

    // Intermediate buffers
    RID global_histogram_buffer;
    RID digit_histogram_buffer;
    RID chained_scan_buffer;
    RID temp_keys_buffer;
    RID temp_values_buffer;

    // Async compute resources
    std::atomic<uint64_t> timeline_value{0};
    uint64_t current_sort_value = 0;

    // Uniform sets for GPU binding
    LocalVector<RID> uniform_sets;
    RenderingDevice *uniform_owner = nullptr;
    uint64_t uniform_owner_generation = 0; // ISSUE-010: device instance ID at time of assignment
    RenderingDevice *resource_device = nullptr;
    uint64_t resource_device_generation = 0; // ISSUE-010: device instance ID at time of assignment

    static constexpr uint32_t RADIX_BITS = GPUSortingConstants::RADIX_BITS;
    static constexpr uint32_t RADIX_SIZE = GPUSortingConstants::RADIX_SIZE; // 2^8
    static constexpr uint32_t WORKGROUP_SIZE = GPUSortingConstants::DEFAULT_WORKGROUP_SIZE;
    static constexpr uint32_t CHAINING_FACTOR = 4;

protected:
    static void _bind_methods();

public:
    OneSweepSort();
    ~OneSweepSort() override;
    bool get_allocated_buffer_bytes(uint64_t &r_bytes) const override;

    Error initialize(RenderingDevice *p_rd, uint32_t p_max_elements) override;
    void shutdown() override;

    Error sort(RID keys_buffer, RID values_buffer, uint32_t count) override;
    uint64_t sort_async(RID keys_buffer, RID values_buffer, uint32_t count) override;

    bool is_ready() const override;
    void wait_for_completion() override;

    String get_algorithm_name() const override { return "OneSweep Sort"; }
    bool supports_non_power_of_two() const override { return true; }
    float get_theoretical_complexity() const override { return 1.0f; } // O(n) with lower constant
    bool supports_indirect() const override { return false; } // OneSweep does not support indirect yet
    bool supports_true_async() const override { return false; }

    // Static capability probe - check if algorithm is supported without instantiation
    static bool is_supported(RenderingDevice *p_rd);
    static SorterCapabilities get_capabilities();
};

// Factory for creating sorters
class GPUSorterFactory {
public:
    enum SortingAlgorithm {
        ALGORITHM_RADIX = 0,
        ALGORITHM_AUTO = 1,
        ALGORITHM_BITONIC = 2,
        ALGORITHM_ONESWEEP = 3
    };

    struct PolicyProbe {
        bool supported = false;
        bool supports_indirect = false;
        bool supports_64bit_keys = false;
    };

    struct PolicyDecision {
        SortingAlgorithm preferred_algorithm = ALGORITHM_RADIX;
        SortingAlgorithm selected_algorithm = ALGORITHM_RADIX;
        String fallback_reason;
    };

    // Historical AUTO-selection element-count band boundaries. Two boundaries
    // partition element counts into three bands: BITONIC (small), RADIX (mid),
    // ONESWEEP (large). These constants are the single source of truth for the
    // built-in fallback used when project settings are unavailable, and are the
    // default values of the tunable sorting/{bitonic,radix}_max_elements
    // settings (see SortingStrategyConfig). Keeping them here guarantees AUTO
    // selection is identical for an unconfigured project.
    static constexpr uint32_t AUTO_BITONIC_MAX_ELEMENTS = 32768u;    // count <= this  -> BITONIC
    static constexpr uint32_t AUTO_ONESWEEP_MIN_ELEMENTS = 1048576u; // count >= this  -> ONESWEEP; between -> RADIX

    // Live AUTO band boundaries, resolvable from project settings. The default
    // values reproduce the historical hardcoded constants exactly, so an
    // unconfigured project selects the same algorithm as before (#168).
    struct AutoThresholds {
        uint32_t bitonic_max_elements = AUTO_BITONIC_MAX_ELEMENTS;   // count <= this  -> BITONIC
        uint32_t onesweep_min_elements = AUTO_ONESWEEP_MIN_ELEMENTS; // count >= this  -> ONESWEEP; between -> RADIX

        // Resolve from the live SortingStrategyConfig project settings, mapping
        // sorting/bitonic_max_elements -> the bitonic->radix boundary and
        // sorting/radix_max_elements  -> the radix->onesweep boundary. Falls
        // back to the historical constants when settings are unavailable.
        static AutoThresholds from_project_settings();
    };

    static Ref<IGPUSorter> create_sorter(SortingAlgorithm algorithm, RenderingDevice *rd, uint32_t max_elements,
            const SortKeyConfig &p_key_config = SortKeyConfig::from_settings());
    static SortingAlgorithm get_best_algorithm_for_size(uint32_t element_count, const SortKeyConfig &key_config);
    static SortingAlgorithm get_best_algorithm_for_size(uint32_t element_count, const SortKeyConfig &key_config, RenderingDevice *rd);
    static PolicyDecision evaluate_auto_policy(uint32_t element_count, const SortKeyConfig &key_config,
            const PolicyProbe &radix_probe, const PolicyProbe &bitonic_probe, const PolicyProbe &onesweep_probe,
            bool require_indirect, bool require_64bit_keys,
            const AutoThresholds &thresholds);
    // Overload using the default AUTO band boundaries (the historical constants).
    // Kept as a separate overload rather than an in-class `= AutoThresholds()`
    // default argument: GCC rejects using the nested aggregate's default member
    // initializers in the enclosing class's default argument before the class is
    // complete (MSVC accepts it), which broke the Linux build. The .cpp overload
    // constructs AutoThresholds() in a complete-class context.
    static PolicyDecision evaluate_auto_policy(uint32_t element_count, const SortKeyConfig &key_config,
            const PolicyProbe &radix_probe, const PolicyProbe &bitonic_probe, const PolicyProbe &onesweep_probe,
            bool require_indirect, bool require_64bit_keys);

    // Capability probes - query algorithm capabilities without instantiation
    static bool probe_is_supported(SortingAlgorithm algorithm, RenderingDevice *rd);
    static bool probe_supports_indirect(SortingAlgorithm algorithm);
    static bool probe_supports_indirect(SortingAlgorithm algorithm, RenderingDevice *rd);
    static SorterCapabilities probe_capabilities(SortingAlgorithm algorithm);
};

VARIANT_ENUM_CAST(GPUSorterFactory::SortingAlgorithm);

#endif // GPU_SORTER_H
