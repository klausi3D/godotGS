#ifndef GS_GPU_SORTING_PIPELINE_H
#define GS_GPU_SORTING_PIPELINE_H

#include "../renderer/gs_region_override_buffer.h"
#include "gpu_sorting_pipeline_interfaces.h"
#include "splat_count_sample.h"
#include "render_device_manager.h"
#include "core/object/ref_counted.h"
#include "core/math/transform_3d.h"
#include "core/templates/hash_map.h"
#include "servers/rendering/rendering_device.h"
#include "../renderer/gpu_sorter.h"
#include "../renderer/gpu_sorting_config.h"
#include "../renderer/sort_order_contract.h"

class GaussianSplatRenderer;

// Concrete implementation of IGPUSortingPipeline
// Manages GPU sorter lifecycle, sort buffers, and depth compute resources
class GPUSortingPipeline : public RefCounted, public IGPUSortingPipeline {
    GDCLASS(GPUSortingPipeline, RefCounted);

public:
    struct InstancePipelineInputs {
        RID atlas_gaussian_buffer;
        // Records the atlas buffer holds (InstanceDepthParamsGPU::atlas_info.x); 0 = unknown.
        uint32_t atlas_record_count = 0;
        RID quantization_buffer;
        RID instance_buffer;
        RID region_override_buffer;
        RID chunk_meta_buffer;
        RID visible_chunk_buffer;
        RID splat_ref_buffer;
        RID hlod_draw_entry_buffer;
    RID hlod_page_table_buffer;
    RID hlod_page_owner_buffer;
        bool hlod_relative = false;
        uint32_t tile_sort_key_bits = 32; // fail closed until the tile renderer supplies its effective width
        uint64_t hlod_source_generation = 0;
        uint64_t hlod_content_generation = 0;
        RID sort_key_buffer;
        RID sort_value_buffer;
        RID counter_buffer;
        RID chunk_dispatch_buffer;
        RID indirect_count_buffer;
        RID instance_count_buffer;
        RenderingDevice *device = nullptr;
        uint32_t visible_chunk_count = 0;
        uint32_t max_visible_chunks = 0;
        uint32_t max_visible_splats = 0;
        uint32_t max_chunk_splats = 0;
        bool world_submission_active = false;
        // gs_pack_instance_sh_policy() word; the default (SH4, no per-LOD reduction)
        // leaves the per-chunk sh_limit authoritative.
        uint32_t sh_lod_policy = 4u;
        const GaussianSplatRenderer *owner_renderer = nullptr;
    };

    GPUSortingPipeline();
    ~GPUSortingPipeline();

    // IGPUSortingPipeline interface - Lifecycle
    Error initialize(RenderingDevice *p_device, uint32_t p_initial_capacity) override;
    void shutdown() override;
    bool is_initialized() const override { return initialized && rd != nullptr; }
    bool is_ready() const override { return is_initialized() && gpu_sorter.is_valid(); }

    // IGPUSortingPipeline interface - Sorter management
    void rebuild_sorter(uint32_t p_capacity) override;
    void mark_sorter_dirty() override { sorter_needs_rebuild = true; }
    String get_algorithm_name() const override;
    uint32_t get_max_elements() const override;
    uint32_t get_instance_sorter_capacity() const;

