/**
 * @file gaussian_splat_renderer.h
 * @brief Core rendering implementation for Gaussian Splatting.
 *
 * This file contains the GaussianSplatRenderer class which manages the complete
 * GPU rendering pipeline for Gaussian splats including:
 * - Tile-based rasterization via the global composite sort pipeline
 * - GPU radix sorting for depth ordering
 * - Frustum culling and LOD
 * - Performance monitoring and debug visualization
 */

#ifndef GAUSSIAN_SPLAT_RENDERER_H
#define GAUSSIAN_SPLAT_RENDERER_H

// Scene includes not available in modules - using core Node instead
#include "../core/gaussian_splat_hlod_runtime_data.h"
#include <functional>
#include "core/math/aabb.h"
#include "core/object/object.h"
#include "core/object/ref_counted.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"
#include "core/templates/vector.h"
#include "core/string/string_name.h"
#include "core/variant/typed_array.h"
#include "core/os/mutex.h"
#include "core/os/semaphore.h"
// #include "scene/3d/node_3d.h"
// #include "scene/3d/mesh_instance_3d.h"
// #include "scene/resources/mesh.h"
// #include "scene/resources/material.h"
#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"
#include "servers/rendering_server.h"
#include "core/math/random_pcg.h" // For test data generation
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/gaussian_splat_world_submission_contract.h"
#include "../core/gs_project_settings.h"
#include "../painterly/painterly_material.h"
// TileRasterizer used to arrive through ../interfaces/painterly_renderer.h (deleted in PR-11b-2);
// the renderer facade and its orchestrators call into it, so it is included here directly.
#include "../interfaces/tile_rasterizer.h"
// Formerly reached through the removed memory-stream header (#1763); kept direct.
#include "core/object/object_id.h"
#include "core/os/thread.h"
#include "core/variant/dictionary.h"
#include "gaussian_gpu_layout.h"
#include "hlod_contract_lifecycle.h"
#include "hlod_shadow_refresh.h"
#include "hlod_route_exit.h"
#include "../core/gaussian_streaming.h"
#include "tile_renderer.h"
#include "gpu_performance_monitor.h"
#include "render_frame_context_manager.h"
#include "pipeline_feature_set.h"
#include "../lod/hierarchical_splat_structure.h"
#include "rendering_error.h"
#include "../interfaces/debug_overlay_interfaces.h"
#include "../interfaces/interactive_state_interfaces.h"
#include "../interfaces/rasterizer_interfaces.h"
#include "../interfaces/culler_interfaces.h"
#include "../interfaces/gpu_culler.h"
#include "../interfaces/gpu_sorting_pipeline_interfaces.h"
#include "../interfaces/render_thread_dispatcher.h"
#include "../interfaces/render_device_manager.h"
#include "../interfaces/renderer_interfaces.h"
#include "render_types/render_config_types.h"
#include "render_types/render_debug_types.h"
#include "render_types/render_facade_state_types.h"
#include "render_types/render_frame_types.h"
#include "render_types/render_performance_types.h"
#include "render_types/render_pipeline_io_types.h"
#include "render_types/render_state_types.h"
#include <atomic>
#include <memory>

// Forward declarations for interface implementations
class DebugOverlaySystem;
class GaussianSplatSceneDirector;
namespace gs_hlod_lod_off {
enum class Verdict;
struct CutFacts;
} // namespace gs_hlod_lod_off
class InteractiveStateManager;
class TileRasterizer;
class GPUCuller;
class OutputCompositor;
class GPUSortingPipeline;
class OverflowAutoTuner;
class RenderPipelineStages;
class RenderDeviceOrchestrator;
class RenderDebugStateOrchestrator;
class RenderDiagnosticsOrchestrator;
class RenderSortingOrchestrator;
class RenderStreamingOrchestrator;
class RenderQualityOrchestrator;
class RenderConfigOrchestrator;
class RenderInstancingOrchestrator;
class RenderResourceOrchestrator;
class RenderDataOrchestrator;
class RenderOutputOrchestrator;
class IGPUSorter;

class RendererSceneRenderRD;
class RenderDataRD;
class GsShadowBlitShaderRD;

struct InstanceAssetRegistration {
    // Full 64-bit host submission identity (the asset Node3D's ObjectID). This is
    // the collision-free key into PublishedInstanceAssetRemap::asset_to_dense_id.
    // It must NOT be truncated to 32 bits: two assets whose ObjectIDs collide in
    // the low 32 bits would otherwise resolve to the same dense atlas slot and
    // render as the same asset. The GPU-facing dense id (InstanceDataGPU::ids[0])
    // stays 32-bit because it is a sequential, collision-free index.
    uint64_t asset_id = 0;
    Ref<GaussianData> data;
    uint32_t edited_version = 0;
    bool requests_full_fidelity_runtime = false;
};

/**
 * @class GaussianSplatRenderer
 * @brief GPU rendering backend for Gaussian Splatting.
 *
 * GaussianSplatRenderer implements the complete rendering pipeline for Gaussian splats
 * using Godot's RenderingDevice API. It is designed for integration with the engine's
 * RendererSceneRenderRD and can be used standalone for viewport rendering.
 *
 * ## Pipeline Overview
 *
 * The renderer uses a global composite sort approach:
 * 1. **Frustum Cull**: GPU hierarchical culling to reject off-screen splats
 * 2. **Tile Binning**: Projects splats and counts per-tile overlaps
 * 3. **Prefix Scan**: GPU parallel scan to build per-tile ranges
 * 4. **Radix Sort**: O(n) GPU sort on composite (tile_id, depth) keys
 * 5. **Tile Rasterize**: Per-pixel Gaussian weight evaluation and alpha blending
 *
 * ## Usage
 *
 * In production scenes this is typically created and managed by
 * GaussianSplatNode3D, GaussianSplatWorld3D, or the shared scene-director
 * renderer flow. Handing data to a renderer with `set_gaussian_data()` is
 * deprecated.
 *
 * @note This class is RefCounted and should be used with Ref<GaussianSplatRenderer>.
 */
class GaussianSplatRenderer : public RefCounted, public IRenderer, public ISortResultSink, public ISortBufferHostContext {
    GDCLASS(GaussianSplatRenderer, RefCounted);

public:
    /**
     * @enum RenderMode
     * @brief Rendering mode selection for 2D/3D Gaussian types.
     */
    enum RenderMode {
        MODE_3D,
        MODE_2D,
        MODE_HYBRID
    };

    /**
     * @enum InteractiveState
     * @brief Visual feedback states for editor selection/hover.
     */
    enum InteractiveState {
        STATE_NORMAL = 0,
        STATE_HOVERED = 1,
        STATE_SELECTED = 2,
        STATE_DISABLED = 3
    };

    /**
     * @enum DebugPreviewMode
     * @brief Debug visualization modes for development and troubleshooting.
     */
    enum DebugPreviewMode {
        DEBUG_PREVIEW_OFF = 0,
        DEBUG_PREVIEW_WIREFRAME,
        DEBUG_PREVIEW_POINTS,
        DEBUG_PREVIEW_DEPTH,
        DEBUG_PREVIEW_HEATMAP,
        DEBUG_PREVIEW_RUNTIME_MODIFICATIONS
    };
    using StaticChunk = ::StaticChunk;

private:
    friend struct FrameSyncGuard;

    // Phase 15: _push_texture_trace removed (dead code)
    void _push_cross_device_operation(const String &p_context, RenderingDevice *p_source, RenderingDevice *p_target);
    Dictionary _build_device_capability_report() const;
    // _check_dual_state_sync removed: it was a documented canonical-vs-derived state
    // guardrail but never validated anything (no-op). See the .cpp deletion note.

public:
    // State types (public for orchestrator access)
    using IndexDomain = GaussianRenderState::IndexDomain;
    using SceneState = GaussianRenderState::SceneState;
    using StreamingState = GaussianRenderState::StreamingState;
    using SortingState = GaussianRenderState::SortingState;
    using CullStageOutput = GaussianRenderState::CullStageOutput;
    using SortStageSummary = GaussianRenderState::SortStageSummary;

    // Phase 8: Legacy frustum cull buffers removed - now managed by GPUCuller interface
    // Phase 8: Resource tracking HashMaps removed - now managed by RenderDeviceManager

    // Extracted pipeline I/O types (ISSUE-029)
    using RenderFallbackReason = GaussianRenderPipeline::RenderFallbackReason;
    using StageResult = GaussianRenderPipeline::StageResult;
    using StageIO = GaussianRenderPipeline::StageIO;
    using SortStageOutput = GaussianRenderPipeline::SortStageOutput;
    using SplatDataSource = GaussianRenderPipeline::SplatDataSource;
    using InstanceBackendPolicy = GaussianRenderPipeline::InstanceBackendPolicy;
    using RenderRouteBackend = GaussianRenderPipeline::RenderRouteBackend;
    using RenderRouteDecision = GaussianRenderPipeline::RenderRouteDecision;
    using InstancePipelineBuffers = GaussianRenderPipeline::InstancePipelineBuffers;
    using PublishedInstanceAssetRemap = GaussianRenderPipeline::PublishedInstanceAssetRemap;
    using RenderFrameSnapshot = GaussianRenderPipeline::RenderFrameSnapshot;
    using DataSourcePlan = GaussianRenderPipeline::DataSourcePlan;
    using RasterStageOutput = GaussianRenderPipeline::RasterStageOutput;

    // Extracted performance types (ISSUE-029)
    using PerformanceSettings = GaussianRenderPerformance::PerformanceSettings;
    using SortFrameMetrics = GaussianRenderPerformance::SortFrameMetrics;
    using PerformanceMetrics = GaussianRenderPerformance::PerformanceMetrics;
    using PerformanceState = GaussianRenderPerformance::PerformanceState;

    struct RuntimeFidelityPolicy {
        int requested_route_policy = gs::settings::GS_ROUTE_STREAMING;
        String requested_route_policy_source = "default_fallback";
        bool prefer_resident_backend = false;
        String backend_preference_reason = "requested_streaming_policy";
        bool preserve_source_fidelity = false;
        uint32_t runtime_budget_splats = 0;
    };

    struct FrameBackendPlan {
        RuntimeFidelityPolicy runtime_policy;
        bool streaming_requested = false;
        bool prefer_resident_backend = false;
        bool streaming_ready = false;
        bool should_attempt_streaming_bootstrap = false;
        // True when an active gsplatworld submission owns this renderer's
        // streaming path.
        bool has_active_world_submission = false;
        // Non-empty when the world carries an HLOD snapshot and the runtime cut is enabled but this frame's route is
        // the chunk-streaming backend, which never runs the HLOD publisher. Surfaced as hlod_reason.
        String hlod_route_reason;
        String resident_backend_reason = "requested_streaming_policy";
        String streaming_backend_reason = "requested_streaming_policy";
        String streaming_contract_ready_reason = "streaming_contract_published";
        String streaming_not_ready_fallback_reason = "streaming_frame_not_ready_fallback";
        String streaming_unavailable_fallback_reason = "streaming_unavailable_fallback";
    };

    // Defined in core/ so the scene director's headers can name them without this header.
    using WorldSubmissionContract = GaussianSplatWorldSubmissionContract;
    using WorldSubmissionRuntimeStateSnapshot = GaussianSplatWorldSubmissionRuntimeStateSnapshot;

    // Rendering state
    using FrameState = RenderFrameContextManager::FrameState;
    using ViewState = RenderFrameContextManager::ViewState;
    RenderFrameContextManager frame_context_manager;


public:
    // Extracted types (ISSUE-029 Phase 2)
    using ErrorRecoveryStateMachine = GaussianRenderFrame::ErrorRecoveryStateMachine;
    using RuntimeErrorStatistics = GaussianRenderFrame::RuntimeErrorStatistics;
    using TextureTraceEntry = GaussianRenderFrame::TextureTraceEntry;
    using CrossDeviceOperation = GaussianRenderFrame::CrossDeviceOperation;
    using FrameTimingSample = GaussianRenderFrame::FrameTimingSample;
    using DiagnosticsState = GaussianRenderFrame::DiagnosticsState;
    using JacobianDebugConfig = GaussianRenderDebug::JacobianDebugConfig;
    using SplatAuditSummary = GaussianRenderDebug::SplatAuditSummary;
    using RenderFramePlan = GaussianRenderPipeline::RenderFramePlan;
    using StageMetrics = GaussianRenderPipeline::StageMetrics;
    using PipelineEvent = GaussianRenderPipeline::PipelineEvent;
    using RenderConfig = GaussianRenderConfig::RenderConfig<RenderMode>;
    using CullingConfig = GaussianRenderConfig::CullingConfig;
    using PainterlyConfig = GaussianRenderConfig::PainterlyConfig;
    using StateUniformData = GaussianRenderConfig::StateUniformData;
    using InteractiveStateConfig = GaussianRenderConfig::InteractiveStateConfig<InteractiveState>;
    using DebugConfig = GaussianRenderDebug::DebugConfig;
    using DebugState = GaussianRenderDebug::DebugState<DebugPreviewMode, StageMetrics, PipelineEvent>;
    using DeviceState = GaussianRenderFacadeState::DeviceState;
    using ResourceState = GaussianRenderFacadeState::ResourceState;
    using TestDataState = GaussianRenderFacadeState::TestDataState;
    using TileRendererState = GaussianRenderFacadeState::TileRendererState;
    using SubsystemState = GaussianRenderFacadeState::SubsystemState;
    using ShadowBlitState = GaussianRenderFacadeState::ShadowBlitState;

    enum class RenderPassKind : uint8_t {
        MAIN_VIEW = 0,
        SHADOW_MAP = 1,
    };

    enum class ShadowRenderFailureReason : uint8_t {
        NONE = 0,
        INVALID_ATLAS_RECT,
        NO_RENDERING_DEVICE,
        // Fail closed (#1089, #1095): this pass rasterized no splat into a depth
        // target of the atlas-rect size, so it writes nothing to the shadow map.
        NO_CASTER_RASTERED,
        // One-route PR-2: the renderer does not own an HLOD shadow route. There is no canonical
        // shadow pass; the pass writes nothing and reports SHADOW_SKIP_ROUTE_NOT_HLOD:<cause>.
        ROUTE_NOT_HLOD,
    };

    struct ShadowRenderResult {
        RenderPassKind pass_kind = RenderPassKind::SHADOW_MAP;
        uint64_t server_frame = 0; // Accounting reset key; shadow passes never advance the RS frame.
        uint64_t renderer_frame = 0;
        uint64_t light_id = 0; // Scene instance RID (Light3D.get_instance()). Zero is excluded from per-light stats.
        gs_shadow_caster::LightPassInfo light_pass;
        gs_shadow_caster::Refusal hlod_refusal = gs_shadow_caster::Refusal::NONE;
        bool success = false;
        ShadowRenderFailureReason failure_reason = ShadowRenderFailureReason::NONE;
        String route_label;
        // ROUTE_NOT_HLOD only: the cause, a key of _hlod_shadow_route_refusal().
        const char *route_refusal = nullptr;
        Rect2i atlas_rect;
        bool blit_attempted = false;
        // What this pass itself rasterized, as reported by its own raster stage.
        // HLOD: the plan's count, which a per-view list narrows to its own records (PR-3); also used by FrameStats.
        uint64_t rastered_splat_count = 0;
        bool proven_empty = false; // HLOD view list proved the face empty (gs_shadow_caster::PassPlan::proven_empty).
        Size2i depth_size;
    };

    // Stage types exposed for RenderPipelineStages and orchestrators
    class IFrameStateView;
    class IFrameMutationAccess;

    struct RenderFrameContext {
        RenderPassKind pass_kind = RenderPassKind::MAIN_VIEW;
        uint64_t frame_id = 0;
        RenderDataRD *render_data = nullptr;
        RenderSceneBuffersRD *render_buffers = nullptr;
        RID render_target;
        Transform3D world_to_camera_transform;
        Projection projection;
        Projection cull_projection; // apply_flip_y()-corrected projection for culling (no jitter, no depth remap).
        // GPU projection uploaded to the splat pipeline: flip_y plus the engine's
        // taa_jitter, and deliberately NOT the engine depth correction (the gaussian
        // pipeline carries linear view-space depth). Built by
        // GaussianSplatRenderer::build_render_projection(). Until #929 this comment
        // claimed a jitter correction the code never applied.
        Projection render_projection;
        Size2i viewport_size;
        RD::DataFormat viewport_format = RD::DATA_FORMAT_MAX;
        bool defer_commit = false;
        bool painterly_enabled = false;
        StageMetrics *metrics = nullptr;
        const IFrameStateView *state_view = nullptr;
        IFrameMutationAccess *mutation_access = nullptr;
        RenderFrameSnapshot snapshot;
        struct FrameDeps {
            // -- Required: must be non-null for any render path ---------------
            RenderingDevice *rendering_device = nullptr;
            SceneState *scene_state = nullptr;
            ResourceState *resource_state = nullptr;
            FrameState *frame_state = nullptr;
            PerformanceState *performance_state = nullptr;
            DebugState *debug_state = nullptr;
            SubsystemState *subsystem_state = nullptr;
            RenderConfig *render_config = nullptr;
            const PipelineFeatureSet *pipeline_features = nullptr;

            // -- Required for sort/raster/composite ---------------------------
            GPUSortingPipeline *sorting_pipeline = nullptr;
            SortingState *sorting_state = nullptr;
            StreamingState *streaming_state = nullptr;
            OutputCompositor *output_compositor = nullptr;
            GPUCuller *gpu_culler = nullptr;
            const RenderFramePlan *frame_plan = nullptr; // Set before render_sorted_splats_with_context().

            // -- Optional: null disables the corresponding feature ------------
            JacobianDebugConfig *jacobian_debug = nullptr;

