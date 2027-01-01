#ifndef TILE_RENDER_STAGES_H
#define TILE_RENDER_STAGES_H

// Split TileRenderer stage/helper structs. Included inside TileRenderer's private section.
    struct TileRendererDebugStats {
        explicit TileRendererDebugStats(TileRenderer &p_owner) : owner(p_owner) {}

        void clear_counters(RenderingDevice *p_device);
        void create_buffers(RenderingDevice *p_device);
        void free_buffers(RenderingDevice *p_device);
        void update_splat_audit_buffer(RenderingDevice *p_device, const RenderParams &p_params, uint64_t p_frame_serial);
        void dump_gpu_debug_counters(RenderingDevice *p_device, const RenderParams &p_params, uint64_t p_frame_serial);
        DebugCounterSnapshot get_debug_counters(RenderingDevice *p_device, uint64_t p_frame_serial) const;
        OverflowStatsSnapshot get_overflow_stats(RenderingDevice *p_device, uint64_t p_frame_serial) const;
        SplatAuditSnapshot get_splat_audit_snapshot(RenderingDevice *p_device, uint64_t p_frame_serial) const;
        void on_debug_counters_readback(const Vector<uint8_t> &p_data);
        void on_overflow_stats_readback(const Vector<uint8_t> &p_data);
        void on_splat_audit_readback(const Vector<uint8_t> &p_data);
        // C4b (G4): always-on production readback of the resident OverflowStats snapshot (a
        // small async GPU->CPU read; never a sync stall), followed by a reset of the signal word
        // (read-and-reset). poll_overflow_drop_signal schedules it at the end of every rendered
        // frame; on a non-zero signal, on_overflow_signal_readback warns per channel and bumps
        // owner.diagnostics.overflow_drop_events (and raster_tile_cap_drop_events, #1137).
        // Independent of the debug-gated overflow readback above so it stays live in a pure
        // production frame.
        // #1393: p_binning_splats is the splats this frame dispatched to tile binning; it travels
        // with the sample so records per splat pair a frame's records with its own splats.
        // #1457: p_overlap_allocation_records is the record capacity this frame's prefix scan
        // clamped to (0 = no scan this frame), reported with a sampled frame that lost records.
        void poll_overflow_drop_signal(RenderingDevice *p_device, uint64_t p_frame_serial, uint32_t p_binning_splats = 0,
                uint32_t p_overlap_allocation_records = 0);
        void on_overflow_signal_readback(const Vector<uint8_t> &p_data);
        // BV-04b: always-on async readback of the HLOD route's per-level record counters
        // (HlodLevelRecordStatsGPU, tile_binning.glsl binding 24). Polled at the end of a frame
        // whose emit pass ran on the HLOD route; never a sync stall.
        void poll_hlod_level_stats(RenderingDevice *p_device, uint64_t p_frame_serial);
        void on_hlod_level_stats_readback(const Vector<uint8_t> &p_data);
        // #1544: async readback of the total-order pass counters (TileOrderStatsGPU, cumulative).
        void poll_tile_order_stats(RenderingDevice *p_device, uint64_t p_frame_serial);
        void on_tile_order_stats_readback(const Vector<uint8_t> &p_data);
        void release_tile_order_uniform_set();
        void _log_readback_state_if_needed(uint64_t p_frame_serial, bool p_log_enabled) const;
        void _schedule_debug_readbacks(RenderingDevice *p_device, uint64_t p_frame_serial,
                bool p_has_debug_buffer, bool p_has_overflow_buffer);
        void _log_debug_counters(uint64_t p_frame_serial, bool p_log_enabled,
                bool p_has_debug_data, bool p_has_overflow_data);
        void _log_overflow_stats(uint64_t p_frame_serial, bool p_log_enabled, bool p_has_overflow_data);

#ifdef TESTS_ENABLED
	    bool membership_enabled() const;
	    bool membership_all_tiles_enabled() const;
	    void membership_release_budget();
	    void membership_create(RenderingDevice *p_device);
	    void membership_free(RenderingDevice *p_device);
	    void membership_before_count(RenderingDevice *p_device, RID p_buffers, RID p_params, RID p_lighting);
	    void membership_after_count(RenderingDevice *p_device);
	    void membership_before_emit(RenderingDevice *p_device, RID p_buffers, RID p_params, RID p_lighting);
	    void membership_after_emit(RenderingDevice *p_device);
	    void membership_after_raster(RenderingDevice *p_device, RID p_buffers, RID p_params, bool p_recorded);
	    void membership_readback(const Vector<uint8_t> &p_data, uint64_t p_nonce);
	    bool membership_copy(RenderingDevice *p_device, RID p_source, uint32_t p_source_offset, uint32_t p_word,
	                         uint32_t p_bytes);
	    void membership_request(RenderingDevice *p_device);
	    void membership_record_set(RenderingDevice *p_device, RID p_set, const Vector<RD::Uniform> &p_uniforms);
	    void membership_check_sets(RenderingDevice *p_device, RID p_buffers, RID p_params, RID p_lighting,
	                               bool p_count);
	    HashMap<RID, Dictionary> membership_sets;
	    Dictionary membership_identity(bool p_count) const;
	    void membership_problem(const String &p_reason);
	    bool membership_save(const Vector<uint8_t> &p_data, const String &p_status);
	    RID membership_buffer;
	    RID membership_control;
	    BufferOwnership membership_owner;
	    uint64_t membership_started_us = 0;
	    uint64_t membership_copy_mask = 0;
	    uint64_t membership_stop_sample_frame = 0;
	    uint32_t membership_raster_completed = 0;
	    bool membership_stop_requested = false;
	    uint64_t membership_budget_reserved = 0;
	    bool membership_full_readback = false;
	    bool membership_followup_ready = false;
	    uint32_t membership_all_control =
	            0; // Forced controls:1 dirty cursor,2 count disagreement,3 no drop,4 GLOBAL,5 raster cap.
	    uint64_t membership_nonce = 0;
	    uint64_t membership_frame = 0;
	    uint32_t membership_captures = 0;
	    uint32_t membership_header_observations = 0;
	    uint32_t membership_full_observations = 0;
	    uint32_t membership_invalid_observations = 0;
	    uint32_t membership_count_dispatches = 0;
	    uint32_t membership_emit_dispatches = 0;
	    uint32_t membership_count_completed = 0;
	    uint32_t membership_emit_completed = 0;
	    bool membership_pending = false;
	    bool membership_armed = false;
	    bool membership_finished = false;
	    bool membership_control_observed = false;
	    String membership_error;
	    Dictionary membership_metadata;
	    Dictionary membership_first_loss_sample;
#endif

	    TileRenderer &owner;
        RID overflow_statistics_buffer;
        RID debug_counter_buffer;  // Debug counters for tracking rejection reasons
        RID debug_splat_audit_buffer;
        BufferOwnership debug_counter_owner;
        BufferOwnership overflow_stats_owner;
        BufferOwnership debug_splat_audit_owner;
        RID hlod_level_stats_buffer; // BV-04b: HlodLevelRecordStatsGPU (128 B), cleared per frame
        BufferOwnership hlod_level_stats_owner;
        RID tile_order_stats_buffer; // #1544: TileOrderStatsGPU (32 B), cumulative, never cleared
        BufferOwnership tile_order_stats_owner;
        RID tile_order_uniform_set; // #1544: pass 4 set of the last recorded frame
        RenderingDevice *tile_order_uniform_set_device = nullptr;
        bool tile_order_pass_recorded = false; // set by the recorder, read after the overlap sort
        uint64_t tile_order_pass_missing_frames = 0; // sorted frames whose sorter never ran pass 4
        GaussianSplatting::TileOrderStatsGPU cached_tile_order_stats;
        uint64_t cached_tile_order_frame_serial = 0; // 0: never sampled
        bool tile_order_overflow_warned = false;
        // #1544 (A2b-1): stability report of the overlap sorts that ran (sort order contract).
        GaussianSplatting::SortStageReport overlap_sort_report;

        mutable DebugCounterSnapshot cached_debug_counters;
        mutable OverflowStatsSnapshot cached_overflow_stats;
        mutable SplatAuditSnapshot cached_splat_audit_snapshot;
        mutable uint64_t cached_debug_frame_serial = 0;
        mutable uint64_t cached_overflow_frame_serial = 0;
        mutable uint64_t cached_splat_audit_frame_serial = 0;
        mutable DebugCounterSnapshot last_logged_debug_counters;
        mutable uint32_t last_logged_overlap_records = 0;
        mutable uint64_t last_logged_frame_serial = 0;
        mutable bool last_logged_tighter_bounds = false;
        mutable bool last_logged_valid = false;

        struct AsyncReadbackState {
            bool pending = false;
            uint64_t requested_frame_serial = 0;
        };

        mutable AsyncReadbackState debug_counter_readback;
        mutable AsyncReadbackState overflow_stats_readback;
        mutable AsyncReadbackState splat_audit_readback;
        // C4b (G4): dedicated pending-state for the always-on overflow_drop_signal readback,
        // kept separate from overflow_stats_readback so production telemetry never contends
        // with the debug-gated full-overflow-buffer readback.
        // poll_overflow_drop_signal resets the signal word right after its copy (read-and-reset),
        // so each set bit is counted by exactly one readback (PR #508 over-count fix, #1137 review).
        mutable AsyncReadbackState overflow_signal_readback;
        // #1393/#1457: host context of the sampled frame (binning splats, record allocation, grid, cap).
        mutable GaussianSplatting::TileOverflowSampleContext overflow_signal_context;
        mutable AsyncReadbackState hlod_level_stats_readback; // BV-04b
        mutable AsyncReadbackState tile_order_stats_readback; // #1544
    };

    struct TileRenderParamsBuilder {
        explicit TileRenderParamsBuilder(TileRenderer &p_owner) : owner(p_owner) {}

        TileRenderParamsGPU build_params(const RenderParams &p_params, uint32_t p_overlap_record_count,
                uint32_t p_resolved_total_gaussians, RenderingDevice *p_resource_device,
                float p_overlap_keep_ratio = 1.0f);

    private:
        Vector2i _resolve_param_view(const RenderParams &p_params, RenderingDevice *p_resource_device,
                const RID &p_viewport_texture) const;

        TileRenderer &owner;
    };

    struct TilePrefixScanStage {
        explicit TilePrefixScanStage(TileRenderer &p_owner) : owner(p_owner) {}

        using PrefixParams = GaussianSplatting::TilePrefixParamsLayout;

        enum class PrefixOverflowMode : uint8_t {
            ASYNC_ESTIMATE = 0,
            DETERMINISTIC_SYNC_READBACK = 1,
            CPU_EMERGENCY = 2,
        };

        struct PrefixDispatchContext {
            RenderingDevice *device = nullptr;
            RD::ComputeListID compute_list = RD::INVALID_ID;
            RID buffer_uniform_set;
            RID param_uniform_set;
            uint32_t workgroup_count = 0;
        };

        PrefixParams build_prefix_params() const;
        RID create_prefix_param_uniform_set(RenderingDevice *p_device, const PrefixParams &p_params);
        RID acquire_prefix_uniform_set(RenderingDevice *p_device);
        PrefixOverflowMode decide_overflow_mode(bool p_allow_sync_readback, bool p_used_cpu_fallback) const;
        bool dispatch_pass1(const PrefixDispatchContext &p_context) const;
        bool dispatch_pass2_hierarchical(const PrefixDispatchContext &p_context) const;
        bool dispatch_pass3(const PrefixDispatchContext &p_context) const;
        bool dispatch_pass2_command(const PrefixDispatchContext &p_context,
                const GaussianSplatting::TilePrefixPass2ControlLayout &p_control) const;
        bool run_cpu_prefix_fallback(RenderingDevice *p_device, const PrefixParams &p_params,
                uint32_t &r_record_count, uint32_t &r_raw_record_count, double *r_readback_cpu_wall_ms = nullptr);
        uint64_t dispatch_prefix(uint32_t p_dispatch_x, RID p_pipeline, RID p_buffer_uniform_set, RID p_param_uniform_set,
                RenderingDevice *p_submission_device, bool p_requires_sync);
        bool update_global_tile_ranges(const RID &p_gaussian_buffer, const RID &p_sorted_indices, RenderingDevice *p_device,
                uint32_t &r_record_count, uint32_t &r_raw_record_count, bool p_allow_sync_readback, double *r_readback_cpu_wall_ms = nullptr);

        TileRenderer &owner;
        RID cached_binning_prefix_uniform_set;
        RID cached_binning_prefix_uniform_set_alt;
        RenderingDevice *cached_binning_prefix_device = nullptr;
        PrefixParams cached_prefix_params;
        bool cached_prefix_params_valid = false;
        RID cached_prefix_param_buffer;
        RID cached_binning_prefix_tile_counts;     // Double-buffer tracking.
        RID cached_binning_prefix_tile_counts_alt;  // Double-buffer tracking.
        uint64_t cached_generation = 0; // Replaces per-RID owner-side dependency checks.
    };

    struct TileBinningStage {
        explicit TileBinningStage(TileRenderer &p_owner) : owner(p_owner) {}

        struct BinningUniformSets {
            RID param_uniform_set;
            RID buffer_uniform_set;
            RID lighting_uniform_set;
        };

        void prepare_count_uniform_sets(RenderingDevice *p_device, const RID &p_gaussian_buffer, const RID &p_sorted_indices,
                const RenderParams &p_params,
                BinningUniformSets &r_sets);
        void prepare_emit_uniform_sets(RenderingDevice *p_device, const RID &p_gaussian_buffer, const RID &p_sorted_indices,
                const RenderParams &p_params,
                BinningUniformSets &r_sets);
        void clear_tile_counts(RenderingDevice *p_device) const;
        RID acquire_binning_buffer_uniform_set(RenderingDevice *p_device, const RID &p_gaussian_buffer, const RID &p_sorted_indices);
        RID acquire_binning_count_uniform_set(RenderingDevice *p_device, const RID &p_gaussian_buffer, const RID &p_sorted_indices);
        RID acquire_binning_param_uniform_set(RenderingDevice *p_device);
        RID create_binning_lighting_uniform_set(RenderingDevice *p_device, const RenderParams &p_params);
        uint64_t dispatch_tile_binning(uint32_t p_gaussian_count, RID p_buffer_uniform_set, RID p_param_uniform_set,
                RID p_lighting_uniform_set,
                RenderingDevice *p_submission_device, bool p_requires_sync);
        uint64_t dispatch_tile_binning_count(uint32_t p_gaussian_count, RID p_buffer_uniform_set, RID p_param_uniform_set,
                RID p_lighting_uniform_set,
                RenderingDevice *p_submission_device, bool p_requires_sync);
        // #2011: the tiles of the splats COUNT listed, one block per invocation, in a compute list of its own.
        void dispatch_large_splat_walk(RenderingDevice *p_device, RID p_pipeline, RID p_buffer_uniform_set, RID p_param_uniform_set,
                RID p_lighting_uniform_set);

        TileRenderer &owner;
        // Cached GPU uniform set objects.
        RID cached_binning_buffer_uniform_set;
        RID cached_binning_buffer_uniform_set_alt;
        RID cached_binning_count_uniform_set;
        RID cached_binning_count_uniform_set_alt;
        RID cached_binning_param_uniform_set;
        RenderingDevice *cached_binning_buffer_device = nullptr;
        RenderingDevice *cached_binning_count_device = nullptr;
        RenderingDevice *cached_binning_param_device = nullptr;
        // Per-call parameter tracking (varies per-frame, not covered by generation).
        RID cached_binning_gaussian_buffer;
        RID cached_binning_sorted_indices;
        RID cached_binning_count_gaussian_buffer;
        RID cached_binning_count_sorted_indices;
        // Double-buffer tracking for tile_counts (flips each frame).
        RID cached_binning_tile_counts;
        RID cached_binning_tile_counts_alt;
        RID cached_binning_count_tile_counts;
        RID cached_binning_count_tile_counts_alt;
        // Generation counter replaces 21 per-RID owner-side dependency checks.
        uint64_t cached_generation = 0;
    };

    struct TileRasterizerStage {
        explicit TileRasterizerStage(TileRenderer &p_owner) : owner(p_owner) {}

        struct RasterUniformSets {
            RID param_uniform_set;
            RID buffer_uniform_set;
            RID image_uniform_set;
        };

        bool prepare_compute_uniform_sets(RenderingDevice *p_device, const RID &p_state_uniform, const RID &p_gaussian_buffer,
                const RID &p_sorted_indices, RasterUniformSets &r_sets);
        bool prepare_fragment_uniform_sets(RenderingDevice *p_device, const RID &p_state_uniform, const RID &p_gaussian_buffer,
                const RID &p_sorted_indices, RasterUniformSets &r_sets);
        RID acquire_raster_buffer_uniform_set(RenderingDevice *p_device, const RID &p_gaussian_buffer, const RID &p_sorted_indices);
        RID acquire_raster_compute_buffer_uniform_set(RenderingDevice *p_device, const RID &p_gaussian_buffer, const RID &p_sorted_indices);
        RID acquire_raster_param_uniform_set(RenderingDevice *p_device, const RID &p_state_uniform);
        RID acquire_raster_compute_param_uniform_set(RenderingDevice *p_device, const RID &p_state_uniform);
        RID acquire_raster_image_uniform_set(RenderingDevice *p_device);
        // Per-splat scene-depth clip (slice D): resolve what set-0 binding 7 binds on
        // this device — the owner's latched scene depth when it is a valid single-layer
        // 2D texture on p_device, else a stage-owned 1x1 far-cleared fallback ("no mesh
        // anywhere"; the shader's background check turns it into no-clip).
        RID _resolve_scene_depth_binding(RenderingDevice *p_device);
        RID _ensure_scene_depth_sampler(RenderingDevice *p_device);
        RID _ensure_scene_depth_fallback(RenderingDevice *p_device);
        bool _raster_submission_valid(RenderingDevice *p_device, RID p_buffer_uniform_set, RID p_param_uniform_set) const;
        RasterDispatchResult dispatch_tile_rasterizer_compute(uint32_t p_gaussian_count, RID p_buffer_uniform_set, RID p_param_uniform_set,
                RID p_image_uniform_set, RenderingDevice *p_submission_device);
        RasterDispatchResult dispatch_tile_rasterizer(uint32_t p_gaussian_count, RID p_buffer_uniform_set, RID p_param_uniform_set,
                RenderingDevice *p_submission_device);

        TileRenderer &owner;
        // Cached GPU uniform set objects.
        RID cached_raster_buffer_uniform_set;
        RID cached_raster_param_uniform_set;
        RID cached_raster_compute_buffer_uniform_set;
        RID cached_raster_compute_param_uniform_set;
        RID cached_raster_image_uniform_set;
        RenderingDevice *cached_raster_buffer_device = nullptr;
        RenderingDevice *cached_raster_param_device = nullptr;
        RenderingDevice *cached_raster_compute_buffer_device = nullptr;
        RenderingDevice *cached_raster_compute_param_device = nullptr;
        RenderingDevice *cached_raster_image_device = nullptr;
        // Per-call parameter tracking (varies per-frame, not covered by generation).
        RID cached_raster_gaussian_buffer;
        RID cached_raster_sorted_indices;
        RID cached_raster_splat_ref_buffer;
        RID cached_raster_indirect_count_buffer;
        RID cached_raster_compute_gaussian_buffer;
        RID cached_raster_compute_sorted_indices;
        RID cached_raster_compute_splat_ref_buffer;
        RID cached_raster_compute_indirect_count_buffer;
        RID cached_state_uniform;
        RID cached_raster_compute_state_uniform;
        RID cached_raster_image_output;
        RID cached_raster_image_depth;
        RID cached_raster_image_normal;
        // Per-splat scene-depth clip (slice D): the texture RID bound at set-0 binding 7
        // per variant (part of the cache keys — an engine render-buffer reallocation is
        // invisible to descriptor_generation, so the per-call RID compare is the designed
        // invalidation), plus the stage-owned NEAREST sampler and 1x1 far-cleared
        // fallback texture (created lazily per device, freed on descriptor invalidation).
        RID cached_raster_scene_depth;
        RID cached_raster_compute_scene_depth;
        RID scene_depth_sampler;
        RenderingDevice *scene_depth_sampler_device = nullptr;
        RID scene_depth_fallback_texture;
        RenderingDevice *scene_depth_fallback_device = nullptr;
        // Generation counter replaces 17 per-RID owner-side dependency checks.
        uint64_t cached_generation = 0;
    };

    struct TileResolveStage {
        explicit TileResolveStage(TileRenderer &p_owner) : owner(p_owner) {}

        struct ResolvePushConstants {
            int32_t viewport_width = 0;
            int32_t viewport_height = 0;
            int32_t tile_size_pixels = 0;
            float feather_pixels = 0.0f;
            int32_t tiles_x = 0;
            int32_t tiles_y = 0;
            int32_t last_tile_width = 0;
            int32_t last_tile_height = 0;
            int32_t debug_visualize_tiles = 0;
            int32_t use_texel_fetch_sampling = 0;
            int32_t output_is_premultiplied = 0;
            int32_t padding1 = 0;
        };

        static_assert(sizeof(ResolvePushConstants) == 48, "ResolvePushConstants size must match tile_resolve.glsl layout");

        void destroy_resolve_textures();
        void ensure_resolve_resources(const Vector2i &p_size, RD::DataFormat p_format);
        void ensure_resolve_pipeline(RenderingDevice *p_device, RD::DataFormat p_format);
        bool ensure_resolve_sampler(RenderingDevice *p_device);
        bool ensure_shadow_sampler(RenderingDevice *p_device);
        RID create_resolve_uniform_set(RenderingDevice *p_device);
        RID create_resolve_param_uniform_set(RenderingDevice *p_device);
        // Creates the tile resolve lighting descriptor set. Contract:
        // - Binds the set=2 ABI documented by TileLightingSetABI and
        //   modules/gaussian_splatting/shaders/includes/gs_lighting_bridge.glsl.
        // - Scene/directional buffers must match Godot's std140 SceneDataBlock
        //   and DirectionalLightData layouts; omni/spot/reflection/cluster
        //   buffers must match the std430 bridge layouts.
        // - Missing or incompatible resources are replaced with zero fallbacks.
        // - Clustered lighting is enabled only when cluster metadata can produce
        //   the same 32-slice layout as Godot's ClusterBuilderRD.
        RID create_lighting_uniform_set(RenderingDevice *p_device, const RenderParams &p_params);
        bool ensure_fallback_lighting_buffers(RenderingDevice *p_device, uint64_t p_min_cluster_storage_bytes = 0);
        void free_fallback_lighting_buffers(RenderingDevice *p_device);
        ResolvePushConstants build_push_constants(const Vector2i &p_viewport, int p_tile_size, bool p_output_is_premultiplied) const;
        void dispatch_tile_resolve(const Vector2i &p_viewport, int p_tile_size, bool p_output_is_premultiplied,
                const RenderParams &p_params);

        TileRenderer &owner;
        RID resolve_sampler;
        BufferOwnership resolve_sampler_owner;
        RID shadow_sampler;
        BufferOwnership shadow_sampler_owner;
        RID fallback_scene_uniform_buffer;
        RID fallback_directional_light_buffer;
        RID fallback_omni_light_buffer;
        RID fallback_spot_light_buffer;
        RID fallback_reflection_buffer;
        RID fallback_cluster_buffer;
        RID fallback_decal_texture;
        RID fallback_reflection_texture;
        RID fallback_shadow_texture;
        RID fallback_directional_shadow_texture;
        BufferOwnership fallback_lighting_owner;
        uint64_t fallback_cluster_buffer_bytes = 0;
    };

#endif