    // IGPUSortingPipeline interface - Buffer management
    void ensure_buffers(uint32_t p_required_elements) override;
    void release_buffers() override;
    SortBufferHandles get_buffer_handles() const override;
    void set_sort_result_sink(ISortResultSink *p_sink);
    void set_sort_buffer_host_context(ISortBufferHostContext *p_context);
    void ensure_sort_buffers(uint32_t p_required_elements);
    void release_sort_buffers();
    void set_external_sort_indices(RID p_buffer, RenderingDevice *p_device);
    void clear_external_sort_indices();
    RID get_sort_indices_buffer() const { return sort_indices_buffer; }
    void set_forced_sort_algorithm(GPUSorterFactory::SortingAlgorithm p_algorithm);
    GPUSorterFactory::SortingAlgorithm get_forced_sort_algorithm() const { return forced_sort_algorithm; }
    void set_instance_pipeline_inputs(const InstancePipelineInputs &p_inputs);
    void clear_instance_pipeline_inputs();
    uint32_t get_last_instance_visible_splat_count() const { return last_instance_count.count; }
    int64_t get_published_instance_count_source_frame() const { return last_published_instance_count_source_frame; }
    // C4b (exit criterion G4, "no silent degradation"): running count of frames in which the
    // instance-count clamp shader raised its overflow_flag (the visible splat count exceeded
    // the sort/dispatch capacity and was clamped). Surfaced in the binning debug dict.
    uint32_t get_instance_count_overflow_events() const { return instance_count_overflow_events; }
    void test_set_last_instance_visible_splat_count(uint32_t p_count, uint32_t p_frame_counter = 0) {
        instance_count_readback_state.pending = false;
        instance_count_readback_state.generation++;
        instance_count_readback_state.pending_frame_counter = 0;
        instance_count_readback_state.bootstrap_sync_attempted = true;
        last_instance_count.count = p_count;
        last_instance_count.valid = true;
        last_instance_count.frame = p_frame_counter;
        last_instance_count.source_valid = true;
    }
#ifdef TESTS_ENABLED
    // Test-only accessors. Mirror the pattern used in core/gaussian_streaming.h
    // (search for `_test_*`). Replaced the `#define private public` macro that
    // test_gpu_sorting_pipeline_readback used to reach this state directly —
    // the macro leaks into transitively-included core templates and triggers
    // GCC ODR errors on Linux.
    // SortReadbackState / InstanceCountReadbackState are nested types declared
    // later in the class body (in the private section), so they aren't yet
    // visible at this point — `auto &` defers type deduction until the function
    // body is parsed (after the class is complete).
    auto &_test_sort_readback_state() { return sort_readback_state; }
    auto &_test_instance_count_readback_state() { return instance_count_readback_state; }
    ISortResultSink *_test_get_sort_result_sink() const { return sort_result_sink; }
    void _test_set_last_instance_visible_splat_count_state(uint32_t p_count, bool p_valid, uint32_t p_frame) {
        last_instance_count.count = p_count;
        last_instance_count.valid = p_valid;
        last_instance_count.frame = p_frame;
        last_instance_count.source_valid = p_valid;
    }
    bool _test_get_last_instance_visible_splat_count_valid() const { return last_instance_count.valid; }
    bool _test_uses_address_identity() const { return depth_compute_shader.is_valid() && depth_address_identity_enabled; }
    uint32_t _test_get_last_instance_visible_splat_count_frame() const { return last_instance_count.frame; }
#endif
    String get_last_compute_error() const { return last_compute_error; }

    // #1544 (A2b-1): stability report of the depth sorts that ran (sort order contract), and the
    // depth-sort order audit (compute/depth_sort_order_audit.glsl). The audit sample is the last
    // completed async read of its cumulative counters; r_samples counts completed reads (0 = never read,
    // so the counters are not measured). Missing audits are depth sorts that ran without it.
    const GaussianSplatting::SortStageReport &get_depth_sort_report() const { return depth_sort_report; }
    GaussianSplatting::DepthSortOrderStatsGPU get_depth_order_audit_sample(uint64_t *r_samples = nullptr) const {
        if (r_samples) {
            *r_samples = depth_order_audit_samples;
        }
        return cached_depth_order_audit_stats;
    }
    uint64_t get_depth_order_audit_missing_sorts() const { return depth_order_audit_missing_sorts; }
#ifdef TESTS_ENABLED
    // Synchronous read of the cumulative audit counters (tests only).
    bool test_read_depth_order_audit_stats(GaussianSplatting::DepthSortOrderStatsGPU &r_stats) const;
    bool test_permute_splat_slots(RenderingDevice *p_device);
#endif