            /// Validate that all critical pointers are populated.
            /// Call at render-path entry points; returns false and logs the
            /// first null field on failure.
            bool validate() const {
                ERR_FAIL_NULL_V_MSG(rendering_device, false, "FrameDeps: rendering_device is null");
                ERR_FAIL_NULL_V_MSG(scene_state, false, "FrameDeps: scene_state is null");
                ERR_FAIL_NULL_V_MSG(resource_state, false, "FrameDeps: resource_state is null");
                ERR_FAIL_NULL_V_MSG(frame_state, false, "FrameDeps: frame_state is null");
                ERR_FAIL_NULL_V_MSG(performance_state, false, "FrameDeps: performance_state is null");
                ERR_FAIL_NULL_V_MSG(debug_state, false, "FrameDeps: debug_state is null");
                ERR_FAIL_NULL_V_MSG(subsystem_state, false, "FrameDeps: subsystem_state is null");
                ERR_FAIL_NULL_V_MSG(render_config, false, "FrameDeps: render_config is null");
                ERR_FAIL_NULL_V_MSG(pipeline_features, false, "FrameDeps: pipeline_features is null");
                ERR_FAIL_NULL_V_MSG(sorting_pipeline, false, "FrameDeps: sorting_pipeline is null");
                ERR_FAIL_NULL_V_MSG(sorting_state, false, "FrameDeps: sorting_state is null");
                ERR_FAIL_NULL_V_MSG(streaming_state, false, "FrameDeps: streaming_state is null");
                ERR_FAIL_NULL_V_MSG(output_compositor, false, "FrameDeps: output_compositor is null");
                ERR_FAIL_NULL_V_MSG(gpu_culler, false, "FrameDeps: gpu_culler is null");
                // frame_plan validated separately (set later in some paths).
                // NOTE: frame_plan is a borrowed pointer to a stack local owned by the caller
                // scope (see render_pipeline_stages.cpp / render_instancing_orchestrator.cpp).
                // Consumers must not store or defer it past the originating scope.
                // jacobian_debug is optional.
                return true;
            }
        } deps;
    };

    class IFrameStateView {
    public:
        virtual ~IFrameStateView() = default;

        virtual OutputCompositor *get_output_compositor() const = 0;
        virtual GPUCuller *get_gpu_culler() const = 0;
        virtual GPUSortingPipeline *get_sorting_pipeline() const = 0;
        virtual RenderingDevice *get_rendering_device() const = 0;

        virtual const SceneState &get_scene_state() const = 0;
        virtual const StreamingState &get_streaming_state() const = 0;
        virtual const DebugState &get_debug_state_view() const = 0;
        virtual const SortingState &get_sorting_state_view() const = 0;
        virtual const RenderConfig &get_render_config_view() const = 0;
        virtual const JacobianDebugConfig &get_jacobian_debug_view() const = 0;
        virtual const ResourceState &get_resource_state_view() const = 0;
        virtual const FrameState &get_frame_state_view() const = 0;
        virtual const PerformanceState &get_performance_state_view() const = 0;
        virtual const SubsystemState &get_subsystem_state_view() const = 0;
        virtual const PipelineFeatureSet *get_pipeline_features() const = 0;
        virtual const RenderFramePlan *get_frame_plan() const = 0;
    };

    class IFrameMutationAccess {
    public:
        virtual ~IFrameMutationAccess() = default;

        virtual SortingState &get_sorting_state_mut() = 0;
        virtual StreamingState &get_streaming_state_mut() = 0;
        virtual DebugState &get_debug_state_mut() = 0;
        virtual RenderConfig &get_render_config_mut() = 0;
        virtual ResourceState &get_resource_state_mut() = 0;
        virtual FrameState &get_frame_state_mut() = 0;
        virtual PerformanceState &get_performance_state_mut() = 0;
        virtual SubsystemState &get_subsystem_state_mut() = 0;
    };

    class FrameStateProvider : public IFrameStateView, public IFrameMutationAccess {
        const GaussianSplatRenderer *renderer_view = nullptr;
        GaussianSplatRenderer *renderer_mut = nullptr;
        const RenderFrameContext::FrameDeps *deps = nullptr;

    public:
        FrameStateProvider(GaussianSplatRenderer *p_renderer, const RenderFrameContext::FrameDeps *p_deps = nullptr);
        FrameStateProvider(const GaussianSplatRenderer *p_renderer, const RenderFrameContext::FrameDeps *p_deps = nullptr);

        OutputCompositor *get_output_compositor() const override;
        GPUCuller *get_gpu_culler() const override;
        GPUSortingPipeline *get_sorting_pipeline() const override;
        RenderingDevice *get_rendering_device() const override;

        const SceneState &get_scene_state() const override;
        const StreamingState &get_streaming_state() const override;
        const DebugState &get_debug_state_view() const override;
        const SortingState &get_sorting_state_view() const override;
        const RenderConfig &get_render_config_view() const override;
        const JacobianDebugConfig &get_jacobian_debug_view() const override;
        const ResourceState &get_resource_state_view() const override;
        const FrameState &get_frame_state_view() const override;
        const PerformanceState &get_performance_state_view() const override;
        const SubsystemState &get_subsystem_state_view() const override;
        SortingState &get_sorting_state_mut() override;
        StreamingState &get_streaming_state_mut() override;
        DebugState &get_debug_state_mut() override;
        RenderConfig &get_render_config_mut() override;
        ResourceState &get_resource_state_mut() override;
        FrameState &get_frame_state_mut() override;
        PerformanceState &get_performance_state_mut() override;
        SubsystemState &get_subsystem_state_mut() override;
        const PipelineFeatureSet *get_pipeline_features() const override;
        const RenderFramePlan *get_frame_plan() const override;
    };

    struct CullStageInput {
        uint64_t frame_id = 0;
        Transform3D world_to_camera_transform;
        Projection projection;
        Size2i viewport_size;
        StageMetrics *metrics = nullptr;
        const IFrameStateView *state_view = nullptr;
    };

    struct SortStageInput {
        uint64_t frame_id = 0;
        Transform3D world_to_camera_transform;
        uint32_t input_count = 0;
        StageMetrics *metrics = nullptr;
        const IFrameStateView *state_view = nullptr;
        IndexDomain input_domain = IndexDomain::UNKNOWN;
    };

    static Error get_active_data_source(const SceneState &p_scene_state,
            const StreamingState &p_streaming_state,
            const SortingState &p_sorting_state,
            const InstancePipelineBuffers *p_instance_buffers,
            InstanceBackendPolicy p_instance_backend_policy,
            const ResourceState &p_resource_state,
            const SubsystemState &p_subsystem_state,
            SplatDataSource &r_source,
            String &r_error);

    static DataSourcePlan build_data_source_plan(const SceneState &p_scene_state,
            const StreamingState &p_streaming_state,
            const SortingState &p_sorting_state,
            const InstancePipelineBuffers *p_instance_buffers,
            InstanceBackendPolicy p_instance_backend_policy,
            const ResourceState &p_resource_state,
            const SubsystemState &p_subsystem_state);
    static void apply_data_source_plan(const DataSourcePlan &p_plan, PerformanceMetrics &p_metrics,
            const ResourceState &p_resource_state);

    static RenderFramePlan build_frame_plan(const SceneState &p_scene_state,
            const StreamingState &p_streaming_state,
            const SortingState &p_sorting_state,
            const InstancePipelineBuffers *p_instance_buffers,
            InstanceBackendPolicy p_instance_backend_policy,
            const ResourceState &p_resource_state,
            const SubsystemState &p_subsystem_state,
            const PipelineFeatureSet *p_pipeline_features,
            bool p_has_render_data,
            const String &p_cull_skip_reason,
            const String &p_sort_skip_reason,
            RenderFallbackReason p_cull_skip_reason_code,
            RenderFallbackReason p_sort_skip_reason_code,
            bool p_set_skip_metrics,
            bool p_clear_cull_state_on_skip,
            // #351: authoritative per-frame route decision produced at the selection
            // site; consumed verbatim when valid (see RenderPipelineStages::build_frame_plan).
            const RenderRouteDecision *p_authoritative_route_decision = nullptr);

    struct RasterStageInput {
        uint64_t frame_id = 0;
        RenderDataRD *render_data = nullptr;
        Transform3D world_to_camera_transform;
        Projection projection;
        Projection render_projection;
        Size2i viewport_size;
        RD::DataFormat viewport_format = RD::DATA_FORMAT_MAX;
        uint32_t sorted_splat_count = 0;
        uint64_t content_generation = 0;
        uint64_t cull_config_signature = 0;
        uint64_t color_grading_signature = 0;
        uint64_t lighting_signature = 0;
        // RenderPipelineStages::compute_raster_params_signature() (#1162).
        uint64_t raster_params_signature = 0;
        float sort_time_ms = 0.0f;
        IndexDomain sorted_index_domain = IndexDomain::UNKNOWN;
        StageMetrics *metrics = nullptr;
        const IFrameStateView *state_view = nullptr;
        IFrameMutationAccess *mutation_access = nullptr;
    };

    struct CompositeStageInput {
        uint64_t frame_id = 0;
        RenderDataRD *render_data = nullptr;
        RenderSceneBuffersRD *render_buffers = nullptr;
        RID render_target;
        Size2i viewport_size;
        bool defer_commit = false;
        RasterStageOutput raster_output;
        StageMetrics *metrics = nullptr;
        const IFrameStateView *state_view = nullptr;
    };

public:
    PerformanceState performance_state;
    TestDataState test_data_state;

    // Tile-based renderer
    TileRendererState tile_renderer_state;

    void _update_tile_renderer_output_tracking(const RID &p_color_output, RenderingDevice *p_color_device,
            const RID &p_depth_output, RenderingDevice *p_depth_device);
    void _forget_tile_renderer_outputs();
    void _warn_tile_depth_copy_incompatible();

    // Modular interface subsystems (Phase 8 migration)
    // These will gradually replace the inline debug/interactive state management
    SubsystemState subsystem_state;

    // #392 / Codex PR #419 Finding 1: process-static snapshot of the most
    // recent renderer teardown's RDM last-shutdown owned/tracked RID counts.
    // Populated in _teardown_resources() right before the per-instance RDM is
    // unref()'d; read by the lifetime fixture's static test accessors after
    // the renderer is destroyed. Test-only instrumentation: no production code
    // reads these. Not atomic — lifetime scenarios run single-threaded under
    // the --gs-gpu-test doctest runner.
    static bool test_last_teardown_rdm_counts_valid;
    static uint32_t test_last_teardown_rdm_owned_count;
    static uint32_t test_last_teardown_rdm_tracked_count;

    std::unique_ptr<RenderPipelineStages> pipeline_stages;
    std::unique_ptr<RenderDeviceOrchestrator> device_orchestrator;
    std::unique_ptr<RenderDebugStateOrchestrator> debug_state_orchestrator;
    std::unique_ptr<RenderDiagnosticsOrchestrator> diagnostics_orchestrator;
    std::unique_ptr<RenderSortingOrchestrator> sorting_orchestrator;
    std::unique_ptr<RenderStreamingOrchestrator> streaming_orchestrator;
    std::unique_ptr<RenderQualityOrchestrator> quality_orchestrator;
    std::unique_ptr<RenderConfigOrchestrator> config_orchestrator;
    std::unique_ptr<RenderInstancingOrchestrator> instancing_orchestrator;
    std::unique_ptr<RenderResourceOrchestrator> resource_orchestrator;
    std::unique_ptr<RenderDataOrchestrator> data_orchestrator;
    std::unique_ptr<RenderOutputOrchestrator> output_orchestrator;
    std::unique_ptr<IRenderThreadDispatcher> render_thread_dispatcher;
    std::atomic<bool> teardown_resources_started{false};
    // Main-thread hint -> render thread. A generation coalesces hints without
    // losing one arriving during a measurement or an empty/failed frame.
    std::atomic<uint64_t> camera_cut_hint_generation{0};

    InstancePipelineBuffers instance_pipeline_buffers;
    PublishedInstanceAssetRemap instance_asset_remap;
    bool instance_pipeline_buffers_valid = false;
    InstanceBackendPolicy instance_backend_policy = InstanceBackendPolicy::NONE;
    // Authoritative per-frame route decision (#351). Reset at the top of each
    // render_scene_instance frame and populated once at the selected route branch.
    RenderRouteDecision authoritative_route_decision;
    String instance_contract_shape = "none";
    uint64_t instance_contract_source_generation = 0;
    bool world_submission_contract_active = false;
    bool world_submission_has_residency_hint = false;
    int32_t world_submission_residency_hint = 0;
    int cached_streaming_route_policy = gs::settings::GS_ROUTE_STREAMING;
    String cached_streaming_route_policy_source = "default_fallback";
    bool cached_streaming_route_policy_dirty = true;
    // Guards the route-policy cache fields above: settings_changed marks them dirty on
    // the main thread while the render/stats paths refresh + read them, so every access
    // (mark / refresh / snapshot) goes through this mutex. The String must be copied out
    // under the lock — never returned by reference across threads.
    mutable Mutex route_policy_cache_mutex;
    PipelineFeatureSet pipeline_features_effective;
    String pipeline_features_warning_cache;

    JacobianDebugConfig jacobian_debug;

    void _invalidate_static_chunk_caches(bool p_free_rids);
    bool _try_reuse_instance_sort_cache(const Transform3D &p_world_to_camera_transform, uint64_t p_content_generation,
            uint32_t p_max_visible_splats, uint32_t p_visible_chunk_count, uint32_t &r_sorted_count);
    void _update_instance_sort_cache(const Transform3D &p_world_to_camera_transform, uint64_t p_content_generation,
            uint32_t p_max_visible_splats, uint32_t p_visible_chunk_count, uint32_t p_sorted_count);

    // Phase 15: _copy_final_output_compute removed (dead code)

    // Removed: _generate_test_splats (dead code)
    Error _update_gpu_buffers_with_real_data(); // Replace test data with real PLY data
    void _create_gpu_resources_safe();
    RenderingDevice *_get_submission_device();
    RenderingDevice *_peek_submission_device() const;
    bool _dispatch_call_on_render_thread_blocking(const Callable &p_callable, bool *r_dispatched = nullptr,
            bool p_allow_timeout = true, uint64_t *r_request_id = nullptr);
    void _notify_render_thread_dispatch_completed(uint64_t p_request_id);
    void _initialize_on_render_thread(uint64_t p_request_id);
    void _teardown_resources();
    void _teardown_on_render_thread(uint64_t p_request_id);
    // The contract of a world is applied, restored and cleared as a whole on the render thread, whoever asks: the device frees
    // nothing for another thread, and no frame begins in the middle (#1858). One queue for each renderer, and only
    // _run_contracts() takes from it, on the render thread and in the order of the calls. Whoever is on that thread already
    // runs what waits first, then its own. Everybody else waits for its own call and may hold no lock that the render thread
    // needs: see the lock order at GaussianSplatSceneDirector::world_mutex. When the time limit passes before the call has
    // begun, p_may_refuse takes it back and returns ERR_BUSY; otherwise it comes later, in its place. So p_work must own
    // what it uses.
    Error _run_contract_on_render_thread(std::function<Error()> p_work, bool p_may_refuse);
    void _run_contracts();
    bool has_unfinished_contract() const; // One that its caller did not wait for is still to come, or runs just now.
    struct ContractCall {
        std::function<Error()> work;
        Error result = OK;
        std::atomic<bool> done{ false };
    };
    mutable Mutex contract_calls_mutex;
    LocalVector<std::shared_ptr<ContractCall>> contract_calls;
    int contracts_running = 0; // Protected by contract_calls_mutex, like the calls.
    Error _restore_world_submission_runtime_state(const WorldSubmissionRuntimeStateSnapshot &p_snapshot);
    Error _apply_world_submission_contract(const WorldSubmissionContract &p_contract);
    void _clear_world_submission_contract();
    void _release_resident_contract_buffers();
#ifdef TESTS_ENABLED
    void _test_dispatch_noop_callback(uint64_t p_request_id);
    // Each queued Callable retains this request independently of the renderer.
    // The box holds no renderer, device or Callable reference, so there is no cycle.
    class HlodPublicationObservation : public RefCounted {
        GDCLASS(HlodPublicationObservation, RefCounted);
        static void _bind_methods() {}
        void _fail_locked(const String &p_error);
        static void _readback(const Vector<uint8_t> &p_bytes, const Ref<HlodPublicationObservation> &p_observation,
                int64_t p_request_id, int p_slot, int64_t p_device_id);
    public:
        Mutex mutex;
        uint64_t request_id = 0;
        uint64_t device_id = 0;
        uint64_t expected_bytes[4] = {};
        uint32_t received_mask = 0;
        bool complete = false;
        bool failed = false;
        bool cancelled = false;
        Dictionary result;
        void cancel();
        void fail(const String &p_error);
        static Callable make_callback(const Ref<HlodPublicationObservation> &p_observation, int p_slot);
    };
    Ref<HlodPublicationObservation> test_hlod_observation;
    uint64_t test_hlod_observation_serial = 0;
    void _test_cancel_hlod_publication_observation();
#endif
    // p_request_id comes FIRST: see the argument-order contract on
    // IRenderThreadDispatcher::dispatch_call_on_render_thread_blocking().
    void _set_max_splats_on_render_thread(uint64_t p_request_id, int p_count);
    void _set_quality_preset_on_render_thread(uint64_t p_request_id, const String &p_preset);
    void _set_lod_enabled_on_render_thread(uint64_t p_request_id, bool p_enabled);
    // PR-11a-3c2 (plan section 2.2, C-M4/P-m11): the last max_splats value the render thread refused (0: none) and whether
    // switching LOD off was refused, read on the main thread before dispatching: GaussianSplatNode3D re-applies its settings
    // every frame, and a refused value must not cost a blocking render-thread round each time. Cleared when the world, its
    // objects or the reserve change (clear_max_splats_refusal_latch).
    std::atomic<int> last_refused_max_splats{ 0 };
    std::atomic<bool> last_refused_lod_off{ false };
    std::atomic<bool> unsaved_hlod_edits{ false }; // publish_unsaved_hlod_edits(); no lock.
    void _set_gaussian_data_on_render_thread(uint64_t p_request_id, const Ref<::GaussianData> &p_data);
    void _set_file_backed_payload_source_on_render_thread(uint64_t p_request_id, const Ref<ChunkPayloadSource> &p_source);
    void _force_sort_for_view_on_render_thread(uint64_t p_request_id, const Transform3D &p_world_to_camera_transform);
    RenderingDevice *_acquire_rendering_device();
    RenderingDevice *_get_main_rendering_device() const;
    bool _ensure_rendering_device(const char *p_context);
    bool _ensure_submission_device(const char *p_context);