    // IGPUSortingPipeline interface - Depth compute resources
    void ensure_depth_resources(RenderingDevice *p_device) override;
    RID get_depth_compute_shader() const override { return depth_compute_shader; }
    RID get_depth_compute_pipeline() const override { return depth_compute_pipeline; }
    void queue_depth_submission(RenderingDevice *p_device, bool p_requires_wait) override;
    RenderingDevice *get_depth_submission_device() const override { return depth_submission_device; }
    RenderingDevice *get_sort_resource_device() const override { return sort_resource_device ? sort_resource_device : rd; }
    bool populate_gpu_positions(RID p_buffer, uint32_t p_total_gaussians, uint32_t p_visible_splats,
            const Transform3D &p_cam_transform, float *r_position_ptr, bool p_write_distances,
            SortPositionInputs &p_inputs) override;
    bool sort_gaussians_gpu(const Transform3D &p_cam_transform, const SortFrameContext &p_context);

    // IGPUSortingPipeline interface - Sort execution
    SortOperationResult sort(const SortOperationParams &p_params) override;
    SortOperationResult sort_async(const SortOperationParams &p_params) override;
    void wait_for_completion() override;
    float get_last_sort_time_ms() const override;

    // IGPUSortingPipeline interface - Metrics
    SortingMetrics get_metrics() const override;

    // IGPUSortingPipeline interface - State queries
    bool is_sorting_in_progress() const override { return sorting_in_progress; }
    uint64_t get_current_timeline_value() const override { return current_sort_timeline_value; }

    // IGPUSortingPipeline interface - Implementation info
    String get_name() const override { return "GPUSortingPipeline"; }

    // Set the device manager for resource tracking
    void set_device_manager(Ref<RenderDeviceManager> p_device_manager);
    void set_manage_buffers(bool p_manage_buffers) { manage_buffers = p_manage_buffers; }
    bool is_managing_buffers() const { return manage_buffers; }

    // Direct access to underlying sorter (for god class compatibility during transition)
    Ref<IGPUSorter> get_sorter() const { return gpu_sorter; }
    Ref<IGPUSorter> rebuild_sorter_if_needed(RenderingDevice *p_device, uint32_t p_capacity, bool p_needs_rebuild);

    // Statistics
    uint32_t get_sort_buffer_capacity() const { return sort_buffer_capacity; }
    bool get_allocated_buffer_bytes(uint64_t &r_bytes) const;
    // PR-11a-3c3 review P-M3: bytes of adopted external sort buffers, which get_allocated_buffer_bytes() leaves out. The
    // HLOD route counts them as its SORT bytes while it sorts in them. No renderer offers any since #1697; only instance
    // inputs that name a foreign pair (_sort_instance_pipeline) are external, so this is 0 on every route.
    uint64_t get_external_sort_buffer_bytes() const {
        return (sort_keys_external ? uint64_t(sort_buffer_capacity) * sizeof(uint32_t) * 2u : 0u) +
                (sort_indices_external ? uint64_t(sort_buffer_capacity) * sizeof(uint32_t) : 0u);
    }
    uint32_t get_local_buffer_capacity() const { return local_sort_buffer_capacity; }
    bool are_buffers_external() const { return sort_keys_external || sort_indices_external; }
    // PR-11a-3c2 (plan section 2.2): sorters this pipeline actually created (render stat gpu_sorter_rebuilds). A rebuild
    // that returns early (the current sorter is large enough) does not count. Cumulative over the pipeline's life.
    uint64_t get_sorter_rebuild_count() const { return sorter_rebuilds; }
    // Sort buffer pairs allocated (ensure_buffers growth and builds next to the old ones) and depth shaders created (a new
    // variant or device): GPU work a sorter count alone does not show.
    uint64_t get_sort_buffer_allocation_count() const { return sort_buffer_allocations; }
    uint64_t get_depth_shader_creation_count() const { return depth_shader_creations; }
    // The bytes a sorter and its sort buffers of `p_capacity` elements would take: the current allocation scaled to the
    // padded capacity (sorter internals grow with the element count), or a conservative per-element figure without one.
    // An estimate for pricing a growth BEFORE it is allocated (c1 review m4). Always true; kept as bool for the callers.
    bool estimate_buffer_bytes(uint32_t p_capacity, uint64_t &r_bytes) const;
    // PR-11a-3c2, owner decision 10: builds a sorter of `p_capacity` and its sort buffers NEXT TO the current ones; only when
    // both exist are the old ones released (the deferred-free RD path). On any failure nothing changes and the current
    // sorter and buffers stay in use (false). The caller republishes the contract's copies of the sort RIDs (#980).
    bool rebuild_sorter_beside(uint32_t p_capacity);
    // PR-11a-3c3 (plan section 4): the bytes this pipeline's sorter and sort buffers freed so far (cumulative), counted by
    // RouteRetireScope around every call that frees or reallocates them. The HLOD route's own ledger retires them for the
    // device's frame delay (RouteOwnedLedger).
    uint64_t get_retired_buffer_bytes() const { return retired_buffer_bytes; }

protected:
    static void _bind_methods();

private:
    GSRegionOverrideBuffer neutral_region_overrides;
    // State
    bool initialized = false;
    RenderingDevice *rd = nullptr;
    Ref<RenderDeviceManager> device_manager;

    // GPU sorter
    Ref<IGPUSorter> gpu_sorter;
    // Render-thread snapshot for pre-sort admission. Before the first instance
    // sort, zero means unknown; admission uses buffers.max_visible_splats and
    // the GPU clamp/overflow counter remain the backstop.
    bool last_fallback_sorter_valid = false;
    uint32_t last_fallback_sorter_max_elements = 0;
    bool sorter_needs_rebuild = true;
    uint64_t sorter_rebuilds = 0;
    uint64_t sort_buffer_allocations = 0;
    uint64_t retired_buffer_bytes = 0;
    uint32_t retire_scope_depth = 0;
    uint64_t _route_live_bytes() const;
    uint64_t depth_shader_creations = 0;
    SortKeyConfig _instance_sort_key_config() const;
    GPUSorterFactory::SortingAlgorithm forced_sort_algorithm = GPUSorterFactory::ALGORITHM_AUTO;
    bool sorting_in_progress = false;
    uint64_t current_sort_timeline_value = 0;
    uint64_t last_sort_submission_value = 0;
    bool manage_buffers = true;

    // Sort buffers - explicitly initialized to prevent garbage RID values
    RID sort_keys_buffer = RID();
    RID sort_indices_buffer = RID();
    uint32_t sort_buffer_capacity = 0;
    bool sort_keys_external = false;
    bool sort_indices_external = false;
    RenderingDevice *sort_resource_device = nullptr;

    // Local device buffers (for cross-device sorting)
    RID local_depth_keys_buffer = RID();
    RID local_splat_indices_buffer = RID();
    RID local_visible_indices_buffer = RID();
    uint32_t local_sort_buffer_capacity = 0;

    // Culled position buffer (for depth key generation)
    RID culled_position_buffer = RID();
    uint32_t culled_position_capacity = 0;