    void _safe_submit_sync(RenderingDevice *p_device);
    void _track_resource_owner(const RID &p_rid, RenderingDevice *p_device, bool p_owned = true, const char *p_label = nullptr);
    RenderingDevice *_get_resource_owner(const RID &p_rid, RenderingDevice *p_fallback) const;
    RID _get_viewport_color_target(RenderSceneBuffersRD *p_render_buffers);
    RenderingDevice *_acquire_submission_device_for(RenderingDevice *p_device,
            GaussianSplatManager::ScopedSubmissionLock &r_lock) const;
    RenderingDevice *get_texture_owner_device(const RID &p_texture) const;
    RD::TextureFormat _get_texture_format(RenderingDevice *p_device, RID p_texture) const;
    void _set_manual_viewport_format(RD::DataFormat p_format, const char *p_context);
    void _set_active_viewport_format(RD::DataFormat p_format, const char *p_context);
    void _free_owned_resource(RenderingDevice *p_fallback_device, RID &p_rid);
    // Removed: _upload_test_splats_to_gpu (dead code)
    // Removed: _flush_depth_submission (dead code)
    void _update_gpu_pass_metrics_from_tile_renderer();
    void _prepare_render_frame_context(RenderDataRD *p_render_data, const Transform3D &p_world_to_camera_transform,
            const Projection &p_projection, const Projection &p_render_projection, bool p_defer_render_buffers_commit,
            RenderFrameContext &r_context);
    void _run_pipeline_entry(const RenderFrameContext &p_frame_context,
            bool p_has_render_data, const String &p_cull_skip_reason, const String &p_sort_skip_reason,
            RenderFallbackReason p_cull_skip_reason_code, RenderFallbackReason p_sort_skip_reason_code,
            bool p_set_skip_metrics, bool p_clear_cull_state_on_skip);
    void _run_cull_sort_pipeline_frame(RenderDataRD *p_render_data, const Transform3D &p_world_to_camera_transform,
            const Projection &p_projection, const Projection &p_render_projection, RenderSceneBuffersRD *p_render_buffers,
            bool p_has_render_data, const String &p_cull_skip_reason, const String &p_sort_skip_reason,
            RenderFallbackReason p_cull_skip_reason_code, RenderFallbackReason p_sort_skip_reason_code,
            bool p_set_skip_metrics, bool p_clear_cull_state_on_skip);
    void _set_route_policy_diagnostics(int p_requested_route_policy, const char *p_policy_source);
    void _mark_streaming_route_policy_dirty();
    void _refresh_streaming_route_policy_cache();
    void _refresh_streaming_route_policy_cache_locked(); // assumes route_policy_cache_mutex is held
    void _snapshot_streaming_route_policy(int &r_policy, String &r_source);
    void _set_instance_backend_diagnostics(InstanceBackendPolicy p_backend_policy, const String &p_reason,
            bool p_contract_ready, const String &p_contract_shape = "atlas_emulation");
    bool _publish_resident_direct_data_contract(String *r_reason = nullptr);
    bool _try_render_resident_frame(RenderDataRD *p_render_data, const Transform3D &p_world_to_camera_transform,
            const Projection &p_projection, const Projection &p_render_projection,
            RenderSceneBuffersRD *p_render_buffers,
            String *r_reason = nullptr);
    void _render_resident_frame(RenderDataRD *p_render_data, const Transform3D &p_world_to_camera_transform,
            const Projection &p_projection, const Projection &p_render_projection,
            RenderSceneBuffersRD *p_render_buffers);
    // Ends a render_scene_instance() frame that renders nothing: zero visible
    // count and timings, clear cull outputs and per-frame render state, store
    // p_stage_metrics, and close the streaming frames. Shared by the no-device
    // and the unsupported-view-count (#1160) early exits.
    void _finish_skipped_scene_instance_frame(const StageMetrics &p_stage_metrics);

    /**
     * @brief Number of views the engine is rendering this frame (#1160).
     *
     * The larger of the render buffers' view count (the layer count of the
     * target the composite writes) and the scene data's view count; 1 when
     * neither is available (manual render_for_view(), shadow passes). The
     * splat pipeline renders exactly one view: for a multiview (XR/stereo)
     * viewport `scene_data->cam_projection` is the engine's COMBINED frustum
     * and the target is a 2-layer array the composite cannot address, so
     * render_scene_instance() refuses any value other than 1.
     */
    static uint32_t get_render_view_count(const RenderDataRD *p_render_data);
    SortStageSummary sort_gaussians_for_view(const Transform3D &p_world_to_camera_transform,
            IndexDomain p_input_domain = IndexDomain::UNKNOWN);
    void render_sorted_splats(RenderDataRD *p_render_data, const Transform3D &p_world_to_camera_transform,
            const Projection &p_projection, const Projection &p_render_projection,
            bool p_defer_render_buffers_commit = false);
    void render_instanced(RenderDataRD *p_render_data, const GaussianSplatManager::SharedDynamicAssetHandle &p_handle,
            const Transform3D &p_world_to_camera_transform, const Projection &p_projection, const Projection &p_render_projection,
            const LocalVector<Transform3D> &p_instance_transforms);
    CullStageOutput _cull_for_view(const Transform3D &p_world_to_camera_transform, const Projection &p_projection, const Size2i &p_viewport_size);
    void _synchronize_tile_submission(RenderingDevice *p_device, const char *p_context);

    // Only the TESTS_ENABLED forcing control of render_shadow_depth_map() writes through the blit (one-route PR-2 deleted
    // the canonical shadow pass that used it); it goes with that control.
    ShadowBlitState shadow_blit_state;
    ShadowRenderResult last_shadow_render_result;
    String shadow_route_not_hlod_warned; // Render thread only: the cause last warned about.

    bool _ensure_shadow_blit_resources(RenderingDevice *p_device);
    bool _blit_shadow_depth(RID p_source_depth, RID p_shadow_fb, const Rect2i &p_atlas_rect, bool p_flip_y);
    bool _finish_shadow_render_result(const ShadowRenderResult &p_result);
    // Splat shadow casters on the HLOD route (#1095, #1163; renderer/hlod_shadow_caster_plan.h). An HLOD world owner never
    // enters the color pipeline for a light view: the pass draws the last active main view's draw list or refuses.
    bool _is_hlod_shadow_route_owner() const { return _hlod_shadow_route_refusal() == nullptr; }
    // Why this renderer does not own the HLOD shadow route (nullptr: it does). Every key has a row in
    // docs/reference/hlod_refusal_owners.json (tests/ci/test_hlod_refusal_table.py derives them from this body).
    const char *_hlod_shadow_route_refusal() const;
    bool _render_hlod_shadow_casters(const Projection &p_light_projection, const Transform3D &p_light_transform,
            const Rect2i &p_atlas_rect, RID p_shadow_framebuffer, bool p_flip_y, bool p_offscreen_only,
            ShadowRenderResult &r_result);
    std::unique_ptr<class GsSplatShadowCaster> splat_shadow_caster;
    RID shadow_scenario;
    static const char *_shadow_failure_reason_label(ShadowRenderFailureReason p_reason);


    // Interactive state system methods
    void _release_shared_dynamic_asset();

protected:
    static void _bind_methods();
    void _notification(int p_what);

public:
    /**
     * @brief Constructs a new renderer instance.
     * @param p_device Optional RenderingDevice to use. If nullptr, the default device is used.
     */
    GaussianSplatRenderer(RenderingDevice *p_device = nullptr);
    ~GaussianSplatRenderer();