    // Depth compute resources - explicitly initialized to prevent garbage RID values
    RID depth_compute_shader = RID();
    RID depth_compute_pipeline = RID();
    RID depth_uniform_set = RID();
    RID instance_count_clamp_shader = RID();
    RID instance_count_clamp_pipeline = RID();
    RID instance_count_uniform_set = RID();
    RID instance_chunk_dispatch_shader = RID();
    RID instance_chunk_dispatch_pipeline = RID();
    RID instance_chunk_dispatch_uniform_set = RID();
    RenderingDevice *depth_submission_device = nullptr;
    RenderingDevice *instance_count_resource_device = nullptr;
    RenderingDevice *instance_chunk_dispatch_resource_device = nullptr;
    bool depth_submission_needs_submit = false;
    bool depth_submission_requires_wait = false;
    bool depth_quantization_enabled = false;
    bool depth_hlod_relative_enabled = false;
#ifdef TESTS_ENABLED
    bool depth_address_identity_enabled = false;
    uint32_t depth_game_shader_variant = 0;
    uint32_t depth_sort_order_shader_variant = 0; // #1544 GSSortOrderTestControl::depth_shader_variant()
#endif
    RID instance_param_buffer = RID();
    RenderingDevice *instance_resource_device = nullptr;

    RID gather_positions_shader = RID();
    RID gather_positions_pipeline = RID();
    RID gather_uniform_set = RID();

    RID remap_compute_shader = RID();
    RID remap_compute_pipeline = RID();
    RID remap_uniform_set = RID();
    RenderingDevice *remap_resource_device = nullptr;

    // CPU-side buffers
    Vector<uint8_t> sort_key_bytes;
    Vector<uint8_t> sort_index_bytes;
    Vector<uint8_t> culled_position_bytes;
    Vector<uint8_t> instance_param_cache;
    bool instance_param_cache_valid = false;

    InstancePipelineInputs instance_inputs;
    bool instance_inputs_valid = false;
    // The measured count and its request frame are one cache entry.
    gs_count_provenance::Sample last_instance_count;
    int64_t last_published_instance_count_source_frame = -1;
    // C4b (G4): persistent count of frames whose instance-count clamp raised overflow_flag.
    // Bumped (once per frame) from both the async readback and the sync bootstrap/recovery path.
    uint32_t instance_count_overflow_events = 0;
    // C4b (G4): frame-keyed de-dup for the counter above. A single production frame can be
    // sampled by BOTH the sync path (which sets last_instance_count.frame) AND
    // the async callback (accepted at request_frame == that same frame); both funnel their
    // frame counter through _note_instance_count_overflow(), which counts/WARNs at most once
    // per distinct frame. `_valid` distinguishes "never counted" from "counted frame 0".
    uint32_t last_instance_overflow_frame = 0;
    bool instance_overflow_frame_valid = false;
    // C4b (G4), Channel B: drives instance_count_clamp.glsl's consume_overflow_flag. The
    // clamp shader accumulates a STICKY overflow_flag (atomicMax) so a clamp on a frame whose
    // async readback is skipped (gated on !pending) survives until a reader samples it. This
    // flag requests the shader to RESET that accumulation on the next run, and is set true
    // whenever the CPU consumes the sticky flag (a successful async enqueue OR a sync capture),
    // so each readback interval reports at most once. Starts true so the first clamp overwrites
    // (never accumulates onto an uninitialized buffer).
    bool instance_overflow_reset_pending = true;
    String last_compute_error;

    // #1544 (A2b-1): sort order contract state of the depth stage and its order audit. The audit's
    // resources live until shutdown() (not release_buffers()), so its cumulative counters survive a
    // sort buffer resize; they are re-created only when the keys' owner device changes.
    GaussianSplatting::SortStageReport depth_sort_report;
    RID depth_order_audit_shader = RID();
    RID depth_order_audit_pipeline = RID();
    RID depth_order_audit_stats_buffer = RID();
    RID depth_order_audit_uniform_set = RID();
    RenderingDevice *depth_order_audit_device = nullptr;
    bool depth_order_audit_recorded = false;
    bool depth_order_audit_readback_pending = false;
    uint64_t depth_order_audit_samples = 0;
    uint64_t depth_order_audit_missing_sorts = 0;
    GaussianSplatting::DepthSortOrderStatsGPU cached_depth_order_audit_stats;