    /// @name Internal State Access
    /// @brief Accessors for subsystem orchestrators (internal use).
    /// @{
    SceneState &get_scene_state();
    const SceneState &get_scene_state() const;
    PerformanceSettings &get_performance_settings();
    const PerformanceSettings &get_performance_settings() const;
    FrameState &get_frame_state() { return frame_context_manager.get_frame_state(); }
    const FrameState &get_frame_state() const { return frame_context_manager.get_frame_state(); }
    PerformanceState &get_performance_state() { return performance_state; }
    const PerformanceState &get_performance_state() const { return performance_state; }
    DeviceState &get_device_state();
    const DeviceState &get_device_state() const;
    RenderConfig &get_render_config();
    const RenderConfig &get_render_config() const;
    CullingConfig &get_culling_config();
    const CullingConfig &get_culling_config() const;
    PainterlyConfig &get_painterly_config();
    const PainterlyConfig &get_painterly_config() const;
    // PR-11b (OD-4a, renderer/painterly_refusal.h): painterly is refused renderer-wide. The reason is
    // "painterly_pending_per_splat_stylisation" while painterly is enabled and empty otherwise; the counter counts the
    // raster passes that requested painterly and drew without it.
    String get_painterly_refusal_reason() const;
    uint64_t get_painterly_refused_frames() const;
    // Called by the raster stage for a pass that requested painterly: counts it and warns once per renderer.
    void record_painterly_refused_frame();
    StreamingState &get_streaming_state();
    const StreamingState &get_streaming_state() const;
    ResourceState &get_resource_state();
    const ResourceState &get_resource_state() const;
#ifdef TESTS_ENABLED
    // Render-thread test owner only, before starting payload jobs; inert by default.
    Error _test_set_payload_telemetry_delays(const Dictionary &p_delays);
    Error _test_set_shared_layers_saturation(bool p_hold_uploads);
    Dictionary _test_gs_game_1_control(const String &p_control);
    Dictionary _test_gs_game_1_capture(const Array &p_probes, int p_target_region, int p_level);
    int64_t _test_gs_game_1_arm_capture();
    Dictionary _test_gs_game_1_image_request(const Array &p_absent_nodes, const Transform3D &p_pose);
    Dictionary _test_gs_game_1_image_poll();
    void _test_gs_game_1_publish_image(const RasterStageOutput &p_output);
    Dictionary _test_gs_game_1_observe();
    Dictionary _test_gs_game_1_evict(const Array &p_nodes);
    Dictionary _test_gs_game_1_release_hold();
    bool _test_gs_game_1_expected_regions(bool p_enabled);
    void _test_gs_game_1_clear();
    void _test_gs_game_1_clear_resources();
    class GameImageObservation : public RefCounted {
        GDCLASS(GameImageObservation, RefCounted);
        static void _bind_methods() {}
    public:
        Mutex mutex;
        bool cancelled = false;
        bool submitted = false;
        Dictionary result;
        Array absent_nodes;
        Transform3D pose;
        static void readback(const Vector<uint8_t> &p_bytes, const Ref<GameImageObservation> &p_box);
        static void sh_readback(const Vector<uint8_t> &p_bytes, const Ref<GameImageObservation> &p_box);
    };
    Ref<GameImageObservation> test_game_image;
    // GS-GAME-1 C1 (ADR §7, owner decision 2026-12-11): the fresh SH evaluation of the first readmission frame's
    // nodes, read in the frame that consumed a full cache refresh at the same pose.
    Ref<GameImageObservation> test_game_sh_reference;
    Dictionary _test_gs_game_1_sh_reference_request(const Transform3D &p_pose);
    Dictionary _test_gs_game_1_sh_poll(bool p_reference);
    void _test_gs_game_1_publish_sh_reference(const RasterStageOutput &p_output);
    String _test_gs_game_1_sh_snapshot(Dictionary &r_out, const Array &p_nodes, RID &r_cache, uint32_t &r_bytes);
    RID test_game_capture_buffer;
    GaussianSplatting::BufferOwnership test_game_capture_owner;
    uint32_t test_game_capture_epoch = 0;
#endif
    uint64_t get_instance_pipeline_content_generation() const { return get_resource_state().instance_pipeline_content_generation; }
    TestDataState &get_test_data_state() { return test_data_state; }
    const TestDataState &get_test_data_state() const { return test_data_state; }
    SortingState &get_sorting_state();
    const SortingState &get_sorting_state() const;
    ViewState &get_view_state() { return frame_context_manager.get_view_state(); }
    const ViewState &get_view_state() const { return frame_context_manager.get_view_state(); }
    TileRendererState &get_tile_renderer_state() { return tile_renderer_state; }
    InteractiveStateConfig &get_interactive_state_config();
    const InteractiveStateConfig &get_interactive_state_config() const;
    DebugConfig &get_debug_config();
    const DebugConfig &get_debug_config() const;
    DebugState &get_debug_state();
    const DebugState &get_debug_state() const;
    SubsystemState &get_subsystem_state() { return subsystem_state; }
    const SubsystemState &get_subsystem_state() const { return subsystem_state; }
    JacobianDebugConfig &get_jacobian_debug() { return jacobian_debug; }
    const JacobianDebugConfig &get_jacobian_debug() const { return jacobian_debug; }
    // Publishes the shared atlas-shaped instance contract together with the renderer-owned
    // dense asset-ID remap sidecar.
    // C++ runtime seams; deliberately not script-visible APIs.
    // PR-11a-3b-2: the outcome replaces the int (1 / 0 / -1) and says whether the route owns the frame
    // (renderer/hlod_route_exit.h). A route-owned frame the route cannot draw is never handed to path (b).
    using HlodPublishOutcome = gs_hlod_route_exit::Outcome;
    HlodPublishOutcome try_publish_hlod_resident_contract(String &r_reason);
    // PR-11a-3b-1: one publication attempt. Where the bundle's identity or readiness changed under it (a prepared bundle
    // whose contract stopped being current, a failed instance-region refresh, a candidate whose generations moved), it sets
    // r_retry when p_retry_allowed: everything is released and the caller rebuilds once in the same frame
    // (hlod_same_frame_rebuilds). Without p_retry_allowed a second change ends in the emergency brake (PR-11a-3b-2).
    HlodPublishOutcome try_publish_hlod_resident_contract_attempt(String &r_reason, bool p_retry_allowed, bool &r_retry);
    // The world path of the HLOD route is open: a snapshot, the cut enabled and the world submission owned by this renderer.
    bool hlod_world_route_available() const;
    // The P0-absent mode (renderer/hlod_objects_only.h, ADR one-route section 12.7): the objects-only bundle of a renderer
    // whose node instances have no world cut next to them, or (PR-11a-3b-2, omit_world) whose world route is open but cannot
    // serve this frame (the edited world's F-2 frame, the emergency brake). 1: published (awaiting view admission); 0: not
    // taken or not ready, with the reason in hlod_reason.
    struct HlodObjectsOnlyRequest {
        bool retry_allowed = false; // In: an identity change during the build may ask the caller to retry (PR-11a-3b-1).
        bool omit_world = false; // In: build it although the world route is open (PR-11a-3b-2).
        bool applies = false; // Out: the objects-only plan applies to this frame (the route owns it).
        bool retry = false; // Out: the candidate was released because its identity changed; try the route again.
        bool no_render_target = false; // Out: refused with hlod_view_no_render_target (owner decision 9).
        bool brake = false; // Out: refused by a resource; brake_cause names the emergency brake's cause.
        gs_hlod_route_exit::BrakeCause brake_cause = gs_hlod_route_exit::BrakeCause::COUNT;
    };
    int try_publish_hlod_objects_only_contract(String &r_reason, HlodObjectsOnlyRequest &r_request);
    // PR-11a-3b-2: the emergency brake of a route-owned frame (renderer/hlod_route_exit.h). hlod_reason keeps the concrete
    // cause; the brake counts the frame, reports hlod_emergency_brake:<cause>, warns once per cause, then holds a bundle
    // whose contract is still current (p_allow_hold), else (p_allow_objects_only, no committed edit) draws the node instances
    // through an objects-only bundle without the world, else leaves the frame empty. PUBLISHED when something is published.
    HlodPublishOutcome hlod_emergency_brake(gs_hlod_route_exit::BrakeCause p_cause, String &r_reason, bool p_allow_hold = true,
            bool p_allow_objects_only = true);
    // Package E1, PR-11a-3b-1: for every frame the route can own (paged world, world route, objects-only bundle), creates
    // (without drawing) what the publication needs before the route's first frame: the compositor scratch, which makes the
    // route's byte ledger exist, and for a paged world the first overlap seed. False with a reason (hlod_paged_* for paged,
    // hlod_provisioning_needs_render_target, hlod_provisioning_needs_tile_renderer or hlod_compositor_scratch_failed
    // otherwise) when no render target or no tile renderer exists.
    bool provision_hlod_route_frame(RenderSceneBuffersRD *p_render_buffers, String &r_reason, bool p_internal_composite = false);
    void commit_hlod_candidate(ResourceState::HlodPendingCandidate &p_candidate);
    void finish_hlod_resize(gs_hlod_route_clock::ServerFrame p_frame);
    bool prepare_hlod_frame(const RenderFrameContext &p_context);
    // PR-11a-3c3 (plan section 4, K2): the bytes the HLOD route owns, live and retiring (RouteOwnedLedger), the basis of G.
    // Observes every route source, expires the retire window with the RenderingDevice's frame index and samples the peak
    // (render thread; elsewhere it returns the last total). False when the device-wide measurement is unavailable (as before:
    // no device, no tile renderer, no texture or compositor ledger).
    bool get_hlod_owned_byte_upper_bound(uint64_t &r_bytes) const;
    // The device-wide measurement (every RD buffer plus the tracked textures; foreign Godot buffers included): only the
    // guard against the device limit L and the foreign share reported next to the peak. Never the basis of G.
    bool get_hlod_device_byte_measurement(uint64_t &r_bytes) const;
    // PR-11a-3c3 (plan section 2.3, K5): admits a world against G BEFORE it is installed (render_data_orchestrator.cpp):
    // the classes O, F and W and the world's kind (whole, stream) or the refusal. Reads the heap, G, the registered objects
    // and the view sizes only; changes nothing. Without a RenderingDevice the kind is UNKNOWN (hlod_budget_no_device).
    // p_setting_mb: the G setting to admit under (PR-11a-3c4, a run-time change); -1 reads the project setting.
    gs_hlod_budget::WorldDecision admit_hlod_world(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, int p_max_splats, int64_t p_setting_mb = -1);
    uint32_t _contract_sorter_limit(const Ref<GaussianSplatHlodRuntimeData> &p_world, int p_max_splats, bool p_nothing_to_draw); // #1876
    // PR-11a-3c4 (plan section 2.4): a changed G setting re-admits the installed world; refused, G_old stays (keyed).
    void readmit_hlod_world_for_budget_change();
    // Review P-m6 (plan section 2.3, R_F = max(seed, measured)): an overlap demand above R_F re-admits the installed world
    // under the same G with the measured peak. True when it was admitted with the same kind (R_F, F, W follow); false when
    // refused, not admitted or already tried for this peak (R_F stays and bounds the storage).
    bool readmit_hlod_world_for_overlap_demand();
    // Records the decision for the snapshot that is installed now (render stats hlod_budget_*; the editor warning).
    void apply_hlod_world_admission(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, const gs_hlod_budget::WorldDecision &p_decision);
    // The key of the installed world's refused admission, empty when it was admitted (GaussianSplatWorld3D warning, paged
    // fallback). Any thread. Review L1 (PR #1677 round 1): the admission is applied on the thread that installs the world
    // (the main thread) and re-applied on the render thread (a changed G); the reader gets a copy published under a lock
    // (publish_hlod_world_admission_reason), never the String the render thread writes.
    String get_hlod_world_admission_reason() const;
    void publish_hlod_world_admission_reason();
    mutable Mutex hlod_admission_reason_mutex;
    String hlod_admission_reason_published;
    // The chunk route's frame report into the device ledger (report-only until Step C, ADR D-11). Render thread.
    void report_chunk_route_to_device_vram_ledger(uint64_t p_chunk_bytes);
    // p_renderer_teardown: called from _teardown_resources(). It must not query the rendering server; RSG::rasterizer
    // can already be freed (rendering_server_default.cpp memdeletes it without nulling), and no refusal is retained.
    void release_hlod_resources(bool p_renderer_teardown = false);
    void release_hlod_bundle(GaussianRenderFacadeState::HlodBundle &r_bundle);
    bool is_hlod_prepared_contract_current() const;
    // r_branch (optional): the check that decided a FULL_REBUILD (render stat hlod_last_rebuild_reason).
    gs_hlod_bundle::ContractChangeDecision hlod_prepared_contract_change(const char **r_branch = nullptr) const;
    bool refresh_hlod_instance_region();
    bool publish_hlod_bundle(bool p_relative);
    // Re-uploads the prepared bundles' instance and grading rows in place when only the director's row generation moved
    // (gs_hlod_bundle::PreparedRows::REUPLOAD). False when the rows can no longer be served in place (the caller releases).
    bool refresh_hlod_instance_rows(gs_shadow_caster::Refusal *r_shadow_refusal = nullptr);
    // Render thread, before positional cache decisions or the first directional shadow pass; retains the previous list.
    gs_shadow_caster::Refusal refresh_hlod_shadow_rows();
    // Render thread, after refresh_hlod_shadow_rows() succeeded for this RS frame: forms the light views' caster list
    // (renderer/hlod_shadow_light_view.h: the main view's world records plus every casting object of the current rows),
    // the per-row margins and the per-view culling snapshot over it, once per RS frame. False when they cannot be formed.
    bool prepare_hlod_light_view_casters();
    // The per-light-view caster caps (hlod_shadow_light_view.h).
    gs_shadow_light_view::Caps hlod_light_view_caps() const;
    // Row freshness for HLOD instance rows: instance-store generation mixed with the sphere-effector generation.
    uint64_t hlod_row_generation(const GaussianSplatSceneDirector *p_director) const;
    // PR-11a-3c1 (ADR section 13.1): the object set the route admitted. An asset refused at registration
    // (gs_hlod_budget::INSTANCE_OVER_ROUTE_BUDGET) is left out of the rows and the packed assets, and the asset generation
    // the bundle contract compares is the director's mixed with the refusal, so the old bundle stays current. The refusal is
    // retried after a backoff and ends with its director asset generation. The assets a pending rebuild candidate adds are
    // held out the same way while it waits next to the kept bundle. Render thread.
    uint64_t hlod_admitted_asset_generation(const GaussianSplatSceneDirector *p_director) const;
    void hlod_build_admitted_rows(const GaussianSplatSceneDirector *p_director, LocalVector<InstanceDataGPU> &r_rows,
            LocalVector<InstanceGradingGPU> &r_grading, LocalVector<uint64_t> &r_asset_ids, LocalVector<uint64_t> &r_keys,
            bool p_empty_world_row = false) const;
    void hlod_collect_admitted_assets(const GaussianSplatSceneDirector *p_director, LocalVector<InstanceAssetRegistration> &r_assets) const;
    bool hlod_admission_refusal_active(const GaussianSplatSceneDirector *p_director) const;
    // #1313: how many visible objects of the scene inside this frustum the prepared bundle has no row for.
    uint32_t hlod_unprepared_objects_in_view(const Transform3D &p_world_to_camera, const Projection &p_cull_projection);
    // #1313: the end of a main view, on every exit: a list that was not composited is reported as lost. Render thread.
    void settle_hlod_view_sources(RenderPassKind p_pass_kind);
    bool hlod_shadow_rows_latched() const;
    bool hlod_repriced_refinement_due() const;
    bool hlod_root_fits_beside(uint64_t p_view_bytes) const;
    // The live compositor's frame number (RendererCompositor::begin_frame advances it once per server frame), or 0 where no
    // RenderingServer runs. #1313 (A2): the frame identity of the splat composites the render stats count.
    static uint64_t live_server_frame();
    bool hlod_shadow_colour_refused() const;
    // #1545 diagnostics at every latched-contract refusal: counts it, keeps `site:change reason:branch` (render stats
    // hlod_shadow_rows_contract_refusal_site) and prints it verbosely when it differs from the last one.
    void note_hlod_shadow_rows_contract_refusal(const String &p_site);
    void publish_hlod_shadow_rows_snapshot();
    // No world splat is drawn (draw count and GPU counters zero) and the relative bundle is published; every world kind
    // since PR-11a-1 deleted path (c). PR1b (ADR 4.4): with `p_with_instances` the view's instance records (resource state
    // hlod_instance_draws, offsets for `p_origin_revision`) are still drawn: a refused or loading world never hides the objects.
    bool idle_hlod_bundle(bool p_with_instances = false, uint64_t p_origin_revision = 0);
    // PR-11a-1: counts one main view the HLOD route refused under `p_reason` (hlod_last_refusal_reason, hlod_refused_views,
    // hlod_refused_views_by_reason) and warns once per world and reason. Render thread.
    void note_hlod_view_refusal(const String &p_reason, bool p_warn = true);
    // PR-11a-1: the refusal key of a multi-view (XR, view_count != 1) main view (render stats hlod_last_refusal_reason,
    // hlod_refused_views_by_reason, hlod_multiview_refused_views).
    static constexpr const char *HLOD_VIEW_MULTIVIEW_UNSUPPORTED = "hlod_view_multiview_unsupported";
    // PR-11a-3b-2, owner decision 9: a route-owned frame without a usable render target (render buffers with a size and a
    // colour texture) is refused with this key and draws nothing (render stat hlod_view_no_render_target_frames).
    static constexpr const char *HLOD_VIEW_NO_RENDER_TARGET = "hlod_view_no_render_target";
    // PR1b: the refusal reason of the instance with this key (the node's ObjectID) in the last main view the HLOD route
    // prepared, or empty when it was not refused. Safe from any thread (guarded by hlod_instance_refusal_mutex).
    String get_hlod_instance_refusal(uint64_t p_instance_key);
    // PR1b: the view's splat cap C_view the node instances reserve from: the world contract's pre-clamp cap while
    // max_splats still holds the contract's clamped value, otherwise max_splats itself (an explicit set_max_splats wins).
    uint32_t get_hlod_view_splat_cap() const;
    // PR-11a-3c2 (plan section 2.2): max_splats on the HLOD route.
    // - The route's splat reserve K_res while a prepared bundle of the world (or objects-only bundle) it was admitted for
    //   exists, else 0 (off the route: max_splats sizes the sort as before). Render thread.
    uint32_t hlod_route_splat_reserve() const;
    // - The validation of a splat budget against the world's real cut: the production selector (gs_hlod_runtime::CutHistory,
    //   the one ViewSet::select runs per instance) on the installed (served) snapshot with the route's residency, frustum off
    //   (every node visible) and no refinement wish, so it selects the coarsest complete cut that fits p_splats (LOD off: the
    //   leaves cut, renderer/hlod_lod_off_cut.h, which must hold every leaf). Valid when the selector says COMPLETE or EMPTY;
    //   otherwise r_reason is max_splats_below_coarsest_cut (or ...:missing_residency). No world on the route: valid.
    //   Cached; never called in a frame (setters and loads only). r_selected_splats: the selected cut's splats.
    bool hlod_validate_splat_budget(uint64_t p_splats, bool p_lod_enabled, String &r_reason, uint64_t *r_selected_splats = nullptr);
    // - A world contract's budget, checked before anything of the contract is installed (K5): its snapshot, max_splats and
    //   LOD mode as one pair. True when the contract has no world on the route.
    bool hlod_validate_contract_splat_budget(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, int p_max_splats, bool p_lod_enabled,
            String &r_reason);
    // - What set_max_splats / a preset may do with a new value: OFF_ROUTE (no reserve: the legacy sorter refresh), WITHIN_RESERVE
    //   (accepted, nothing is rebuilt), REGROWN (above K_res: owner decision 10, a sort of the new reserve was built next to the
    //   old one inside the route's limit and K_res rose), REFUSED (r_reason: max_splats_below_coarsest_cut[...] or
    //   max_splats_above_route_reserve when the sort beside the old one does not fit). Render thread.
    enum class MaxSplatsAdmission { OFF_ROUTE, WITHIN_RESERVE, REGROWN, REFUSED };
    MaxSplatsAdmission hlod_admit_max_splats(int p_count, bool p_lod_enabled, String &r_reason);
    // - A refused value: counted (render stats max_splats_refusals, max_splats_last_refusal), printed once per value, and
    //   latched for the main thread so a node re-applying it every frame does not dispatch a render-thread round each time.
    void note_max_splats_refusal(int64_t p_value, const String &p_reason);
    void clear_max_splats_refusal_latch();
    // - The world's coarsest cut, the floor of the object share (gs_hlod_bundle::object_share_splats): the validated one for
    //   a LOD mode (WORLD_MIN_UNKNOWN when no validation ran for this snapshot and mode), and the one the route uses, never
    //   below the floor its splat reserve was fixed with (hlod_world_min_for: only the reserve of that world key; final review
    //   M-A) (hlod_world_min_splats: the prepared bundle and the current LOD mode).
    uint64_t hlod_world_min_validated(bool p_lod_enabled) const;
    uint64_t hlod_world_min_for(bool p_lod_enabled, uint64_t p_world_key) const;
    // - The reserve key of the prepared bundle (its snapshot's instance id, HLOD_OBJECTS_ONLY_RESERVE_KEY, or 0).
    uint64_t hlod_prepared_reserve_key() const;
    uint64_t hlod_world_min_splats() const;
    // - Review D1: whether raising the reserve to p_capacity fits the route's limit L with the old bundle and sort still live:
    //   live + the new bundle's tables (hlod_bundle_bytes at p_capacity, the atlas kept) + the whole new sort + the frame
    //   scratch growth. r_required: what it adds up to. Render thread.
    bool hlod_reserve_growth_fits(uint32_t p_capacity, uint64_t *r_required = nullptr);
    // - The reserve need of max_splats p_count (gs_hlod_bundle::reserve_need with the view cap and the route's world floor)
    //   and the reserve decision 10 would fix for it.
    uint32_t hlod_reserve_need_for(int p_count, bool p_lod_enabled, uint64_t &r_world_min, uint32_t &r_new_reserve) const;
    // - Review M1: drops the refusal latches once the LOD mode or the residency they were refused under changed (per frame).
    void hlod_release_stale_refusal_latch();
    void hlod_arm_refusal_latch(bool p_lod_enabled);
    // - Review M3: a world contract's max_splats against the reserve of the bundle it keeps (the same snapshot), with its view
    //   cap, BEFORE any of its setters runs. False (r_reason set): refused, nothing changed.
    bool hlod_admit_contract_max_splats(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, int p_max_splats, bool p_lod_enabled,
            int p_view_max_splats, String &r_reason);
    // - Bundle capacity from the reserve (K_res, or what a new admission would fix) for a bundle of `p_world_key`.
    uint32_t hlod_splat_capacity(uint32_t p_leaf_count, uint64_t p_world_key, const gs_hlod_bundle::InstanceRegion &p_region,
            bool p_world_present) const;
    // - Fixes K_res for the world a bundle is built for (the admission; never lowers it for the same world).
    void hlod_latch_splat_reserve(uint32_t p_reserve, uint64_t p_world_key);
    // - The splat budget the world's overlap seed is sized from (gs_hlod_bundle::world_overlap_seed_records): K_res.
    int hlod_overlap_seed_budget(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot) const;
    // - c1 review m4: whether growing the sort to p_capacity fits the publication's limit, priced before it is allocated.
    bool hlod_sort_growth_fits(uint32_t p_capacity);
    // - The validation's snapshot and residency: the served snapshot, the streamer's resident mask on a streamed route
    //   (a paged world not yet streamed: its root only), everything otherwise.
    bool hlod_validation_input(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, Ref<GaussianSplatHlodRuntimeData> &r_data,
            Vector<uint8_t> &r_resident, uint64_t &r_residency_key, bool p_read_streamer) const;
    bool hlod_validate_splat_budget_on(const Ref<GaussianSplatHlodRuntimeData> &p_data, const Vector<uint8_t> &p_resident,
            uint64_t p_residency_key, uint64_t p_splats, bool p_lod_enabled, String &r_reason, uint64_t &r_selected_splats);
    // The objects-only bundle's reserve key (no world snapshot has this instance id).
    static constexpr uint64_t HLOD_OBJECTS_ONLY_RESERVE_KEY = UINT64_MAX;
    // Package F1 (internal, deliberately not a bound API; the public surface needs its own R3 review): stages an edited
    // snapshot (lod/hlod_edit.h, derived from get_hlod_served_snapshot()) on the streamed HLOD route. The edit commits
    // inside the streamer's begin_frame() once its replacement cut is ready. False with an hlod_edit_* reason when it
    // cannot be admitted; nothing changes then.
    bool stage_hlod_edit(const Ref<GaussianSplatHlodRuntimeData> &p_edited, String &r_reason);
    // The snapshot the streamed route currently serves (the committed edit, or the captured one), or null.
    Ref<GaussianSplatHlodRuntimeData> get_hlod_served_snapshot() const;
    // True when this world has committed edits that the current route cannot serve: every frame must then draw nothing.
    bool hlod_edit_blanks_frame(String &r_reason) const;
    // The world of this renderer has committed edits (they apply to the world currently submitted).
    bool hlod_edit_committed_here() const;
    // An edit that is staged or served, and that nobody but this renderer holds: the next world would discard it. Any thread:
    // the edits and the streamer themselves belong to the thread that renders.
    bool has_unsaved_hlod_edits() const { return unsaved_hlod_edits.load(std::memory_order_acquire); }
    void publish_unsaved_hlod_edits(); // On that thread, before and after every frame and when an edit is staged.
    // The streamed route is alive AND serves the committed snapshot.
    bool hlod_edit_served() const;
    // The publication boundary of a committed edit, right after the streamer's begin_frame(): returns the snapshot the
    // streamer now serves and, when it is a newly committed edit, adopts it. The depth dispatch is sized from
    // hlod_relative.buffers.max_chunk_splats (set from the CAPTURED snapshot at build time), so an edited leaf larger than
    // every captured one must raise it HERE, before the new cut is published, or its extra splats get no invocation.
    Ref<GaussianSplatHlodRuntimeData> adopt_hlod_served_snapshot();
    // The commit boundary of the streamed frame, exactly as prepare_hlod_frame runs it: the streamer's begin_frame() (which
    // commits a ready staged edit), then adopt_hlod_served_snapshot(). Null when the streamer is no longer active (the
    // caller releases the bundle).
    Ref<GaussianSplatHlodRuntimeData> hlod_stream_commit_boundary();
    // One-route PR-7 (OD-3), #1586: the LOD-off verdict of this frame's final cut (gs_hlod_lod_off::classify()), read
    // against the snapshot the cut was selected from. A streamed world selects from the streamer's served snapshot (the
    // one hlod_stream_commit_boundary() returned; it carries the leaf payload counts of committed edits); the prepared
    // snapshot keeps the original counts, and its splat sum would refuse a complete leaves cut that fits. Any other world
    // selects from the prepared snapshot. prepare_hlod_frame's only verdict call. No snapshot: NOT_ADMITTED.
    gs_hlod_lod_off::Verdict hlod_lod_off_verdict(uint32_t p_count, const std::function<uint32_t(uint32_t)> &p_node_of,
            const std::function<bool(uint32_t)> &p_demanded, const gs_hlod_lod_off::CutFacts &p_facts) const;
    // Registers this frame's view with the streamer, judging expiry by THIS renderer's view bindings.
    // False when the streamer cannot register this view (HlodNodeStreamer::MAX_REGISTERED_VIEWS): the caller refuses it.
    bool register_hlod_known_view(const HlodViewIdentity &p_identity, const gs_hlod_runtime::CutRequest &p_request);
    // The light-view counterpart (one-route PR-5b): registers a light view's request under its key, retiring nothing.
    bool register_hlod_light_view(uint64_t p_view_key, const gs_hlod_runtime::CutRequest &p_request);
    // #1598: prepare_hlod_frame's CPU reservation at the mandatory headroom: the views' histories plus the streamed world's
    // transition charge (HlodNodeStreamer::admission_workspace_bytes(), so the owner slot of a view registered this frame is
    // included). Saturates at UINT64_MAX. No streamed world: the histories alone.
    // #1601: `p_incoming_views` views that will register (register_hlod_known_view) only after this charge, in the same
    // frame: their owner slots are reserved here too, before the optional growth.
    uint64_t hlod_mandatory_cpu_reservation_bytes(uint64_t p_histories, uint32_t p_incoming_views = 0) const;
    // #1601: 1 when the render view of `p_buffers` (or the view key) is not registered with the streamed world yet, else 0.
    uint32_t hlod_incoming_owner_views(RenderSceneBuffersRD *p_buffers) const;
    uint32_t hlod_incoming_owner_views(uint64_t p_view_key) const;
    // #1598: the world asset of the selection snapshot prepare_hlod_frame hands the ViewSet (key, the served snapshot, the
    // resident mask of a streamed world, and payload_bytes = the same transition charge). The view registered just before
    // (register_hlod_known_view) is admitted against it, so its owner slot is charged at its admission.
    void form_hlod_world_snapshot_asset(const Ref<GaussianSplatHlodRuntimeData> &p_served, gs_hlod_runtime::SnapshotAsset &r_asset) const;
#ifdef TESTS_ENABLED
    RenderFrameContextManager &test_get_frame_context_manager() { return frame_context_manager; }
#endif
    // Largest node payload of `p_data`, never below `p_current` (the dispatch extent only grows).
    static uint32_t hlod_dispatch_extent_for(uint32_t p_current, const GaussianSplatHlodRuntimeData &p_data);
    // Package F1: registers the view under its real HLOD view key (RenderFrameContextManager::hlod_view_key), so every
    // view the route draws constrains an edit, and retires registrations whose view is no longer live.
    static bool sync_hlod_known_view(HlodNodeStreamer &r_streamer, const std::function<bool(uint64_t)> &p_view_live,
            const HlodViewIdentity &p_identity, const gs_hlod_runtime::CutRequest &p_request);
    // Whether the committed edit still applies to a fresh capture of the submitted world: the same node and world, and not
    // an in-place content change (same paged-ness, other source revision). A paged <-> resident switch is a materialization
    // and keeps the edit (it is then re-applied by rebase_edited_snapshot).
    bool hlod_committed_edit_applies_to(const Ref<GaussianSplatHlodRuntimeData> &p_capture) const;
    // Drops the committed snapshot when the submitted world changed (owner, world identity or in-place content), and
    // always when the world contract is cleared: it keeps the source world, its leaves and a V4 package alive.
    void reconcile_hlod_committed_edit();
    void release_hlod_committed_edit();
    // An edited world has exactly one route: the HLOD streamed one (or nothing). Never an alternate backend.
    static void apply_hlod_edit_backend_override(bool p_committed_here, FrameBackendPlan &r_plan);

    // How the HLOD publish attempt builds a route (package F1). A committed edit is served by the streamer only: it forces
    // streaming, and where streaming is unsupported, or the edit could not be laid over this capture, NO route is built
    // (the reason says so; the next frame tries again). A route over the unedited data would blank for ever.
    enum class HlodRouteDecision { BUILD_WHOLE_TREE, BUILD_STREAMED, REFUSE };
    static HlodRouteDecision decide_hlod_route(bool p_committed_edit, bool p_served_has_edits, bool p_paged, bool p_should_stream,
            const char *p_streaming_unsupported, String &r_reason);
    // What the resident publication does with a frame of a world that has committed edits, after the HLOD publish attempt
    // returned `p_hlod_result` (> 0 published, 0 not taken, < 0 failed).
    enum class HlodEditFrame {
        PUBLISH, // Nothing to do with edits, or the edited route published.
        SKIP_FRAME, // Draw nothing: clear the instance-pipeline buffers.
        PUBLISH_WITHOUT_EDITED_WORLD, // Other instances exist: publish them, omit only the edited world's own data.
    };
    // The reason of a blanked frame from the CURRENT cause: an hlod_edit_* reason stays as it is, a missing or generic cause
    // ("active" is last frame's) is replaced by the disabled cut when that is the cause.
    static String compose_hlod_edit_blank_reason(const String &p_cause, bool p_cut_enabled);
    static HlodEditFrame decide_hlod_edit_frame(bool p_committed_here, bool p_blanks_frame, int p_hlod_result, bool p_has_other_instances);
#ifdef TESTS_ENABLED
    // GS_HLOD_EDIT_BOX="minx,miny,minz,maxx,maxy,maxz": once the view is ready, deletes the splats inside the box from the
    // leaves it touches and stages the edit (probe/CI only).
    void hlod_edit_probe_step();
#endif
    const char *hlod_streaming_unsupported_reason(const InstanceDataGPU *p_instance) const;
    // The automatic route's sticky demotion (lod/hlod_auto_route.h): when the refusal is one that demotes, asks the world's
    // node, once per submitted snapshot, to resubmit the world without its snapshot. True when the request was queued.
    bool request_hlod_auto_route_demotion(const gs_hlod_auto_route::RefusalInputs &p_refusal);

    void publish_instance_pipeline_contract(const InstancePipelineBuffers &p_buffers,
            const PublishedInstanceAssetRemap &p_remap, InstanceBackendPolicy p_backend_policy,
            uint64_t p_source_generation, const String &p_contract_shape = "atlas_emulation");
    void set_instance_pipeline_buffers(const InstancePipelineBuffers &p_buffers);
    // Clears both the published instance contract and its renderer-owned remap sidecar.
    void clear_instance_pipeline_buffers();
    bool has_instance_pipeline_buffers() const { return instance_pipeline_buffers_valid; }
    const InstancePipelineBuffers &get_instance_pipeline_buffers() const { return instance_pipeline_buffers; }
    bool has_instance_asset_remap() const { return instance_asset_remap.valid; }
    const PublishedInstanceAssetRemap &get_instance_asset_remap() const { return instance_asset_remap; }
    InstanceBackendPolicy get_instance_backend_policy() const { return instance_backend_policy; }
    // Authoritative per-frame route contract (#351). Produced ONCE at the route
    // selection site in render_scene_instance and consumed downstream by
    // build_frame_plan for stage stamping. When invalid, build_frame_plan derives
    // the (identical) decision from instance_backend_policy as a fallback (e.g. the
    // light/shadow pass, the no-render-data early path, and unit tests that drive
    // the pipeline without going through the selection site).
    const RenderRouteDecision &get_authoritative_route_decision() const { return authoritative_route_decision; }
    void set_authoritative_route_decision(const RenderRouteDecision &p_decision) { authoritative_route_decision = p_decision; }
    void reset_authoritative_route_decision() { authoritative_route_decision = RenderRouteDecision(); }
    void publish_route_skip_stage_metrics(const String &p_route_uid, InstanceBackendPolicy p_backend_policy,
            const String &p_cull_route_reason, const String &p_cull_stage_reason,
            RenderFallbackReason p_fallback_reason);
    const String &get_instance_contract_shape() const { return instance_contract_shape; }
    bool is_instance_contract_ready() const { return instance_pipeline_buffers_valid; }
    bool get_submission_residency_hint(int32_t *r_hint, String *r_source = nullptr) const;
    bool should_prefer_resident_backend(int p_requested_route_policy, String *r_reason = nullptr) const;
    RuntimeFidelityPolicy build_runtime_fidelity_policy(const SceneState &p_scene_state,
            const PerformanceSettings &p_performance_settings) const;
    FrameBackendPlan build_frame_backend_plan(bool p_streaming_ready) const;
    // Publishes the plan's HLOD route reason as hlod_reason (no-op when the plan has none).
    // Sets hlod_reason from the plan, and clears a route reason this function set once the plan no longer has one.
    void apply_hlod_route_reason(const FrameBackendPlan &p_plan);
    // build_frame_backend_plan + apply_hlod_route_reason. The render entry uses this. force_sort_for_view and
    // tick_streaming_only still use the plain const builder, so they do not publish the reason (follow-up).
    FrameBackendPlan build_and_apply_frame_backend_plan(bool p_streaming_ready);
    WorldSubmissionRuntimeStateSnapshot snapshot_world_submission_runtime_state() const;
    Error restore_world_submission_runtime_state(const WorldSubmissionRuntimeStateSnapshot &p_snapshot);
    Error apply_world_submission_contract(const WorldSubmissionContract &p_contract);
    // On its own for a world that is installed already: nothing is rebuilt. p_values: GaussianSplatWorldSubmissionSettings::Value.
    void apply_world_submission_settings(const GaussianSplatWorldSubmissionSettings &p_settings, uint32_t p_values);
    void clear_world_submission_contract();
    // Resolves each instance's published asset identity to its dense atlas slot and
    // uploads the instance buffer. When p_submission_asset_ids is non-null and sized
    // 1:1 with p_instances, it supplies the FULL 64-bit submission identity used as
    // the collision-free key into p_remap.asset_to_dense_id; the resolved 32-bit dense
    // id is then written into InstanceDataGPU::ids[0]. When null (or size-mismatched),
    // the lookup falls back to the truncated 32-bit ids[0] tag for backward
    // compatibility with callers that have no 64-bit identity to thread through.
    bool update_instance_buffer(LocalVector<InstanceDataGPU> &p_instances, const PublishedInstanceAssetRemap &p_remap,
            const LocalVector<uint64_t> *p_submission_asset_ids = nullptr);
    // Upload the per-instance color grading SSBO. Called alongside update_instance_buffer
    // from both the resident and streaming contract-publish paths.
    bool sync_region_overrides();
#ifdef TESTS_ENABLED
    // Local GPU tests record frames without advancing the live compositor.
    void test_begin_region_override_frame() { get_resource_state().region_override_server_frame = UINT64_MAX; }
    void test_defer_region_override_upload(bool p_enabled) { get_resource_state().region_override_buffer.test_defer_one_frame(p_enabled); }
    bool test_region_override_upload_is_deferred() const { return get_resource_state().region_override_buffer.test_is_deferred(); }
    void test_set_region_override_revision(uint64_t p_revision) { get_resource_state().region_override_buffer.test_set_revision(p_revision); }
#endif
    bool prepare_region_override_rows(LocalVector<InstanceDataGPU> &p_rows);
    uint64_t get_region_override_revision() const { return get_resource_state().region_override_buffer.revision(); }
    RID get_region_override_buffer() const { return get_resource_state().region_override_buffer.get(); }
    bool update_instance_grading_buffer(const LocalVector<InstanceGradingGPU> &p_gradings);

    bool ensure_rendering_device(const char *p_context) { return _ensure_rendering_device(p_context); }
    bool ensure_submission_device(const char *p_context) { return _ensure_submission_device(p_context); }
    RenderingDevice *get_submission_device() { return _get_submission_device(); }
    RenderingDevice *get_main_rendering_device() const { return _get_main_rendering_device(); }
    RenderingDevice *get_resource_owner(const RID &p_rid, RenderingDevice *p_fallback) const { return _get_resource_owner(p_rid, p_fallback); }
    void track_resource_owner(const RID &p_rid, RenderingDevice *p_device, bool p_owned = true, const char *p_label = nullptr) {
        _track_resource_owner(p_rid, p_device, p_owned, p_label);
    }
    void forget_resource_owner(const RID &p_rid);
    void free_owned_resource(RenderingDevice *p_fallback_device, RID &p_rid) { _free_owned_resource(p_fallback_device, p_rid); }
    void refresh_gpu_sorter(const char *p_context);
    // PR-11a-3c2, owner decision 10 (RenderSortingOrchestrator::rebuild_gpu_sorter_beside). False: nothing changed.
    bool rebuild_gpu_sorter_beside(uint32_t p_capacity, const char *p_context);
    void update_gpu_pass_metrics_from_tile_renderer() { _update_gpu_pass_metrics_from_tile_renderer(); }
    void update_debug_raster_metrics(const RasterPerformance &p_perf, const RasterStats &p_stats);
    void clear_debug_overlay_dirty_flags();
    void apply_debug_options_to_render_params(TileRenderer::RenderParams &r_params) const;
    void synchronize_tile_submission(RenderingDevice *p_device, const char *p_context) { _synchronize_tile_submission(p_device, p_context); }
    bool ensure_sort_rendering_device(const char *p_context) override;
    RenderingDevice *get_sort_rendering_device() const override;
    bool resize_sort_state_byte_vectors(uint32_t p_cpu_capacity, uint32_t p_key_stride_bytes, const char *p_context) override;
    void set_sort_buffer_binding_state(bool p_keys_external, bool p_indices_external,
            bool p_pipeline_managed, uint32_t p_capacity) override;
    void clear_sort_buffer_binding_state() override;
    void publish_sorted_indices(const SortPublicationPayload &p_payload) override;
    void forget_tile_renderer_outputs() { _forget_tile_renderer_outputs(); }
    void warn_tile_depth_copy_incompatible() { _warn_tile_depth_copy_incompatible(); }
    void update_tile_renderer_output_tracking(const RID &p_color_output, RenderingDevice *p_color_device,
            const RID &p_depth_output, RenderingDevice *p_depth_device) {
        _update_tile_renderer_output_tracking(p_color_output, p_color_device, p_depth_output, p_depth_device);
    }
    bool try_reuse_instance_sort_cache(const Transform3D &p_world_to_camera_transform, uint64_t p_content_generation,
            uint32_t p_max_visible_splats, uint32_t p_visible_chunk_count, uint32_t &r_sorted_count) {
        return _try_reuse_instance_sort_cache(p_world_to_camera_transform, p_content_generation, p_max_visible_splats,
                p_visible_chunk_count, r_sorted_count);
    }
    void update_instance_sort_cache(const Transform3D &p_world_to_camera_transform, uint64_t p_content_generation,
            uint32_t p_max_visible_splats, uint32_t p_visible_chunk_count, uint32_t p_sorted_count) {
        _update_instance_sort_cache(p_world_to_camera_transform, p_content_generation, p_max_visible_splats,
                p_visible_chunk_count, p_sorted_count);
    }
    void record_sort_sample(const SortFrameMetrics &p_sample);
    bool is_main_rendering_device(RenderingDevice *p_device) const;

    // Internal accessors for pipeline orchestrators (not user-facing API).
    RD::TextureFormat get_texture_format(RenderingDevice *p_device, RID p_texture) const { return _get_texture_format(p_device, p_texture); }
    void set_manual_viewport_format(RD::DataFormat p_format, const char *p_context) { _set_manual_viewport_format(p_format, p_context); }
    void set_active_viewport_format(RD::DataFormat p_format, const char *p_context) { _set_active_viewport_format(p_format, p_context); }
    void update_pipeline_features(RenderingDevice *p_device);
    CullStageOutput cull_for_view(const Transform3D &p_world_to_camera_transform, const Projection &p_projection, const Size2i &p_viewport_size) {
        return _cull_for_view(p_world_to_camera_transform, p_projection, p_viewport_size);
    }
    void run_cull_sort_pipeline_frame(RenderDataRD *p_render_data, const Transform3D &p_world_to_camera_transform,
            const Projection &p_projection, const Projection &p_render_projection, RenderSceneBuffersRD *p_render_buffers,
            bool p_has_render_data, const String &p_cull_skip_reason, const String &p_sort_skip_reason,
            RenderFallbackReason p_cull_skip_reason_code, RenderFallbackReason p_sort_skip_reason_code,
            bool p_set_skip_metrics, bool p_clear_cull_state_on_skip) {
        _run_cull_sort_pipeline_frame(p_render_data, p_world_to_camera_transform, p_projection, p_render_projection,
                p_render_buffers, p_has_render_data, p_cull_skip_reason, p_sort_skip_reason,
                p_cull_skip_reason_code, p_sort_skip_reason_code, p_set_skip_metrics, p_clear_cull_state_on_skip);
    }

    /// @}

    /// @name Initialization
    /// @{

    /**
     * @brief Initializes the renderer and creates GPU resources.
     *
     * Must be called before rendering. Creates shader programs, allocates buffers,
     * and initializes the tile-based rendering pipeline.
     */
    void initialize() override;

    /**
     * @brief Initializes the GPU sorting subsystem.
     *
     * Called automatically by initialize(). Can be called separately if sorting
     * needs to be reinitialized after configuration changes.
     */
    void initialize_sorting();

    /// @}

    /// @name Data Management
    /// @{

    /**
     * @brief Deprecated script access: binds raw GaussianData directly to the renderer.
     *
     * Warns once per process and forwards to apply_submission_payload(). Use a
     * GaussianSplatNode3D or a GaussianSplatWorld3D instead. Engine code must not
     * call it; world submissions use apply_submission_payload().
     */
    Error set_gaussian_data(const Ref<::GaussianData> &p_data);
#ifdef TESTS_ENABLED
    // Lets a test observe the once-per-process warning whatever ran before it.
    static void test_reset_gaussian_data_deprecation_warning();
#endif

    /**
     * @brief Binds the payload of a submission. Internal.
     * @param p_data GaussianData resource containing splat data; null clears it.
     * @return OK on success, or an error code if data cannot be loaded.
     */
    Error apply_submission_payload(const Ref<::GaussianData> &p_data) override;
    Error set_file_backed_payload_source(const Ref<ChunkPayloadSource> &p_source);

    /** @brief Returns the currently assigned resident direct-data binding. */
    Ref<::GaussianData> get_gaussian_data() const override { return get_scene_state().gaussian_data; }