    // BUF-3 optimization: Store reference to culler instead of copying data.
    // The original pattern copied indices/distances/importance from culler state
    // into temporary vectors, then copied them back after sorting. This caused
    // 5-20% CPU overhead from triple-copy pattern. Now we store a pointer to
    // the culler and read/write directly from/to its state.
    struct SortReadbackState {
        bool pending = false;
        uint64_t generation = 0;
        uint32_t expected_count = 0;
        Transform3D camera_transform;
        // Snapshot of culler state indices at readback request time.
        // We need these because the culler state may change before async readback completes.
        // Using a single vector instead of three reduces memory pressure.
        Vector<uint32_t> snapshot_indices;
    } sort_readback_state;
    struct InstanceCountReadbackState {
        bool pending = false;
        uint64_t generation = 0;
        uint32_t pending_frame_counter = 0;
        bool bootstrap_sync_attempted = false;
    } instance_count_readback_state;
    ISortResultSink *sort_result_sink = nullptr;
    ISortBufferHostContext *sort_buffer_host_context = nullptr;

    // PERF (#662): cache camera inverse to avoid redundant affine_inverse() calls.
    Transform3D cached_camera_transform;
    Transform3D cached_camera_to_world;
    bool cached_camera_transform_valid = false;

    // Helper methods
    void _track_resource(const RID &p_rid, RenderingDevice *p_device, bool p_owned = true, const char *p_label = nullptr);
    void _forget_resource(const RID &p_rid);
    void _free_owned_resource(RenderingDevice *p_fallback_device, RID &p_rid, bool p_is_auto_free = false);
    void ensure_remap_resources(RenderingDevice *p_device);
    void ensure_gather_resources(RenderingDevice *p_device);
    bool _publish_sorted_results(const Vector<uint8_t> &p_sorted_index_bytes);
    // C4b (G4): count + WARN an instance-count overflow at most once per production frame,
    // regardless of whether the sample came from the sync path or the async callback.
    void _note_instance_count_overflow(uint32_t p_frame_counter);
    // #1544 (A2b-1): depth-sort order audit and stability report around one sort submission.
    void _arm_depth_order_audit(const SortOperationParams &p_params);
    void _finish_depth_order_audit(bool p_sort_ran);
    bool _record_depth_order_audit(RenderingDevice *p_device, RenderingDevice::ComputeListID p_compute_list,
            RID p_keys_buffer, RID p_count_buffer, uint32_t p_key_words, uint32_t p_capacity);
    void _ensure_depth_order_audit_resources(RenderingDevice *p_device);
    void _release_depth_order_audit_resources();
    void _poll_depth_order_audit();
    void _on_depth_order_audit_readback(const Vector<uint8_t> &p_data);
#ifdef TESTS_ENABLED
public:
#endif
    void _on_sort_readback(const Vector<uint8_t> &p_data, int64_t p_generation);
    void _on_instance_count_readback(const Vector<uint8_t> &p_data, int64_t p_generation);
#ifdef TESTS_ENABLED
private:
#endif
    void _reset_instance_count_readback_state(bool p_reset_bootstrap_attempted);
    bool _capture_instance_count_sync(RenderingDevice *p_device, RID p_buffer,
            uint32_t p_frame_counter, uint32_t p_safe_visible_max, uint32_t *r_resolved_visible = nullptr);
    Error _enqueue_instance_count_readback(RenderingDevice *p_device, RID p_buffer, uint32_t p_frame_counter);
    void _ensure_instance_param_buffer(RenderingDevice *p_device);
    void _ensure_instance_count_resources(RenderingDevice *p_device);
    void _ensure_instance_chunk_dispatch_resources(RenderingDevice *p_device);
    bool _sort_instance_pipeline(const Transform3D &p_cam_transform, const SortFrameContext &p_context);
};

#endif // GS_GPU_SORTING_PIPELINE_H