    /**
     * @brief Sets a GaussianSplatAsset to render.
     * @param p_asset Asset containing pre-processed splat data.
     */
    void set_gaussian_asset(const Ref<GaussianSplatAsset> &p_asset) override;

    /** @brief Returns the currently assigned Gaussian asset. */
    Ref<GaussianSplatAsset> get_gaussian_asset() const { return get_scene_state().active_asset; }

    /// @}

    /// @name Rendering Configuration
    /// @{

    /**
     * @brief Sets the rendering mode (2D, 3D, or Hybrid).
     * @param p_mode Render mode selection.
     */
    void set_render_mode(RenderMode p_mode);

    /** @brief Returns the current render mode. */
    RenderMode get_render_mode() const { return get_render_config().render_mode; }

    /**
     * @brief Sets a global opacity multiplier for all splats.
     * @param p_opacity Multiplier in range [0, 1].
     */
    void set_opacity_multiplier(float p_opacity) override;
    float get_opacity_multiplier() const override { return get_render_config().opacity_multiplier; }

    /**
     * @brief Sets color grading resource for real-time color adjustments.
     * @param p_grading Color grading settings resource.
     */
    void set_color_grading(const Ref<class ColorGradingResource> &p_grading) override;
    Ref<class ColorGradingResource> get_color_grading() const { return get_render_config().color_grading; }
    // Signal handler for the renderer-wide color grading resource's `changed` signal.
    // Fires when slider edits mutate the resource values in place (same ref, different
    // values). Re-runs the grading invalidation path so fallback-graded rows refresh.
    // Exposed so RenderConfigOrchestrator can connect/disconnect via `callable_mp`.
    void _on_renderer_default_grading_changed();

    /**
     * @brief Enables or disables static sort caching.
     * @param p_enabled When true, caches sort results for static cameras.
     */
    void set_static_sort_cache_enabled(bool p_enabled);

    // Terminal-state contract for the culler-backed inline accessors below (#722).
    //
    // `subsystem_state.gpu_culler` is a Ref that _teardown_resources() unref's during
    // shutdown (and test_disable_gpu_culler() drops for tests). These public getters
    // outlive that teardown, so a caller still polling a torn-down renderer would
    // otherwise dereference the now-null culler. Each returns a documented
    // "feature inactive" default (false / 0.0f) when the culler is gone -- the supported
    // terminal state -- exactly as get_static_chunks() returns an empty list. This is NOT
    // a degraded-render mode: the frame/mutation/orchestrator paths stay
    // invariant-protected (FrameDeps::validate() rejects a null culler in release), and
    // guarding those is deliberately out of scope for this contract.
    /** @brief Returns true if static sort caching is enabled. */
    bool is_static_sort_cache_enabled() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return false; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_state().static_sort_cache_enabled;
    }

    /** @brief Enables or disables cached render reuse in the output compositor. */
    void set_cached_render_reuse_enabled(bool p_enabled);

	/** @brief Returns true if cached render reuse is enabled. */
	bool is_cached_render_reuse_enabled() const;

	/** @brief Reloads global GPU sorting settings and rebuilds this renderer's sorter. */
	void reload_gpu_sorting_config_from_project_settings();

	/** @brief Invalidates cached final-frame reuse state in the output compositor. */
	void invalidate_cached_render();

    /**
     * @brief Sets the painterly material for stylized rendering.
     * @param p_material Painterly material resource.
     */
    void set_painterly_material(const Ref<PainterlyMaterial> &p_material);

    /** @brief Returns the current painterly material. */
    Ref<PainterlyMaterial> get_painterly_material() const;

    /// @}

    /// @name LOD and Culling
    /// @{

    /**
     * @brief Enables or disables level-of-detail culling.
     * @param p_enabled When true, applies LOD-based splat culling.
     */
    void set_lod_enabled(bool p_enabled) override;

    /** @brief Returns true if LOD culling is enabled. */
    bool get_lod_enabled() const override {
        if (subsystem_state.gpu_culler.is_null()) {
            return false; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().lod_enabled;
    }

    /** @brief Sets LOD bias (higher values keep more detail at distance). */
    void set_lod_bias(float p_bias) override;
    float get_lod_bias() const override {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().lod_bias;
    }

    /** @brief Sets minimum screen-space size in pixels before a splat is culled. */
    void set_lod_min_screen_size(float p_pixels);
    float get_lod_min_screen_size() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().lod_min_screen_size;
    }

    /** @brief Sets maximum render distance for splats. */
    void set_lod_max_distance(float p_distance) override;
    float get_lod_max_distance() const override {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().lod_max_distance;
    }

    /**
     * @brief Distance beyond which no splat is drawn (LOD max distance / LOD bias), or 0 when unbounded.
     * Streaming bounds chunk demand by it, so no chunk is loaded that cannot be drawn (#1087).
     */
    float get_streaming_load_distance_limit() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default: unbounded
        }
        return GPUCuller::compute_effective_max_distance(subsystem_state.gpu_culler->get_config());
    }
    /**
     * @brief The HLOD cut's distance limit (renderer/hlod_view_distance_limit.h): lod_max_distance as the world set it
     * (GaussianSplatWorld3D max_render_distance), not divided by lod_bias, which acts through tau on that route; 0 when
     * LOD is off or no distance is set.
     */
    float get_hlod_view_distance_limit() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f;
        }
        const auto &config = subsystem_state.gpu_culler->get_config();
        return config.lod_enabled && config.lod_max_distance > 0.0f ? config.lod_max_distance : 0.0f;
    }
    /**
     * @brief Re-reads the culler's LOD settings (as the sort pass does each frame) and returns the
     * resulting load distance limit, so streaming and the draw pass use the same value this frame.
     */
    float refresh_streaming_load_distance_limit() {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f;
        }
        subsystem_state.gpu_culler->update_culling_settings();
        subsystem_state.gpu_culler->update_lod_cache();
        // The chunk route (until C1b) keeps the old default load distance: a max distance of 0 means
        // kChunkRouteDefaultLoadDistance there, so an untouched old world does not start loading without a bound (#1815).
        auto config = subsystem_state.gpu_culler->get_config();
        if (!(config.lod_max_distance > 0.0f)) {
            config.lod_max_distance = kChunkRouteDefaultLoadDistance;
        }
        return GPUCuller::compute_effective_max_distance(config);
    }
    static constexpr float kChunkRouteDefaultLoadDistance = 1000.0f;
    /** @brief Test hook: follow the project/tier LOD max distance instead of a per-renderer override. */
    void test_clear_lod_max_distance_override() {
        if (subsystem_state.gpu_culler.is_valid()) {
            subsystem_state.gpu_culler->get_config().lod_max_distance_override = false;
            subsystem_state.gpu_culler->invalidate_lod_cache();
        }
    }

    /**
     * @brief Sets the importance threshold for splat culling.
     * @param p_threshold Minimum importance value in [0, 1] to keep a splat.
     */
    void set_importance_cull_threshold(float p_threshold);

    /** @brief Returns the importance cull threshold. */
    float get_importance_cull_threshold() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().importance_cull_threshold;
    }

    /**
     * @brief Sets the radius multiplier for frustum culling bounds.
     * @param p_multiplier Multiplier applied to splat bounding radius.
     */
    void set_cull_radius_multiplier(float p_multiplier);

    /** @brief Returns the cull radius multiplier. */
    float get_cull_radius_multiplier() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().cull_radius_multiplier;
    }

    /**
     * @brief Sets extra slack distance for frustum plane culling.
     * @param p_slack Additional distance in world units added to frustum planes.
     */
    void set_cull_frustum_plane_slack(float p_slack);

    /** @brief Returns the frustum plane slack distance. */
    float get_cull_frustum_plane_slack() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().cull_frustum_plane_slack;
    }

    /**
     * @brief Sets the near plane tolerance for depth culling.
     * @param p_tolerance Distance in world units added to the near plane.
     */
    void set_cull_near_tolerance(float p_tolerance);

    /** @brief Returns the near plane tolerance. */
    float get_cull_near_tolerance() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().cull_near_tolerance;
    }

    /**
     * @brief Sets the far plane tolerance for depth culling.
     * @param p_tolerance Distance in world units subtracted from the far plane.
     */
    void set_cull_far_tolerance(float p_tolerance);

    /**
     * @brief Updates the near/far depth range for culling.
     * @param p_near Near plane distance.
     * @param p_far Far plane distance.
     * @note Called automatically by the engine's scene renderer.
     */
    void update_depth_range(float p_near, float p_far);
    float get_cull_far_tolerance() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().cull_far_tolerance;
    }

    /**
     * @brief Sets the minimum screen-space radius for tiny splat culling.
     * @param p_pixels Minimum radius in pixels; splats smaller than this are culled.
     */
    void set_tiny_splat_screen_radius(float p_pixels);

    /** @brief Returns the tiny splat screen radius threshold. */
    float get_tiny_splat_screen_radius() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_state().tiny_splat_screen_radius_px;
    }

    /**
     * @brief Enables or disables opacity-aware bounding (FlashGS optimization).
     * @param p_enabled When true, splat radii are computed based on opacity, reducing tile-Gaussian pairs by ~94%.
     */
    void set_opacity_aware_culling(bool p_enabled);

    /** @brief Returns true if opacity-aware culling is enabled. */
    bool is_opacity_aware_culling() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return false; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().opacity_aware_culling;
    }

    /**
     * @brief Sets the visibility threshold (tau) for opacity-aware culling.
     * @param p_threshold Minimum visible contribution; typical range 0.001-0.05, default 0.01.
     */
    void set_visibility_threshold(float p_threshold);

    /** @brief Returns the visibility threshold for opacity-aware culling. */
    float get_visibility_threshold() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().visibility_threshold;
    }

    /**
     * @brief Enables or disables distance-based probabilistic culling during tile binning.
     * @param p_enabled When true, splats beyond the start distance are probabilistically culled.
     */
    void set_distance_cull_enabled(bool p_enabled);

    /** @brief Returns true if distance-based culling is enabled. */
    bool is_distance_cull_enabled() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return false; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().distance_cull_enabled;
    }

    /**
     * @brief Sets the distance (world units) where distance-based culling starts ramping.
     * @param p_distance Start distance in world units.
     */
    void set_distance_cull_start(float p_distance);

    /** @brief Returns the distance where distance-based culling starts. */
    float get_distance_cull_start() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().distance_cull_start;
    }

    /**
     * @brief Sets the maximum cull probability at far distances (0-1).
     * @param p_rate Maximum cull rate.
     */
    void set_distance_cull_max_rate(float p_rate);

    /** @brief Returns the maximum distance-based cull rate. */
    float get_distance_cull_max_rate() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return 0.0f; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().distance_cull_max_rate;
    }

    /**
     * @brief Enables or disables automatic overflow tuning.
     * @param p_enabled When true, dynamically adjusts culling to prevent tile overflow.
     */
    void set_overflow_autotune_enabled(bool p_enabled);

    /** @brief Returns true if overflow auto-tuning is enabled. */
    bool is_overflow_autotune_enabled() const {
        if (subsystem_state.gpu_culler.is_null()) {
            return false; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_state().overflow_autotune_enabled;
    }

    /**
     * @brief Sets the maximum number of splats to render per frame.
     * @param p_count Maximum splat count (default 2,000,000).
     */
    void set_max_splats(int p_count) override;
    int get_max_splats() const override { return get_performance_settings().max_splats; }

    /**
     * @brief Enables or disables frustum culling.
     * @param p_enabled When true, splats outside the view frustum are culled.
     */
    void set_frustum_culling(bool p_enabled) override;

    /** @brief Returns true if frustum culling is enabled. */
    bool get_frustum_culling() const override {
        if (subsystem_state.gpu_culler.is_null()) {
            return false; // #722 terminal-state default
        }
        return subsystem_state.gpu_culler->get_config().frustum_culling;
    }

    /**
     * @brief Enables or disables async GPU uploads for streaming.
     * @param p_enabled When true, uses async transfers for better performance.
     *
     * This is typically set based on the "optimize_for_gpu" import setting.
     * When disabled, uploads are synchronous which may reduce throughput but
     * can be useful for debugging or on systems with limited async transfer support.
     */
    void set_async_upload_enabled(bool p_enabled) override;

    /** @brief Returns true if async GPU uploads are enabled. */
    bool get_async_upload_enabled() const override;

    /// @}

    /// @name Painterly Rendering
    /// @brief Controls for stylized brush-stroke rendering effects.
    /// @{

    /**
     * @brief Enables or disables painterly rendering mode.
     * @param p_enabled When true, applies brush-stroke post-processing.
     */
    void set_painterly_enabled(bool p_enabled) override;

    /** @brief Returns true if painterly rendering is enabled. */
    bool get_painterly_enabled() const override { return get_painterly_config().enabled; }

    /**
     * @brief Enables low-end mode for painterly rendering.
     * @param p_enabled When true, uses simplified effects for better performance.
     */
    void set_painterly_low_end_mode(bool p_enabled);

    /** @brief Returns true if painterly low-end mode is enabled. */
    bool get_painterly_low_end_mode() const { return get_painterly_config().low_end_mode; }

    /**
     * @brief Enables or disables brush stroke overlay.
     * @param p_enabled When true, renders visible brush strokes.
     */
    void set_painterly_enable_strokes(bool p_enabled);

    /** @brief Returns true if brush strokes are enabled. */
    bool get_painterly_enable_strokes() const { return get_painterly_config().enable_strokes; }

    /**
     * @brief Sets the internal rendering scale for painterly effects.
     * @param p_scale Scale factor (1.0 = full resolution, 0.5 = half resolution).
     */
    void set_painterly_internal_scale(float p_scale);

    /** @brief Returns the painterly internal scale. */
    float get_painterly_internal_scale() const { return get_painterly_config().internal_scale; }

    /**
     * @brief Sets the edge detection threshold for painterly outlines.
     * @param p_threshold Threshold in [0, 1]; lower values detect more edges.
     */
    void set_painterly_edge_threshold(float p_threshold) override;

    /** @brief Returns the painterly edge threshold. */
    float get_painterly_edge_threshold() const override { return get_painterly_config().edge_threshold; }

    /**
     * @brief Sets the edge intensity for painterly outlines.
     * @param p_intensity Multiplier for edge visibility.
     */
    void set_painterly_edge_intensity(float p_intensity);

    /** @brief Returns the painterly edge intensity. */
    float get_painterly_edge_intensity() const { return get_painterly_config().edge_intensity; }

    /**
     * @brief Sets the maximum stroke length in pixels.
     * @param p_length Stroke length in screen pixels.
     */
    void set_painterly_stroke_length(float p_length) override;

    /** @brief Returns the painterly stroke length. */
    float get_painterly_stroke_length() const override { return get_painterly_config().stroke_length; }

    /**
     * @brief Sets the opacity of painterly brush strokes.
     * @param p_opacity Opacity in [0, 1].
     */
    void set_painterly_stroke_opacity(float p_opacity) override;

    /** @brief Returns the painterly stroke opacity. */
    float get_painterly_stroke_opacity() const override { return get_painterly_config().stroke_opacity; }

    /**
     * @brief Sets the gamma correction for painterly output.
     * @param p_gamma Gamma value (typically 2.2 for sRGB).
     */
    void set_painterly_gamma(float p_gamma) override;

    /** @brief Returns the painterly gamma value. */
    float get_painterly_gamma() const override { return get_painterly_config().gamma; }

    /// @}

    /// @name Quality Presets
    /// @{

    /**
     * @brief Applies a named quality preset configuration.
     * @param p_preset Accepted values (case-insensitive):
     *   - "ultra", "quality", "high" - High quality (max splats, LOD bias 0.8)
     *   - "balanced", "medium" - Medium quality (LOD bias 1.0)
     *   - "performance", "low" - Low quality (LOD bias 1.5)
     *
     * @note get_quality_preset() returns normalized names: "ultra", "high", "medium", "low"
     */
    void set_quality_preset(const String &p_preset);
    String get_quality_preset() const;

    /// @}

    /// @name Debug and Benchmarking
    /// @{

    /** @brief Runs sorting performance benchmarks and logs results. */
    void benchmark_sorting_performance();

    /// @}

    /// @name Interactive State
    /// @brief Editor selection and hover visual feedback.
    /// @{

    /**
     * @brief Sets the interactive visual state for editor feedback.
     * @param p_state One of STATE_NORMAL, STATE_HOVERED, STATE_SELECTED, or STATE_DISABLED.
     */
    void set_interactive_state(InteractiveState p_state);

    /** @brief Returns the current interactive state. */
    InteractiveState get_interactive_state() const { return get_interactive_state_config().current_state; }

    /**
     * @brief Enables a highlight effect on the rendered splats.
     * @param p_color Highlight tint color.
     */
    void enable_highlight_effect(const Color &p_color);

    /**
     * @brief Enables an outline effect around rendered splats.
     * @param p_color Outline color.
     * @param p_width Outline width in pixels.
     */
    void enable_outline_effect(const Color &p_color, float p_width);

    /** @brief Removes all interactive visual effects. */
    void remove_visual_effects();

    /// @}

    // Debug overlay controls for projection verification (Issue #125)
    // Getters delegate to DebugOverlaySystem (Phase 8 migration)
    void set_debug_show_tile_bounds(bool p_enabled);
    bool get_debug_show_tile_bounds() const;
    void set_debug_show_splat_coverage(bool p_enabled);
    bool get_debug_show_splat_coverage() const;
    void set_debug_show_overflow_tiles(bool p_enabled);
    bool get_debug_show_overflow_tiles() const;
    void set_debug_show_projection_issues(bool p_enabled);
    bool get_debug_show_projection_issues() const;
    void set_debug_show_white_albedo(bool p_enabled);
    bool get_debug_show_white_albedo() const;
    void set_debug_show_hlod_level_tint(bool p_enabled);
    bool get_debug_show_hlod_level_tint() const;
    void set_debug_show_shadow_opacity(bool p_enabled);
    bool get_debug_show_shadow_opacity() const;
    void set_debug_dump_gpu_counters(bool p_enabled);
    bool get_debug_dump_gpu_counters() const;
    void set_debug_binning_counters_enabled(bool p_enabled);
    bool get_debug_binning_counters_enabled() const;
    void set_debug_pipeline_trace_enabled(bool p_enabled);
    bool get_debug_pipeline_trace_enabled() const;
    void set_perf_capture_force_runtime_statistics(bool p_enabled);
    bool get_perf_capture_force_runtime_statistics() const;
    void set_perf_capture_raster_shader_counters(bool p_enabled);
    bool get_perf_capture_raster_shader_counters() const;
    void set_debug_cull_guardrails_enabled(bool p_enabled);
    bool get_debug_cull_guardrails_enabled() const;
    void set_debug_splat_audit_enabled(bool p_enabled);
    bool get_debug_splat_audit_enabled() const;
    void set_debug_splat_audit_sample_count(int p_count);
    int get_debug_splat_audit_sample_count() const;
    void set_debug_overlay_opacity(float p_opacity) override;
    float get_debug_overlay_opacity() const override { return get_debug_config().overlay_opacity; }
    void set_solid_coverage_enabled(bool p_enabled);
    bool is_solid_coverage_enabled() const { return get_culling_config().solid_coverage_enabled; }
    void set_solid_coverage_alpha_floor(float p_alpha);
    float get_solid_coverage_alpha_floor() const { return get_culling_config().solid_coverage_alpha_floor; }
    void set_debug_show_resolve_input(bool p_enabled);
    bool get_debug_show_resolve_input() const;
    void set_debug_show_resolve_output(bool p_enabled);
    bool get_debug_show_resolve_output() const;

    void reload_pipeline_feature_set();

    // Jacobian diagnostic toggles for radial stretching investigation
    void set_jacobian_bypass_radius_depth_floor(bool p_enabled);
    bool get_jacobian_bypass_radius_depth_floor() const { return jacobian_debug.bypass_radius_depth_floor; }
    void set_jacobian_bypass_j_col2_clamp(bool p_enabled);
    bool get_jacobian_bypass_j_col2_clamp() const { return jacobian_debug.bypass_j_col2_clamp; }
    void set_jacobian_invert_j_col2_sign(bool p_enabled);
    bool get_jacobian_invert_j_col2_sign() const { return jacobian_debug.invert_j_col2_sign; }
    void set_max_conic_aspect(float p_aspect);
    float get_max_conic_aspect() const { return jacobian_debug.max_conic_aspect; }

    /// @name Performance Monitoring
    /// @{

    /**
     * @brief Read-only snapshot consumed by performance monitor callbacks.
     *
     * The snapshot intentionally flattens streaming-system query data so
     * monitor consumers avoid broad direct access to renderer mutable state.
     */
    struct MonitorStreamingSnapshot {
        bool has_streaming_system = false;
        bool has_streaming_data = false;
        bool runtime_ready = false;
        Dictionary streaming_analytics;
        Dictionary vram_debug_stats;
        Dictionary chunk_culling_stats;
        Dictionary lod_debug_stats;
        String route_uid;
        String sort_route_uid;
        bool stage_metrics_valid = false;
        float stage_cull_time_ms = 0.0f;
        float stage_sort_time_ms = 0.0f;
        float frame_sort_time_ms = 0.0f;
        float metrics_gpu_frame_time_ms = 0.0f;
        float metrics_culling_time_ms = 0.0f;
        float metrics_gpu_tile_binning_time_ms = 0.0f;
        float metrics_gpu_tile_prefix_time_ms = 0.0f;
        float metrics_gpu_tile_raster_time_ms = 0.0f;
        float metrics_gpu_tile_resolve_time_ms = 0.0f;
        uint32_t metrics_visible_after_culling = 0;
        uint32_t metrics_rendered_splat_count = 0;
        uint32_t frame_visible_splat_count = 0;
        uint64_t vram_usage_bytes = 0;
        uint32_t chunks_loaded_this_frame = 0;
        uint32_t chunks_evicted_this_frame = 0;
        uint32_t visible_splat_count = 0;
        uint32_t buffer_capacity_splats = 0;
        uint32_t effective_splat_count = 0;
        float visible_chunk_change_ratio = 0.0f;
        float global_lod_blend_factor = 0.0f;
        int global_sh_band_level = 0;
        float lod_hysteresis_zone = 0.0f;
        float lod_blend_distance = 0.0f;
        float lod_distance_multiplier = 1.0f;
        bool sh_compression_metrics_valid = false;
        SHCompressionMetrics sh_compression_metrics;
    };

    /**
     * @brief Builds a read-only streaming/LOD monitor snapshot for tooling.
     */
    MonitorStreamingSnapshot get_monitor_streaming_snapshot() const;

    /**
     * @brief Returns comprehensive rendering statistics.
     * @return Dictionary containing timing, memory, and splat count metrics.
     */
    Dictionary get_render_stats() const override;

    /**
     * @brief Returns debug counters from the tile binning pass.
     * @return Dictionary with projection success rates and rejection stats.
     */
    Dictionary get_binning_debug_counters() const;

    /**
     * @brief Returns metrics from the last sorting pass.
     * @return Dictionary with timing and algorithm info.
     */
    Dictionary get_last_sort_metrics() const;

    /**
     * @brief Returns history of sort metrics for performance analysis.
     * @return Array of SortFrameMetrics dictionaries.
     */
    Array get_sort_metrics_history() const;

    /**
     * @brief Runs sorting benchmarks with various element counts.
     * @param p_sizes Array of element counts to benchmark.
     * @return Array of benchmark results.
     */
    Array run_sort_benchmark(const PackedInt32Array &p_sizes);

    /** @brief Returns the last frame's sorting time in milliseconds. */
    float get_sort_time_ms() const;

    /** @brief Returns the last frame's total render time in milliseconds. */
    float get_render_time_ms() const;

    /** @brief Returns the number of visible splats after culling. */
    uint32_t get_visible_splat_count() const override { return get_frame_state().visible_splat_count.load(std::memory_order_acquire); }

    /**
     * @brief Returns cached overflow tile count from the raster pipeline.
     * @note This is cached data; call get_overflow_stats() to request a fresh readback.
     */
    int get_overflow_tile_count() const;

    /**
     * @brief Returns cached count of clamped overlap records.
     * @note This is cached data; call get_overflow_stats() to request a fresh readback.
     */
    int get_clamped_records() const;

    /**
     * @brief Returns cached count of aggregated overlap records (total overlaps emitted).
     * @note This is cached data; call get_overflow_stats() to request a fresh readback.
     */
    int get_aggregated_count() const;

    /**
     * @brief Returns a dictionary of overflow stats, triggering a GPU readback.
     * @note This may return the previous frame's data if a readback is pending.
     */
    Dictionary get_overflow_stats() const;

    /**
     * @brief Forces a depth sort for the given view transform.
     * @param p_world_to_camera_transform World-to-camera (view) matrix for depth calculation.
     * @note Bypasses sort caching and always performs a fresh sort.
     */
    void force_sort_for_view(const Transform3D &p_world_to_camera_transform);
    void notify_camera_cut() { camera_cut_hint_generation.fetch_add(1, std::memory_order_relaxed); }
    uint64_t get_camera_cut_hint_generation() const { return camera_cut_hint_generation.load(std::memory_order_relaxed); }

    /// @}

    /// @name Engine Integration
    /// @brief Methods called by RendererSceneRenderRD for scene rendering.
    /// @{

    /**
     * @brief Renders Gaussian splats for a scene instance.
     * @param p_render_data Render data from the scene renderer.
     * @note Called automatically by the engine's rendering pipeline.
     */
    void render_scene_instance(RenderDataRD *p_render_data);

    /**
     * @brief Renders Gaussian splats for multiple instances.
     * @param p_render_data Render data from the scene renderer.
     * @param p_instances Array of instance RIDs to render.
     * @note Called by the engine's scene rendering pipeline.
     */
    void render_gaussians(RenderDataRD *p_render_data, const PagedArray<RID> &p_instances);

    /**
     * @brief Renders a directional shadow map into the light's shadow atlas.
     * @param p_light_projection Light projection matrix for the shadow pass.
     * @param p_light_transform Light camera transform (camera-to-world).
     * @param p_atlas_rect Target atlas rectangle for this cascade.
     * @param p_shadow_framebuffer Shadow atlas framebuffer RID.
     * @param p_flip_y Whether the atlas rect should be sampled with a Y flip.
     * @param p_light Scene instance RID (Light3D.get_instance()); invalid RIDs are not accounted per light.
     * @param p_light_type RS::LightType, or -1 for legacy callers without an explicit type.
     * @param p_omni_shadow_mode RS::LightOmniShadowMode, or -1 for non-omni/unknown.
     * @param p_shadow_pass Godot's cascade, cube face or paraboloid pass index; -1 if unknown.
     * @param p_offscreen_only True when no on-screen instance of this renderer casts (the pass came through the scenario's
     *        off-screen casters): a view none of the casting rows reaches is skipped and counted, not drawn.
     * @return True if splat caster depth was written into the atlas rect (HLOD shadow route only; every other
     *         renderer refuses with SHADOW_SKIP_ROUTE_NOT_HLOD:<cause> and writes nothing).
     */
    bool render_shadow_depth_map(const Projection &p_light_projection, const Transform3D &p_light_transform,
            const Rect2i &p_atlas_rect, RID p_shadow_framebuffer, bool p_flip_y, RID p_light = RID(),
            int p_light_type = -1, int p_omni_shadow_mode = -1, int p_shadow_pass = -1, bool p_offscreen_only = false);
    // The scenario of the World3D this renderer is shared in (set once by the scene director when it creates the renderer,
    // before any slot names it). GaussianSplatStorage::gaussian_get_shadow_casters() matches slots to a scenario by it.
    // Out of line on purpose: the class layout is not identical in every TU on MSVC (pointer-to-member sizing), so the
    // field is read and written only in gaussian_splat_renderer.cpp.
    void set_shadow_scenario(RID p_scenario);
    RID get_shadow_scenario() const;
    // Render-thread query: HLOD cube casters run before Godot's cube-to-atlas copy. Other renderers keep their dispatch
    // slot, where every pass refuses (one-route PR-2: no canonical shadow pass).
    bool uses_hlod_shadow_casters() const { return _is_hlod_shadow_route_owner(); }
    // One-route PR-5b (#1599; renderer/hlod_light_view_cut.h): the frame-boundary commit of this scene render's light-view
    // world cuts, one per directional cascade, from the cascades the scene cull formed for the shadow passes that follow
    // (GaussianSplatStorage::gaussian_prepare_light_views). Render thread, before any shadow pass of the render.
    void prepare_hlod_light_views(const gs_light_view_cut::FrameCascades &p_frame);
    // The cut prepare_hlod_light_views() committed for this light (scene instance id) and cascade in this RS frame, or null.
    const GaussianRenderFacadeState::ResourceState::HlodLightViewCut *find_hlod_light_view_cut(uint64_t p_light, uint32_t p_cascade) const;
    // The world row's (row 0) displacement bound of this frame (wind, position effectors), rounded up; negative when invalid.
    real_t hlod_world_row_displacement_margin() const;
    // The physical bytes the light-view world cuts of this frame select against (prepare_hlod_light_views): the device
    // ledger's headroom, plus the route's retiring bytes when the last publication held the frame for FRAME_OVER_BUDGET.
    uint64_t hlod_light_view_physical_budget() const;
    // p_visible: the camera-visible slots; p_scenario_casters: every casting slot of the scenario (off-screen casters
    // included), indexed after the camera's so an on-screen renderer keeps its owner exactly as before.
    static void collect_hlod_shadow_refresh_owners(const PagedArray<RID> &p_visible, const PagedArray<RID> &p_scenario_casters,
            LocalVector<gs_shadow_refresh::Owner> &r_owners);
    static gs_shadow_refresh::LightUpdate prepare_hlod_shadow_light(RID p_light,
            const LocalVector<gs_shadow_refresh::Owner> &p_owners, const Vector3 &p_center, real_t p_range, real_t p_spot_angle);
    static void commit_hlod_shadow_light(RID p_light, const gs_shadow_refresh::LightUpdate &p_update);
    static void forget_hlod_shadow_light(RID p_light);
    const ShadowRenderResult &get_last_shadow_render_result() const { return last_shadow_render_result; }

    /**
     * @brief Renders splats for a specific camera view.
     * @param p_world_to_camera_transform World-to-camera (view) matrix.
     * @param p_cam_projection Camera projection matrix.
     * @param p_render_target Target RID for output.
     * @param p_viewport_size Viewport dimensions in pixels.
     * @return True if rendering was performed (data available and device ready),
     *         false if no gaussian data loaded or rendering device unavailable.
     */
    bool render_for_view(const Transform3D &p_world_to_camera_transform, const Projection &p_cam_projection, RID p_render_target, const Size2i &p_viewport_size) override;

    /**
     * @brief Copies the final rendered texture to a target RID.
     * @param p_render_target Destination render target RID.
     * @param p_viewport_size Viewport dimensions for the copy.
     * @return True if the copy succeeded.
     */
    bool copy_final_texture_to_target(RID p_render_target, const Size2i &p_viewport_size);

    /**
     * @brief Commits rendered content to the scene render buffers.
     * @param p_render_data Render data containing the target buffers.
     */
    void commit_to_render_buffers(RenderDataRD *p_render_data);

    /// @}

    /// @name Camera State
    /// @brief Camera state used by GaussianSplatNode3D for render_scene_instance.
    /// @{

    /**
     * @brief Sets the camera transform for the next render pass.
     * @param p_transform Camera world transform.
     */
    void set_camera_transform(const Transform3D &p_transform) override {
        get_view_state().last_camera_to_world_transform = p_transform;
        get_view_state().last_camera_render_frame = -1; // No rendered frame established by a setter.
    }

    /**
     * @brief Sets the camera projection for the next render pass.
     * @param p_projection Camera projection matrix.
     */
    void set_camera_projection(const Projection &p_projection) override { get_view_state().last_camera_projection = p_projection; }

    /**
     * @brief Updates the streaming system without rendering.
     * @param p_camera_to_world_transform Camera world transform.
     * @param p_projection Camera projection matrix.
     */
    void tick_streaming_only(const Transform3D &p_camera_to_world_transform, const Projection &p_projection);

    /**
     * @brief Applies the engine's clip-space Y flip to a projection (#1159).
     *
     * Returns `correction * p_projection` with
     * `correction.set_depth_correction(p_flip_y, false, false)`: the same
     * LEFT-multiplied correction `RenderSceneDataRD::get_cam_projection()`
     * applies to ordinary geometry (`render_scene_data_rd.cpp:40-45`,
     * `core/math/projection.cpp:787-801`), minus its reverse-Z/remap part,
     * which the gaussian pipeline must not carry (it uses linear view-space
     * depth). It negates the whole clip-Y ROW, `columns[j][1]` for every j.
     *
     * Until #1159 every GS path negated only `columns[1][1]`. The two agree
     * exactly when `columns[0][1]`, `columns[2][1]` and `columns[3][1]` are
     * zero (symmetric perspective, centred orthographic) and diverge otherwise:
     * an off-axis `Projection::set_frustum()` (Camera3D `PROJECTION_FRUSTUM`
     * with `frustum_offset.y != 0`, XR eye projections) writes `columns[2][1]`,
     * a shifted `set_orthogonal()` writes `columns[3][1]`. There the old flip
     * displaced splats vertically against meshes and mirrored the extracted
     * top/bottom cull planes. `columns[0][0]` and `columns[1][1]` -- the
     * entries `shaders/tile_binning.glsl` derives focal_x/focal_y from -- come
     * out identical under both flips, and for p_flip_y == false (or a symmetric
     * matrix) the result equals the old matrix exactly.
     *
     * Used by the render, cull and shadow projections alike, so the three can
     * never disagree on the convention again.
     */
    static Projection apply_flip_y(const Projection &p_projection, bool p_flip_y);

    Projection build_cull_projection(RenderDataRD *p_render_data, const Projection &p_projection) const;
    bool validate_cull_projection_contract(RenderDataRD *p_render_data, const Projection &p_projection,
            const Projection &p_cull_projection, const char *p_context);

    /**
     * @brief Builds the projection actually uploaded to the splat GPU pipeline.
     *
     * Two corrections, and deliberately not a third:
     *
     * - `p_flip_y` is the engine's whole-row clip-Y flip, applied through
     *   `apply_flip_y()` exactly as `build_cull_projection()` and the shadow
     *   pass apply it: `correction * projection` with
     *   `set_depth_correction(flip_y, false, false)`, negating `columns[j][1]`
     *   for every j. Until #1159 this negated only `columns[1][1]`, which
     *   coincides with the engine for a symmetric perspective projection and
     *   diverged for an off-axis frustum (`Projection::set_frustum` writes a
     *   non-zero `columns[2][1]` when the vertical frustum offset is non-zero)
     *   and a shifted orthographic one (`columns[3][1]`).
     * - `p_taa_jitter` is the engine's per-frame temporal jitter, applied as the
     *   same left-multiplied translation `RenderSceneDataRD::get_cam_projection()`
     *   uses (`servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.cpp:40-45`
     *   -> `Projection::add_jitter_offset()`, `core/math/projection.cpp:932-935`).
     *   Composition order is `jitter * (flip * projection)`; the engine builds
     *   one correction holding both (`m[5] = -1` plus the jitter in
     *   `columns[3][0]`/`[3][1]`), and `jitter * flip` is exactly that matrix,
     *   so the whole render projection now equals the engine's
     *   `get_cam_projection()` minus its depth remap, for every projection type.
     *   Ordinary geometry is rendered with that offset, and FSR2 is handed the
     *   same vector and *un-jitters* by it (`thirdparty/amd-fsr2/shaders/
     *   ffx_fsr2_common.h:431-437`). Splats rendered without it are therefore
     *   reconstructed displaced by +jitter every frame -- issue #929.
     * - NOT the engine's reverse-Z/remap depth correction: the gaussian pipeline
     *   carries linear view-space depth, so `Projection::set_depth_correction()`
     *   must stay out of this matrix.
     *
     * Self-gating: `scene_data->taa_jitter` is exactly `(0,0)` unless a temporal
     * stage is active (`servers/rendering/renderer_scene_cull.cpp:2681-2696`
     * only assigns it when the viewport's jitter phase count is non-zero, and
     * `servers/rendering/renderer_viewport.cpp:252-260` leaves that at 0 unless
     * temporal upscaling or TAA is on), and a zero jitter returns the flipped
     * matrix bit-identically -- no matrix multiply is performed at all.
     *
     * Static and free of RenderData so the contract is unit-testable without a
     * GPU; the shadow pass builds its own projections locally and must never be
     * routed through a jittered value (a shadow map has no temporal resolve).
     */
    static Projection build_render_projection(const Projection &p_projection, bool p_flip_y,
            const Vector2 &p_taa_jitter);

    /** @brief Returns the last camera transform. */
    Transform3D get_camera_transform() const override { return get_view_state().last_camera_to_world_transform; }

    /** @brief Returns the last camera projection. */
    Projection get_camera_projection() const { return get_view_state().last_camera_projection; }

    /// @}

    /// @name Output Access
    /// @{

    /** @brief Returns the RID of the final rendered color texture. */
    RID get_final_texture() const override;

    /** @brief Returns true if there is valid rendered content available. */
    bool has_rendered_content() const override;

    /** @brief Returns the internal tile renderer for advanced debugging. */
    Ref<TileRenderer> get_tile_renderer() const { return tile_renderer_state.renderer; }

    /** @brief Returns true if the last viewport copy operation succeeded. */
    bool was_last_viewport_copy_successful() const;

    /** @brief Returns the source size of the last viewport copy. */
    Size2i get_last_viewport_copy_source_size() const;

    /** @brief Returns the destination size of the last viewport copy. */
    Size2i get_last_viewport_copy_dest_size() const;

    /// @}

    void set_debug_show_tile_grid(bool p_enabled) override;
    bool is_debug_show_tile_grid() const override { return get_debug_state().show_tile_grid; }
    void set_debug_show_density_heatmap(bool p_enabled) override;
    bool is_debug_show_density_heatmap() const override { return get_debug_state().show_density_heatmap; }
    void set_debug_show_performance_hud(bool p_enabled) override;
    bool is_debug_show_performance_hud() const override { return get_debug_state().show_performance_hud; }
    void set_debug_show_residency_hud(bool p_enabled) override;
    bool is_debug_show_residency_hud() const override { return get_debug_state().show_residency_hud; }
    void set_debug_show_device_boundaries(bool p_enabled);
    bool is_debug_show_device_boundaries() const { return get_debug_state().show_device_boundaries; }
    void set_debug_show_texture_states(bool p_enabled);
    bool is_debug_show_texture_states() const { return get_debug_state().show_texture_states; }
    void set_debug_compute_raster_policy(int p_policy);
    int get_debug_compute_raster_policy() const;

    // #832 / #839 round 3: THE predicate for "this renderer wants an on-screen
    // debug HUD". Every flag that can produce a HUD section is OR-ed here exactly
    // once, and both consumers read it rather than restating it:
    //
    //   - GaussianSplatNode3D::_update_debug_hud_visibility() decides whether to
    //     create or tear down the GaussianSplatDebugHUDLayer control.
    //   - the four setters above compare it before and after their write, and fire
    //     GaussianSplatSceneDirector::notify_renderer_debug_hud_sources_changed()
    //     when it flips, so a direct renderer-side write through the bound script
    //     API reaches the node that has to draw the thing.
    //
    // A new HUD source therefore has to be added in one place; forgetting it makes
    // the section invisible in BOTH consumers consistently, instead of enabling a
    // flag that renders nothing.
    bool is_debug_hud_source_active() const {
        return is_debug_show_performance_hud() || is_debug_show_residency_hud() ||
                is_debug_show_device_boundaries() || is_debug_show_texture_states();
    }

    /**
     * @brief Returns a comprehensive runtime diagnostics snapshot.
     * @return Dictionary with error stats, timing history, and device info.
     */
    Dictionary get_runtime_diagnostic_snapshot() const;

    /**
     * @brief Returns the last pipeline trace snapshot (events + stage IO) for debugging.
     * @return Dictionary with pipeline events and stage IO summaries.
     */
    Dictionary get_pipeline_trace_snapshot() const;

    /**
     * @brief Returns the pipeline trace snapshot serialized to JSON.
     * @return JSON string containing pipeline events and stage IO summaries.
     */
    String get_pipeline_trace_json() const;

    /**
     * @brief Writes the pipeline trace JSON to a file path.
     * @param p_path Destination file path (e.g. user://pipeline_trace.json).
     * @return Error code indicating success or failure.
     */
    Error dump_pipeline_trace_to_file(const String &p_path) const;

    /**
     * @brief Sets the debug preview visualization mode.
     * @param p_mode One of DEBUG_PREVIEW_OFF, DEBUG_PREVIEW_WIREFRAME, etc.
     */
    void set_debug_preview_mode(DebugPreviewMode p_mode);
    /** @brief IRenderer override - sets debug preview mode using int. */
    void set_debug_preview_mode_int(int p_mode) override { set_debug_preview_mode(static_cast<DebugPreviewMode>(p_mode)); }

    /** @brief Returns the current debug preview mode. */
    DebugPreviewMode get_debug_preview_mode() const { return get_debug_state().preview_mode; }
    /** @brief IRenderer override - returns debug preview mode as int. */
    int get_debug_preview_mode_int() const override { return static_cast<int>(get_debug_state().preview_mode); }

    /**
     * @brief Sets static chunks for hierarchical streaming.
     * @param p_chunks Vector of static chunk definitions.
     */
    void set_static_chunks(const Vector<StaticChunk> &p_chunks) override;
    void set_streaming_config_overrides(const GaussianStreamingSystem::ConfigOverrides &p_overrides);
    GaussianStreamingSystem::ConfigOverrides get_streaming_config_overrides() const;

    /** @brief Clears all static chunk definitions. */
    void clear_static_chunks();

    /** @brief Returns the current static chunk definitions.
     *
     * The static-chunk list lives inside the GPUCuller's CullingState, so an unavailable
     * culler means there are no static chunks to report. Returning an empty list keeps that
     * the caller's business instead of dereferencing null: every consumer already treats an
     * empty list as "nothing resident to publish", whereas the unguarded deref crashed the
     * resident publish path outright (0xC0000005 in
     * ResidentInstanceContractPublisher::publish_resident_direct_data_contract) the moment
     * the GPU-culler-unavailable cascade this accessor sits on actually engaged. (#694)
     */
    const Vector<StaticChunk> &get_static_chunks() const {
        static const Vector<StaticChunk> empty_static_chunks;
        if (!subsystem_state.gpu_culler.is_valid()) {
            return empty_static_chunks;
        }
        return subsystem_state.gpu_culler->get_state().static_chunks;
    }

// Test helper methods. Gated behind TESTS_ENABLED so they are absent from
// release/shipping builds (#725 gated the first seven; this block now covers
// every test-only hook whose definition already lives behind the guard). The
// matching definitions already live behind the same guard (see
// gaussian_splat_renderer.cpp's #ifdef TESTS_ENABLED block and
// render_output_orchestrator.cpp for test_copy_final_output), and every
// caller is a tests/ translation unit that is compiled only under `tests=yes`
// — which is precisely what defines TESTS_ENABLED (modules/gaussian_splatting/SCsub).
// The former "always available to avoid header guard issues" note was stale:
// those already-guarded definitions prove the module builds cleanly with these
// declarations behind the same guard.
#ifdef TESTS_ENABLED
    // p_one_shot (PR-11a-3b-1): the failure refuses one check, then clears itself. The seams (world publication): 1 sort
    // allocation, 2 byte ledger, 3 candidate memory, 4 candidate allocation, 5 candidate identity; 6 snapshot no longer
    // current, 7 world row unavailable (#1669 item 3), 8 node assets not packed (pack refusal), 9 a row names an asset the
    // payload does not pack (rows_refusal).
    void test_set_hlod_publication_failure(int p_failure, bool p_one_shot = false);
    void test_set_hlod_route_limit_override(int64_t p_bytes);
    void test_fill_instance_sort_cache(); // As after a sorted frame, with sort/static_cache_enabled.
    bool test_has_instance_sort_cache() const;
    // PR-11a-3c3 (plan section 3): adds `p_bytes` to the device-wide measurement only (0 = off): foreign bytes the route does
    // not own, the forcing control of the device guard (hlod_device_guard_frames) and of the hold of c4.
    void test_set_hlod_foreign_device_bytes(int64_t p_bytes);
    // The route-owned peak since the last reset (and the reset itself); the classes of the installed world's admission.
    void test_reset_hlod_route_peak();
    // Review P-M3: external sort buffers the route's sorter has adopted (counted as SORT while adopted); 0 since #1697.
    uint64_t test_get_hlod_external_sort_bytes() const;
    // #1674: adds `p_splats` to the frame's draw-list splat count before the capacity check (0 = off), so a test forces the
    // capacity/contract mismatch without a mutation.
    void test_set_hlod_capacity_skew(int64_t p_splats);
    Dictionary test_get_hlod_budget_classes() const;
    // PR-11a-3c1: lowers the limit the object admission at registration checks old + new against (0 = off), so a test
    // refuses an object without also refusing the frame's own views. Never raises it; the admission's arithmetic is unchanged.
    void test_set_hlod_object_admission_limit_override(int64_t p_bytes);
    // PR-11a-3c2 (plan section 3): the validation the max_splats setter runs (hlod_validate_splat_budget with the current LOD
    // mode), no bypass: true when p_splats is valid for the installed world; r_reason its key otherwise; r_selected_splats the
    // validation cut's splats.
    bool test_hlod_validate_splat_budget(int64_t p_splats, String &r_reason, uint64_t *r_selected_splats = nullptr);
    // What decision 10 prices for raising max_splats to p_max_splats (hlod_reserve_growth_fits at the reserve it would fix,
    // r_new_reserve; 0 when it cannot be priced).
    uint64_t test_hlod_reserve_growth_required(int p_max_splats, uint32_t &r_new_reserve);
    // PR-11a-3b-2, owner decision 7 (forcing control of the path (b) gate): the next route-owned frame the route did not
    // draw enters path (b) anyway, once, so a test can prove resident_direct_entries and the route harness see an entry.
    void test_force_path_b_once();
    bool test_take_forced_path_b();
    // PR-11a-3b-2: the publication failure seam's hit count (the runtime refusal proof reads it without a bound atlas).
    int64_t test_get_hlod_publication_failure_hits() const;
    void test_set_storage_buffer_range_override(int64_t p_bytes);
    void test_set_hlod_hold_world_idle(bool p_hold);
    // Test-only (A7b, #1593): the process-wide per-chunk quantization switch, which the project setting only seeds at
    // startup. A HLOD bundle built with the other value rebuilds (resources_changed "quantization"). Returns the previous
    // value. Main thread, between scenes: the render thread reads the global on its next bundle decision.
    static bool test_set_per_chunk_quantization(bool p_enabled);
    // Test-only (Codex P1 on #1571): runs once, right after the objects-only publisher collected its rows, so a test can
    // edit a node in the window between the row collection and the generation the bundle records for those rows.
    std::function<void()> test_hlod_objects_only_after_rows;
    // Test-only (PR-11a-3b-2, owner decision 8): runs once at the start of the emergency brake, so a test can make the
    // prepared bundle stale (an identity change) after the publication decided to keep it and before the brake decides.
    std::function<void()> test_hlod_before_emergency_brake;
    bool test_hlod_publication_refuses(int p_failure);
    Dictionary test_observe_hlod_publication(int64_t p_request_id = 0);
    Dictionary test_hlod_foreign_device_publication();
    Ref<Resource> test_bake_hlod_small_leaf_fixture(const Ref<GaussianData> &p_data);
    void test_disable_gpu_culler();
    void test_disable_rasterizer();
    bool test_copy_final_output(RID p_source, RID p_destination, const Size2i &p_viewport_size);
    void test_force_disable_streaming();
    void test_release_current_streaming_system();
    bool test_has_current_streaming_system() const;
    bool test_has_output_compositor() const;
    RID test_get_cached_render_depth() const;
    uint32_t test_get_output_blit_variant_count() const;
    void test_clear_output_viewport_blit_resources();
    void test_reset_output_viewport_copy_state();
    void test_integrate_final_output(RenderDataRD *p_render_data, RenderSceneBuffersRD *p_render_buffers,
            const RID &p_final_output, RID &r_render_target, const Size2i &p_viewport_size,
            bool p_defer_commit, const RID &p_cached_depth);
    void test_set_test_splats(const Vector<Vector3> &p_positions, const Vector<Vector3> &p_scales = Vector<Vector3>());
    int test_cull_visible_count(const Transform3D &p_world_to_camera_transform, const Projection &p_projection, const Size2i &p_viewport_size);
    // Closes the frame the way the render pipeline does after its stages (finalize_frame_metrics), so the per-frame
    // telemetry snapshot reflects a stage a test drove directly (test_cull_visible_count).
    void test_finalize_frame_metrics();
    SortStageSummary test_sort_for_view(const Transform3D &p_world_to_camera_transform,
            IndexDomain p_input_domain = IndexDomain::GAUSSIAN_GLOBAL);
    void test_set_render_thread_dispatch_timeout_usec(uint64_t p_timeout_usec);
    uint64_t test_get_render_thread_dispatch_timeout_usec() const;
    bool test_dispatch_call_on_render_thread_blocking_without_completion();
    bool test_dispatch_call_on_render_thread_blocking_with_completion();
    // Returns true iff the render-thread dispatch path is currently live —
    // i.e. a future call to _dispatch_call_on_render_thread_blocking()
    // would actually submit a callable to the RenderingServer rather than
    // short-circuit via the early-exit guard. Unlike the bool return of
    // test_dispatch_call_on_render_thread_blocking_without_completion(),
    // this probe does NOT submit anything and cannot be confounded by a
    // wait-for-completion timeout. Callers that need to reason about
    // whether the renderer dtor will dispatch teardown to the render
    // thread or fall through to the synchronous teardown path MUST use
    // this probe rather than the bool return of the dispatch test helper.
    // (Codex PR #386 review, P1.)
    bool test_is_render_thread_dispatch_path_active() const;
    void test_notify_render_thread_dispatch_completed(uint64_t p_request_id);
    void (*test_during_contract)() = nullptr; // Runs on the render thread, while the caller of a world contract waits for it.
    uint64_t test_get_render_thread_dispatch_completed_request_id() const;
    // Installs p_dispatcher as this renderer's render-thread dispatcher and
    // returns the previous one. The caller must swap the original back before
    // the renderer is destroyed (the destructor dispatches teardown).
    std::unique_ptr<IRenderThreadDispatcher> test_swap_render_thread_dispatcher(std::unique_ptr<IRenderThreadDispatcher> p_dispatcher);
#endif // TESTS_ENABLED

    // NOTE: the four test_*_last_teardown_rdm_counts() statics below are
    // intentionally NOT wrapped in the TESTS_ENABLED guard above. Unlike every
    // hook in that block — whose definitions live under
    // gaussian_splat_renderer.cpp's #ifdef TESTS_ENABLED — these four are
    // defined UNCONDITIONALLY (gaussian_splat_renderer.cpp ~1256-1276, along
    // with their backing process-static storage). Gating only the declarations
    // would leave those out-of-line definitions with no matching in-class
    // declaration in a release build and fail to compile. Moving them behind
    // the guard is a separate change that must relocate the definitions and
    // storage under TESTS_ENABLED too.
    //
    // #392 / Codex PR #419 Finding 1: surface the per-instance
    // RenderDeviceManager's last-shutdown owned/tracked RID counts AFTER the
    // renderer has been destroyed. The renderer owns its RDM
    // (subsystem_state.device_manager), shuts it down inside
    // _teardown_resources() — which records get_last_shutdown_owned/tracked
    // counts — and then unref()s it, so the RDM object is gone by the time a
    // lifetime scenario can measure. _teardown_resources() snapshots those
    // counts into a process-static cell right before the unref(); the lifetime
    // fixture reads them back here to feed record_rdm_shutdown_counts().
    //
    // This restores COUNT coverage for renderer-owned RIDs that add no
    // buffer/texture BYTES (compute/render pipelines, shaders, uniform sets,
    // samplers, framebuffers): a leaked pipeline RID leaves the RDM's owned
    // count > 0 at shutdown even though MEMORY_BUFFERS+MEMORY_TEXTURES read 0.
    //
    // Static (not a member) because the storage must outlive the renderer it
    // describes. A scenario calls test_reset_last_teardown_rdm_counts() BEFORE
    // constructing the renderer so the snapshot reflects exactly this
    // renderer's teardown, then reads test_has/owned/tracked AFTER the
    // renderer is destroyed.
    static void test_reset_last_teardown_rdm_counts();
    static bool test_has_last_teardown_rdm_counts();
    static uint32_t test_get_last_teardown_rdm_owned_count();
    static uint32_t test_get_last_teardown_rdm_tracked_count();

    /**
     * @brief Returns the axis-aligned bounding box of the Gaussian data.
     * @return AABB encompassing all loaded splats.
     */
    AABB get_aabb() const;
};

VARIANT_ENUM_CAST(GaussianSplatRenderer::RenderMode);
VARIANT_ENUM_CAST(GaussianSplatRenderer::InteractiveState);
VARIANT_ENUM_CAST(GaussianSplatRenderer::DebugPreviewMode);

#endif // GAUSSIAN_SPLAT_RENDERER_H
