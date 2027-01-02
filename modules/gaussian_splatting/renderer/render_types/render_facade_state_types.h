/**
 * @file render_facade_state_types.h
 * @brief Remaining GaussianSplatRenderer facade state carrier types.
 */

#ifndef GAUSSIAN_RENDER_FACADE_STATE_TYPES_H
#define GAUSSIAN_RENDER_FACADE_STATE_TYPES_H

#include "../../core/gaussian_splat_hlod_runtime_data.h"
#include "../../io/gs_payload_page_store.h"
#include "../device_vram_ledger.h"
#include "../hlod_budget_classes.h"
#include "../hlod_view_texture_costs.h"
#include "../hlod_transparent_order_budget.h"
#include "../hlod_route_clock.h"
#include "../hlod_route_exit.h"
#include "../hlod_route_policy.h"
#include "../hlod_node_streamer.h"
#include "../hlod_cut_telemetry.h"
#include "../hlod_world_instances.h"
#include "../hlod_objects_only.h"
#include "../hlod_shadow_caster_plan.h"
#include "../hlod_shadow_refresh.h"
#include "../hlod_shadow_face_cull.h"
#include "../hlod_shadow_light_view.h"
#include "../hlod_light_view_cut.h"
#include "../hlod_source_counters.h"
#include "../../lod/hlod_auto_route.h"
#include "core/os/mutex.h"
#include "core/math/color.h"
#include "core/math/vector3.h"
#include "core/object/object.h"
#include "core/object/ref_counted.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid.h"
#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "../gaussian_gpu_layout.h"
#include "../gs_region_override_buffer.h"
#include "render_pipeline_io_types.h"
#include "../deferred_deletion_queue.h"
#include "../gpu_performance_monitor.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

class RendererSceneRenderRD;
class TileRenderer;
class RenderDeviceManager;
class DebugOverlaySystem;
class InteractiveStateManager;
class TileRasterizer;
class GPUCuller;
class OutputCompositor;
class GPUSortingPipeline;
class OverflowAutoTuner;
class PainterlyMaterial;
class GsShadowBlitShaderRD;

namespace GaussianRenderFacadeState {

struct DeviceState {
	RendererSceneRenderRD *scene_render = nullptr;
	RenderingDevice *rd = nullptr;
	bool reported_missing_submission_device = false;
	bool reported_missing_render_device = false;
};

// All RIDs in owned[] belong to the enclosing ResourceState. Sort buffers remain
// borrowed from its existing sorting subsystem and never appear in owned[].
struct HlodBundle {
    GaussianRenderPipeline::InstancePipelineBuffers buffers;
    RID owned[16];
    uint32_t owned_count = 0;
    uint64_t device_id = 0;
    uint64_t bytes = 0;
    // Host bytes staged while creating owned[] (gs_hlod_bundle::creation_host_staged_bytes): held by the host, transiently,
    // on top of the device allocation. Diagnostic only; not part of the VRAM ledger.
    uint64_t host_staged_bytes = 0;
    uint64_t generation = 0;
    bool quantized = false;
    // Codex F7: a buffer of this candidate was refused because it exceeds the device's storage-buffer binding range.
    bool binding_range_refused = false;
    Vector<DrawnNodeGPU> draw_entries;
    // #1630: the draw list last uploaded to buffers.visible_chunk_buffer / counter_buffer (its record count and bytes), set
    // by every upload. publish_hlod_bundle() derives the content generation from it, so a re-publication of the same list
    // keeps the generation and a changed list moves it.
    uint64_t draw_list_signature = 0;
    // CPU-only per-chunk geometry/content retained with this bundle and released by hlod_free_bundle.
    LocalVector<gs_shadow_refresh::Geometry> shadow_instance_geometry;
    // #2048: the tables of the instance region as packed (region-local), for the next packing that takes its splats over.
    LocalVector<ChunkMetaGPU> instance_chunks;
    LocalVector<ChunkQuantizationGPU> instance_quantization;
    LocalVector<AssetMetaGPU> instance_assets;
    uint32_t instance_base = 0; // The atlas record where that region begins.
};

struct ResourceState {
    Ref<GaussianSplatHlodRuntimeData> hlod_snapshot;
    String hlod_reason;
    // The reason of the last view the HLOD route refused and how many it refused. hlod_reason is the LAST view's verdict, so
    // a refused second view is otherwise masked by the main view's "active" in the same frame.
    String hlod_last_refusal_reason;
    uint64_t hlod_refused_views = 0;
    // One-route PR-7 (OD-3): LOD-off main views whose leaves cut the view's caps refused (hlod_lod_off_leaves_not_admitted,
    // renderer/hlod_lod_off_cut.h). Also counted in hlod_refused_views. Render thread.
    uint64_t hlod_lod_off_not_admitted_frames = 0;
    // PR-11a-1: the main views refused per reason key (render stat hlod_refused_views_by_reason; every entry is also counted
    // in hlod_refused_views). Since path (c) is gone a refused view of ANY world draws no world splats, so each key counts.
    HashMap<String, uint64_t> hlod_refused_views_by_reason;
    // PR-11a-1: main views refused because they have more than one view (multi-view/XR, view_count != 1), with their own key
    // hlod_view_multiview_unsupported: the renderer-wide skip (#1160) and the route's own gate. Render thread.
    uint64_t hlod_multiview_refused_views = 0;
    // PR-11a-1: the refusal keys already warned about for the current world (one warning per world and reason). Cleared when
    // a different snapshot is installed (render_data_orchestrator.cpp). Render thread.
    HashSet<String> hlod_refusal_warned_reasons;
    float hlod_tau_px = 0.0f;
    uint64_t hlod_owner_key = 0;
    Ref<GaussianSplatHlodRuntimeData> hlod_prepared_snapshot;
    // The P0-absent mode (ADR one-route section 12.7, PR-1; renderer/hlod_objects_only.h): the prepared bundle holds the
    // node instances only, with an empty row 0 and no world cut. hlod_prepared_snapshot is null then. Its bundles are
    // identified by hlod_objects_only_generation (a serial per build) where a world bundle uses the snapshot's object id.
    bool hlod_objects_only = false;
    uint64_t hlod_objects_only_generation = 0;
    uint64_t hlod_objects_only_serial = 0;
    // PR-11a-3b-2: the objects-only bundle was built for a frame whose world route is open but cannot serve it (the edited
    // world's F-2 frame, or the emergency brake): it draws the node instances without the world. Its contract stays current
    // while the world route is open; the next frame's world attempt releases it first. Cleared with the bundle.
    bool hlod_objects_only_omits_world = false;
    // Why a submitted world draws nothing next to the objects of an objects-only bundle (hlod_world_without_snapshot:<cause>),
    // empty when no world was submitted or the world has its cut. Main views that dropped it are counted.
    String hlod_world_producer_reason;
    String hlod_world_producer_warned_reason;
    uint64_t hlod_world_producer_dropped_frames = 0;
    // PR-11a-3c1 (ADR section 13.1): main-view frames with a world snapshot that drew no world record (render stat
    // hlod_world_absent_frames); hlod_world_absent_frame keeps such a frame from being counted twice. Render thread.
    // The frame is the main-view sequence (one per render_scene_instance), not frame_counter: a frame the renderer skips (an
    // empty route frame, a world refused at its admission) does not advance frame_counter, and would be counted only once.
    uint64_t hlod_world_absent_frames = 0;
    uint64_t hlod_world_absent_frame = UINT64_MAX;
    uint64_t hlod_main_view_sequence = 0;
    // #1719: the world node is hidden in the tree (GaussianSplatSceneDirector::is_hlod_world_visible_for_renderer), latched by
    // the last main view that reached prepare_hlod_frame. Such a view draws and casts no world record and keeps the
    // prepared bundle; its light views cut no world. Main views of a hidden world are counted (render stat
    // hlod_world_hidden_frames), never as hlod_world_absent_frames. Render thread.
    bool hlod_world_hidden = false;
    uint64_t hlod_world_hidden_frames = 0;
    // #1313 (GS-COMBINED-1 A1-A3): the per-source counters of the last main view that reached the HLOD route, read from the
    // draw list it uploaded (renderer/hlod_source_counters.h). Published only while their sequence is the latest main view's.
    gs_hlod_sources::ViewCounters hlod_view_counters;
    // The viewport (RenderSceneBuffers instance id, 0 = none) and server frame of the latest main view, so the render stats can
    // read the process-wide splat composite count of exactly that view (gs_hlod_sources::splat_composites()). Render thread.
    uint64_t main_view_viewport_id = 0;
    uint64_t main_view_server_frame = 0;
    // #1313 (L3): lights the last main view's raster did not bind, and that view's main-view sequence (0 = none yet). The
    // render stats publish it only while the sequence is the latest main view's. Render thread.
    uint32_t lights_dropped = 0;
    uint64_t lights_dropped_main_view_sequence = 0;
    // #1313 (B1): main views in which a capacity cut the drawn set (a GPU drop signal advanced: overlap overflow, binning or
    // raster tile cap drops, instance-count overflow), cumulative; truncation_signal_total is the signal sum at the last main
    // view. Published only once a drop-signal readback has completed (a zero without one is not evidence). Render thread.
    uint64_t silent_truncation_frames = 0;
    uint64_t truncation_signal_total = 0;
    // PR-11a-3c1: the object admission at registration (renderer/hlod_budget_classes.h). The refused director asset ids and
    // their retry series (hlod_route_policy.h), keyed by asset generation and active detail settings. Review M2: a refusal
    // is not held for the whole generation; it waits out the device's deferred frees, then backs off.
    // Admissions refused (cumulative), the last one's key and the admission's CPU time (last, max). Render thread, except the
    // refused instance keys (hlod_instance_admission_refused_keys), which get_hlod_instance_refusal() reads under
    // hlod_instance_refusal_mutex.
    LocalVector<uint64_t> hlod_admission_refused_assets;
    gs_hlod_route_policy::RetrySeries hlod_admission_retry;
#ifdef TESTS_ENABLED
    // The names the route's tests read: references into the series, no state of their own.
    const gs_hlod_route_clock::RouteAttempt &hlod_admission_retry_at = hlod_admission_retry.due();
    const uint32_t &hlod_admission_backoff_frames = hlod_admission_retry.wait_length();
    struct HlodSeriesWaiting {
        const gs_hlod_route_policy::RetrySeries &series;
        operator bool() const { return series.waiting(); }
    } hlod_admission_refusal_holding{ hlod_admission_retry };
#endif
    uint64_t hlod_object_admission_refusals = 0;
    String hlod_last_object_admission_refusal;
    uint64_t hlod_object_admission_usec_last = 0;
    uint64_t hlod_object_admission_usec_max = 0;
    // PR-11a-3c1 (review B1): a streamed rebuild candidate prepared next to the kept bundle over several frames. The kept
    // bundle draws (the assets the candidate adds are held out of the admitted set, `assets`, at the director generation
    // `raw_asset_generation`) until the candidate's root is resident; only then is the candidate committed. Every identity
    // change cancels it (its streamer and page store shut down, its RIDs freed). Never waited for on the render thread.
    // Declared order: the page store before the streamer, so destruction drains workers before the store.
    struct HlodPendingCandidate {
        bool active = false;
        gs_hlod_route_clock::ServerFrame resize_frame;
        uint64_t resize_build = 0;
        bool resize_shrink = false;
        bool resize_drawn = false;
        bool bridge_root = false; // Holds the root only: the pool of full size is priced once the old one is gone.
        bool refinement = false; // That pool.
        uint64_t refine_reserve = UINT64_MAX; // hlod_repriced_reserve_bytes from its commit on (UINT64_MAX: left as it is).
        bool donor_root = false; // Shrinks the drawing pool before a paged replacement under a lower G.
        bool borrows_outputs = false; // Takes the kept bundle's draw outputs over at its commit (HlodDrawHandoff).
        HlodBundle relative;
        bool streaming = false;
        uint32_t stream_records = 0;
        uint64_t stream_atlas_bytes = 0;
        uint64_t pool_reserve = UINT64_MAX;
        uint64_t pool_reserve_g = 0;
        uint64_t pool_pixels = 0;
        uint8_t stream_atlas_bound = 0;
        std::unique_ptr<PayloadPageStore> page_store;
        Ref<HlodNodeStreamer> streamer;
        Ref<GaussianSplatHlodRuntimeData> snapshot;
        bool edited = false;
        uint64_t device_id = 0;
        uint64_t raw_asset_generation = 0;
        uint64_t instance_generation = 0;
        uint64_t instance_asset_generation = 0;
        uint32_t rows = 0;
        gs_hlod_bundle::InstanceRegion region;
        gs_hlod_bundle::Rows row_data;
        LocalVector<uint64_t> row_keys;
        uint32_t relative_capacity = 0;
        uint32_t sort_capacity = 0;
        uint64_t grading_generation = 0;
        uint64_t owner_key = 0;
        bool quantized = false;
        uint32_t position_bits = 0;
        uint32_t scale_bits = 0;
        bool quantize_scales = false;
        LocalVector<uint64_t> assets;
        gs_hlod_route_clock::WallTime start_usec;
        uint32_t frames = 0; // Polls so far, at most one per publication attempt.
        String rebuild_reason; // hlod_pending_rebuild_reason of the frame that built it (hlod_last_rebuild_reason at its commit).
        gs_hlod_route_clock::RouteAttempt polled_at;
        bool test_held = false; // TESTS_ENABLED: its streamer's workers are held (hlod_test_hold_candidate_workers).
        // The bundle this one replaces draws meanwhile, by the contract it was accepted with.
        bool holds_accepted() const { return active && !resize_frame.is_set(); }
        // Nothing is built yet, because nothing can be in this frame: the accepted bundle draws exactly what it holds.
        bool waits() const { return active && streamer.is_null(); }
    };
    HlodPendingCandidate hlod_pending_candidate;
    // #1933: a world packed on a worker and uploaded in portions beside the bundle that is drawn. It is no candidate: nothing of it
    // is published before its world is submitted, and the bundle built for it then takes the atlas over. Render thread.
    struct HlodIncomingWorld {
        std::shared_ptr<const gs_hlod_pack::PackedWorld> packed;
        HlodBundle atlas; // Owns the atlas buffer alone.
        uint64_t atlas_records = 0; // The world's, and the tail for the splat objects.
        uint32_t uploaded_records = 0;
        // #1683: a paged world is read while it is drawn. It loads what the views show in a candidate of its own, which is committed
        // when the world is submitted.
        HlodPendingCandidate stream;
        gs_hlod_runtime::ViewSet views; // What the views of the drawn world would show of it.
        struct View {
            uint64_t key = 0;
            bool complete = false;
        };
        LocalVector<View> seen; // The views since the last request.
        gs_hlod_route_clock::WallTime root_usec; // Since then its coarsest level can be drawn.
        // The rejected lower G applies only when the replacement and all retiring bytes fit it together.
        uint64_t lower_g = 0;
        gs_hlod_route_clock::WallTime lower_since;
        bool donor_started = false;
        bool stream_complete = false;
        bool is_complete() const { return packed && (stream_complete || (atlas.owned_count != 0 && uploaded_records == packed->records)); }
        // Whether a whole-tree bundle of this many records takes the atlas over. Only then it is not on the card twice.
        bool can_give_atlas(const GaussianSplatHlodRuntimeData *p_data, const gs_hlod_pack::Params &p_params, uint64_t p_records, uint64_t p_device) const {
            return is_complete() && atlas.owned_count != 0 && packed->is_for(p_data, p_params) && atlas_records == p_records && atlas.device_id == p_device;
        }
    };
    HlodIncomingWorld hlod_incoming;
    uint64_t hlod_committed_world = 0; // Snapshot instance id of the last committed world bundle; a release keeps it.
    // During a streamed resize a camera can render into the existing grid
    // while the requested grid and the old atlas cannot coexist. The full
    // destination is always composited anew, never taken from frame history.
    struct HlodResize {
        uint64_t viewport = 0;
        Vector2i raster;
        // A failed attempt beside this pool gets one retry for retiring
        // bytes. A repeated failure uses ordinary admission on this view.
        gs_hlod_route_clock::DeviceFrame retry;
        Vector2i release_first;
        bool eligible = false;
        bool shrink_pool = false;
        // The pool gives way before the larger grid `gave_way`, once for each grid a view fills: it is not refined before the view has its own.
        bool pool_first = false;
        Vector2i gave_way;
        bool composite = false;
        uint64_t scaled_frames = 0;
        uint64_t roots = 0;
        uint64_t shadow_transfers = 0;
        uint64_t cancelled = 0;
    } hlod_resize;
    // Pending candidates committed after their root became resident (hlod_candidate_root_primes), cancelled before
    // (hlod_candidate_root_prime_failures), and how long the last / longest one waited (frames and wall time).
    uint64_t hlod_candidate_root_primes = 0;
    uint64_t hlod_candidate_root_prime_failures = 0;
    uint64_t hlod_candidate_root_prime_usec_last = 0;
    uint64_t hlod_candidate_root_prime_usec_max = 0;
    uint32_t hlod_candidate_root_prime_frames_last = 0;
    uint32_t hlod_candidate_root_prime_frames_max = 0;
    // The pending candidate's poll per frame (CPU time, last and max) and the render-thread waits on its unfinished jobs it
    // made (HlodNodeStreamer::get_blocking_waits(); 0 by design, review B1).
    uint64_t hlod_candidate_poll_usec_last = 0;
    uint64_t hlod_candidate_poll_usec_max = 0;
    uint64_t hlod_candidate_blocking_waits = 0;
    // CPU time of the last candidate build (ledger pricing, bundle and streamer creation, tables, upload), before its commit.
    uint64_t hlod_candidate_build_usec_last = 0;
    bool has_hlod_prepared_bundle() const { return hlod_prepared_snapshot.is_valid() || hlod_objects_only; }
    // Package E1: why the last paged provisioning attempt failed (empty = fine); the warmup reasons report it instead of hiding it.
    String hlod_paged_provision_reason;
    // PR-11a-3b-1: the same for every other frame the route can own (whole-tree world, objects-only bundle); the ledger
    // refusals of the publication name it instead of the generic warm-up reason.
    String hlod_provision_reason;
    // The HLOD route's one bundle. PR-11a-1 deleted path (c), the canonical GPU-culled whole-tree bundle: a view the route
    // refuses draws no world splats, for a whole-tree world exactly as for a streamed one.
    HlodBundle hlod_relative;
    // Node streaming (package D): when the whole tree does not fit the atlas budget the relative bundle's atlas holds
    // `hlod_stream_atlas_records` splats, and the streamer decides which nodes are resident. Empty/false for the whole-tree
    // bundle (its atlas holds every leaf and parent).
    bool hlod_streaming = false;
    uint32_t hlod_stream_atlas_records = 0;
    // BV-17: the streamed atlas byte limit the last streamed publication priced its pages against, and what bound it
    // (DeviceVramLedger::StreamedAtlasBound). Published as hlod_stream_atlas_limit_bytes / _bound; 0 / NONE otherwise.
    uint64_t hlod_stream_atlas_limit_bytes = 0;
    uint8_t hlod_stream_atlas_limit_bound = 0;
    // Render-thread-owned V4 runtime service. Declared before the streamer so
    // destruction drains workers before the store. Explicit teardown keeps the
    // same order; worker calls use the store's own mutex, never this owner slot.
    // One service per active bundle, never a process-global decoded cache.
    std::unique_ptr<PayloadPageStore> hlod_page_store;
    Ref<HlodNodeStreamer> hlod_streamer;
    // Package F1: the last committed edited snapshot. It outlives the streamer and the prepared bundle: a rebuild (device
    // loss, a failed commit, a setting change) serves it again instead of the unedited world, and a frame that cannot be
    // served from it draws nothing with an hlod_edit_* reason (ADR 14.5: no submission after a confirmed edit may
    // redisplay the old content). Cleared when a different world is prepared.
    Ref<GaussianSplatHlodRuntimeData> hlod_committed_edit;
    // The pages the views and the whole of an edited world needed when its last streamer went (#1899). 0: not known.
    uint64_t hlod_edited_base_views = 0, hlod_edited_base_world = 0;
    uint64_t hlod_edited_base_source = 0; // The source world they belong to.
    uint64_t hlod_edit_owner_key = 0;
    uint64_t hlod_world_key = 0;
    uint64_t hlod_edit_world_key = 0;
    int hlod_edit_probe_phase = 0;
    uint64_t hlod_edit_rebuilds = 0; // Streamer (re)builds that served a committed edit (diagnostics).
    uint64_t hlod_edit_forced_frames = 0; // Frames whose cut replaced a stale ancestor.
    uint64_t hlod_edit_blank_frames = 0; // Frames that drew nothing because the edited world could not be served.
    // PR-11a-3b-2 (F-2): blank frames of an edited world whose other instances the objects-only bundle drew (cumulative).
    uint64_t hlod_edit_objects_only_frames = 0;
    // PR-11a-3b-2: the emergency brake (renderer/hlod_route_exit.h). The last cause as hlod_emergency_brake:<cause> (empty
    // until the first brake), the frames that braked, what the last brake did, and the causes already warned about (one
    // warning per cause). Render thread.
    String hlod_emergency_brake_reason;
    uint64_t hlod_emergency_brake_frames = 0;
    String hlod_emergency_brake_action;
    HashSet<String> hlod_emergency_brake_warned_causes;
    // PR-11a-3b-2 (owner decision 9): route-owned frames without a usable render target, refused with
    // hlod_view_no_render_target and nothing drawn (cumulative, no warning per frame).
    uint64_t hlod_view_no_render_target_frames = 0;
    // Set by the renderer for the duration of one publication when the frame has no usable render target. Render thread.
    bool hlod_frame_without_render_target = false;
    String hlod_edit_event;
    String hlod_edit_probe_result;
    bool hlod_edit_probe_done = false;
    uint32_t hlod_stream_ready_frames = 0;
    uint32_t hlod_stream_loading_frames = 0;
    uint32_t hlod_stream_first_ready_frame = 0;
    uint64_t hlod_stream_frames = 0;
    uint32_t hlod_stream_nonresident_drawn = 0; // Must stay 0: a drawn node that is not resident-ready.
    uint64_t hlod_origin_revision = 0; // Revision of the last uploaded HLOD draw list (diagnostics)
    // Publications of the route's bundle (render stat hlod_content_generation): every publish_hlod_bundle() that binds it,
    // whether or not its content changed. The content generation itself (buffers.hlod_content_generation and
    // instance_pipeline_content_generation) moves only with the content or the budget (#1630).
    uint64_t hlod_content_serial = 0;
    uint64_t hlod_budget_bound_frames = 0;
    uint64_t hlod_object_tail_overflow_rebuilds = 0; // Cumulative fallback warnings, once per snapshot/asset generation.
    // Why the last HLOD bundle build happened, "<ContractChangeReason>:<branch>" of the stale-contract check that released the
    // previous bundle, or "no_prepared_bundle" when none was held (first build, or released elsewhere), and the renderer
    // frame of that build (render stats hlod_last_rebuild_reason / hlod_last_rebuild_frame). Render thread.
    String hlod_pending_rebuild_reason;
    String hlod_last_rebuild_reason;
    gs_hlod_route_clock::RendererFrame hlod_last_rebuild_frame{ 0 };
    uint64_t hlod_tail_warned_snapshot = 0, hlod_tail_warned_asset_generation = 0;
    uint64_t hlod_root_dropped_frames = 0;
    uint64_t hlod_cpu_cut_usec = 0;
    uint64_t hlod_cpu_prepare_usec = 0; // View admission, selection and draw-list upload; CPU elapsed only.
    uint64_t hlod_view_epoch = 0;
    uint32_t hlod_visited_nodes = 0;
    uint32_t hlod_selected_nodes = 0;
    uint32_t hlod_drawn_nodes_paged = 0;
    uint32_t hlod_drawn_nodes_contiguous = 0;
    uint64_t hlod_drawn_nodes_paged_total = 0;
    uint64_t hlod_drawn_nodes_contiguous_total = 0;
    HlodCutTelemetry hlod_cut_telemetry; // Last main cut, render-thread-owned, no selection input.
    uint32_t hlod_selected_parents = 0;
    uint64_t hlod_selected_splats = 0;
    double hlod_estimated_records = 0.0;
    bool hlod_active = false;
    bool hlod_frame_active = false;
    uint64_t hlod_tile_stage_refused_frames = 0; // Admitted as active, then refused by the tile stage (drew nothing).
    DeviceVramLedger device_vram_ledger; // The one device VRAM ledger (D-11). Render thread writes; snapshots from any thread.
    // Bytes of released HLOD bundles (cumulative): the bundle source's freed counter in hlod_route_ledger (PR-11a-3c3).
    uint64_t hlod_retired_bytes = 0;
    // PR-11a-3c3 (plan section 4, K2): the route's own bytes, the basis of G. Bundle bytes created so far (cumulative; live =
    // this - hlod_retired_bytes). Sampled on every measurement (GaussianSplatRenderer::get_hlod_owned_byte_upper_bound), so it
    // is mutable for that const reader. Render thread.
    mutable RouteOwnedLedger hlod_route_ledger;
    mutable gs_hlod_budget::TransparentOrder hlod_transparent_order;
    uint64_t hlod_bundle_allocated_bytes = 0;
    // The device-wide measurement of the last sample (the guard's input, and the foreign share next to the peak).
    mutable uint64_t hlod_device_bytes_last = 0;
    mutable uint64_t hlod_route_measure_usec_last = 0;
    mutable uint64_t hlod_route_measure_usec_max = 0;
    // Review P-m2: the measurement's cost per frame (sum and calls of the frame in progress; the last completed frame's
    // published), and review K-m4: the device the ledger counts for (a device change clears it).
    mutable gs_hlod_route_clock::DeviceFrame hlod_route_measure_frame;
    mutable uint64_t hlod_route_measure_frame_usec = 0;
    mutable uint64_t hlod_route_measure_frame_calls = 0;
    mutable uint64_t hlod_route_measure_prev_frame_usec = 0;
    mutable uint64_t hlod_route_measure_prev_frame_calls = 0;
    mutable uint64_t hlod_route_measure_frame_usec_max = 0;
    mutable uint64_t hlod_route_ledger_device = 0;
    uint64_t hlod_device_guard_grid_resizes = 0; // Review K-m1: view grids resized under the device guard (never held).
    // PR-11a-3c3 (plan section 2.3): the route budget G (gs_hlod_budget::route_budget), the setting it was read from, and the
    // admission of the installed world against it (classes, kind, reason). Main thread at install (the existing contract
    // pattern), render thread in frames.
    uint64_t hlod_budget_g_bytes = 0;
    int64_t hlod_budget_g_setting_mb = 0;
    gs_hlod_budget::BudgetSource hlod_budget_g_source = gs_hlod_budget::BudgetSource::DEVICE_LIMIT;
    gs_hlod_budget::WorldAdmission hlod_world_admission = gs_hlod_budget::WorldAdmission::UNKNOWN;
    String hlod_world_admission_reason;
    gs_hlod_budget::Classes hlod_budget_classes;
    uint64_t hlod_world_admissions = 0;
    uint64_t hlod_world_admission_refusals = 0;
    String hlod_world_admission_last_refusal; // The key of the last refused admission (a refused submission included).
    uint64_t hlod_world_admission_usec = 0;
    uint64_t hlod_world_admission_usec_max = 0;
    // The snapshot a world admission refused (no world route for it until another snapshot, G or max_splats).
    uint64_t hlod_world_admission_refused_snapshot = 0;
    // Lane G (audit Codex-6): what the refused admission priced besides G: the objects (the prepared bundle's asset generation
    // and region) and max_splats. A change of it admits the refused world again (readmit_hlod_world_for_budget_change), and so
    // does another size of its view (hlod_budget_classes.inputs.view_pixels, #1934).
    uint64_t hlod_world_admission_refused_pricing = 0;
    // PR-11a-3c3: the device-wide guard. Frames whose device-wide measurement was above L: the route held and grew nothing.
    uint64_t hlod_device_guard_frames = 0;
    // #1674: frames whose draw list named more splats than the bundle's splat refs or the sort buffers hold (refused).
    uint64_t hlod_capacity_mismatch_frames = 0;
    // PR-11a-3c4 (plan section 2.4): G at run time. A changed setting re-admits the installed world; a refused change keeps
    // G_old (hlod_budget_change_refused:<class>) until the setting changes again.
    int64_t hlod_budget_g_refused_setting_mb = -1;
    // A smaller pool is prepared under the installed limit. Keep that limit
    // until the released pool has actually retired.
    struct BudgetReduction {
        uint64_t target = 0;
        gs_hlod_route_clock::WallTime since;
        bool started = false;
    } hlod_reduction;
    String hlod_budget_change_last_refusal;
    uint64_t hlod_budget_change_refusals = 0;
    uint64_t hlod_budget_readmissions = 0;
    // The emergency brake's backoff (P-M6): the cause and switches of the last brake, and its retry series
    // (hlod_route_policy.h), whose fingerprint is the snapshot, G, the requested view and the objects.
    gs_hlod_route_exit::BrakeCause hlod_last_brake_cause = gs_hlod_route_exit::BrakeCause::COUNT;
    bool hlod_last_brake_allow_hold = true;
    bool hlod_last_brake_allow_objects_only = true;
    gs_hlod_route_policy::RetrySeries hlod_brake_retry;
#ifdef TESTS_ENABLED
    const uint32_t &hlod_brake_latch_streak = hlod_brake_retry.streak(); // The name the route's tests read.
#endif
    // The publication attempts of this route: the clock of every wait above and of the pending candidate's poll.
    gs_hlod_route_clock::RouteClock hlod_route_clock;
    uint64_t hlod_brake_retry_skipped_frames = 0;
    uint64_t hlod_brake_retry_attempts = 0;
    // Review S1 (PR #1677): publication attempts that ran a candidate attempt (past the hold and the backoff wait), latch key
    // changes included; the M2 property counts these, not streak transitions.
    uint64_t hlod_brake_candidate_attempts = 0;
    // FRAME_OVER_BUDGET (C-B3): frames whose route-owned bytes exceeded G at publication, and of them the ones held.
    uint64_t hlod_frame_over_budget_frames = 0;
    uint64_t hlod_frame_over_budget_held_frames = 0;
    // Of them the ones over G by the route's own live bytes: not held; the attempt re-prices the pool against G (C-B3).
    uint64_t hlod_frame_over_budget_repriced_frames = 0;
    bool hlod_frame_over_budget_repricing = false; // Set for the publication attempt of a re-priced frame only.
    uint64_t hlod_repriced_grid_releases = 0; // Re-pricings that braked and released the tile grid (#1619 pattern).
    // Owner decision 16 (Option B): in a re-priced frame whose released bytes still retire (the route over G by its own bytes;
    // a view's grid-growth re-pricing stays strict), an objects-only bundle of at most
    // the margin (5 % of G) is priced against G minus the LIVE bytes, so the objects keep drawing (decision 8); the route then
    // exceeds G by at most those bytes, for the retire window only. Larger, it is priced strictly (G minus all route bytes).
    // Counted: the builds beside the retiring bytes, the strict refusals over the margin, the largest such bundle, and the
    // frames whose objects drew nothing because a brake found no room for them (hlod_objects_dark_frames).
    // The margin the installed objects-only bundle was built beside retiring bytes with (0 = priced strictly): while those bytes
    // retire, its frames draw within G plus this margin and grow nothing, like a held frame.
    uint64_t hlod_objects_only_margin_beside = 0;
    uint64_t hlod_objects_only_margin_builds = 0;
    uint64_t hlod_objects_only_margin_refusals = 0;
    uint64_t hlod_objects_only_margin_bytes_max = 0;
    uint64_t hlod_objects_dark_frames = 0;
    // Plan section 2.4 (resize growth): the grid bytes a streamed view was refused for (hlod_view_size_memory_limit, the grid
    // could not grow next to the pool). The next publication re-prices the pool with them counted, so the pool shrinks first
    // and the grid is allocated after it, inside G. Consumed by that publication; during its attempt they are
    // hlod_frame_over_budget_growth_bytes.
    uint64_t hlod_view_growth_bytes = 0;
    uint64_t hlod_frame_over_budget_growth_bytes = 0;
    // #1716: what the requested view still allocates after this attempt's pool is built (hlod_view_need), computed at every
    // attempt from what is allocated then, so it outlives neither the view nor a release. Nonzero during the attempt only.
    uint64_t hlod_attempt_view_need_bytes = 0;
    uint64_t hlod_view_growth_repriced_frames = 0; // Re-pricings for a view's grid growth (of hlod_frame_over_budget_repriced_frames).
    // The streamed pool's reserve a re-pricing measured (G minus it is the pool's share), and the G it applies under.
    uint64_t hlod_repriced_reserve_bytes = UINT64_MAX;
    uint64_t hlod_repriced_reserve_g = 0;
    // Review H1 (PR #1677 round 1): a re-priced pool is priced against G minus all the route's bytes, the bundle it released
    // (retiring) included, so it is small. Once that retire window has passed (the RenderingDevice frame index of the re-pricing
    // plus its frame delay), one rebuild can refine the provisional pool. Unset: none pending.
    gs_hlod_route_clock::DeviceFrame hlod_repriced_refine_frame;
    // #1716: the first pool built after a re-pricing may be refined once (open from the re-pricing to that pool), and what still
    // retired when it was built: bytes the pool did without, free a few frames later.
    bool hlod_repriced_refine_open = false;
    uint64_t hlod_repriced_refine_retiring_bytes = 0;
    uint64_t hlod_repriced_refines = 0; // Refinement rebuilds started (render stats hlod_repriced_refines).
    // A refinement whose price gives no larger pool builds nothing and waits this many device frames (0: not postponed yet).
    uint32_t hlod_repriced_refine_wait = 0;
    uint64_t hlod_repriced_refines_postponed = 0;
    uint64_t hlod_repriced_root_prime_usec_last = 0, hlod_repriced_root_prime_usec_max = 0; // Review P-M1: the synchronous root's cost.
    gs_hlod_budget::ViewTextureLayout hlod_requested_layout;
    gs_hlod_budget::ViewTextureLayout hlod_previous_single_view_layout;
    bool hlod_single_view_this_frame = false;
    gs_hlod_budget::ViewTextureCosts hlod_view_texture_costs;
    uint64_t hlod_output_copy_bytes = 0; // The copy of its output image that a view composited there still has to allocate, beside the internal one.
    gs_hlod_route_clock::ServerFrame hlod_view_size_changed_frame; // The last server frame whose view asked for another grid than the held one, until the copies of the size before are released.
    gs_hlod_budget::ViewExtent hlod_view_extent; // Of the last provisioned frame. Review P-H2: `allocated` is a backoff latch key.
    gs_hlod_route_clock::ServerFrame hlod_grid_filled_frame; // The last server frame in which a view filled the grid,
    gs_hlod_route_clock::WallTime hlod_grid_filled_time; // and when that was.
    // Review H2 (PR #1677 round 1, scope): F prices one route view. A second view of another size provisioned in the same
    // RenderingServer frame (the compositor's frame number) is counted (render stats hlod_route_multi_view_frames) and warned once
    // by name; multi-view pricing is a follow-up.
    gs_hlod_route_clock::ServerFrame hlod_requested_view_server_frame;
    uint64_t hlod_route_multi_view_frames = 0;
    gs_hlod_route_clock::ServerFrame hlod_views_differ_frame; // The last server frame with views of two drawn sizes, in one grid or not.
    gs_hlod_route_clock::ServerFrame hlod_two_view_sizes_frame; // The last server frame that asked for two sizes.
    // The smallest pool of this world (the root's pages) with the objects it holds now, without the fixed scratch, and the
    // splat capacity it was priced for (hlod_note_root_pool): whether a view fits next to it is then known before a pool is given up for the view.
    uint64_t hlod_root_pool_world = 0, hlod_root_pool_bytes = 0, hlod_root_pool_atlas_bytes = 0;
    uint32_t hlod_root_pool_capacity = 0;
    uint64_t hlod_view_growth_refused_frames = 0; // Growths not re-priced for: the root does not fit next to that view.
    // #1716: the largest view asked for (its allocated size) in that server frame and in the one before it (zero: none). A pool is priced for it too,
    // so that a second, smaller view of the same frame does not spend the larger one's room.
    Vector2i hlod_largest_view_size, hlod_largest_view_size_before;
    // #1716: attempts that refused the view by calculation alone (hlod_view_size_memory_limit): the root fits G, the root next to
    // what this view still allocates does not, and no object would draw. No brake, so no backoff: the next attempt calculates
    // again. With the CPU time of the whole attempt.
    uint64_t hlod_view_need_refusals = 0;
    uint64_t hlod_view_need_refusal_usec_last = 0, hlod_view_need_refusal_usec_max = 0, hlod_view_need_refusal_usec_total = 0;
    uint64_t hlod_scratch_sizes_released = 0; // Compositor scratch textures released because no view uses their size any more.
    // Lane G (audit A2-3): the last publication attempt held the frame for FRAME_OVER_BUDGET. Read by the main view
    // (prepare_hlod_frame) and the light views (hlod_light_view_physical_budget) of the frame that publication drew; reset by
    // the next attempt. A flag of the attempt, not a stored clock value: the light views compared one with another clock.
    bool hlod_frame_over_budget_held = false;
    // The streamed pool's reserve G - W as last applied, and the G it was applied under.
    uint64_t hlod_pool_reserve_bytes = UINT64_MAX;
    uint64_t hlod_pool_reserve_g = 0;
    bool hlod_pool_budget_lowered = false; // This pool replaced one of the same world under a larger G; its refinement keeps that.
    uint64_t hlod_pool_settled_room = UINT64_MAX; // Free under G once this pool's price was settled (pool_room_grew). UINT64_MAX: not yet.
    uint64_t hlod_pool_reserve_view_pixels = 0; // Review P-L3: the view pixels of the classes the reserve was applied with.
    uint64_t hlod_budget_pool_stride_bytes = 0; // Review P-M1: a pool record's atlas stride and per-record scratch.
    uint64_t hlod_budget_pool_scratch_bytes_per_record = 0;
    // Review P-m6 (plan section 2.3): the largest overlap-record demand the frames of the installed world asked for (also when
    // R_F bounded it), and the world it was measured for. The next admission of the same world prices R_F from
    // max(seed, this); a growth above R_F is bounded and counted (hlod_overlap_rf_bound_frames).
    // A demand above R_F first re-admits the installed world under the same G with this peak (R_F = max(seed, measured)):
    // admitted with the same kind, R_F, F and W follow (hlod_overlap_readmissions); refused, R_F stays and bounds the storage
    // (hlod_overlap_readmission_refusals). One attempt per new peak of a world (hlod_overlap_readmit_peak_records).
    uint64_t hlod_overlap_demand_peak_records = 0;
    uint64_t hlod_overlap_demand_peak_snapshot = 0;
    uint64_t hlod_overlap_rf_bound_frames = 0;
    uint64_t hlod_overlap_readmit_peak_records = 0;
    // Review S2 (PR #1677): admissions priced at the bare overlap peak because peak + 10 % did not fit G.
    uint64_t hlod_overlap_window_fallbacks = 0;
    uint64_t hlod_overlap_readmit_snapshot = 0;
    // Lane G (audit Codex-8): the last re-admission of hlod_overlap_readmit_peak_records was refused (its +10 % is not tried again).
    bool hlod_overlap_readmit_refused = false;
    uint64_t hlod_overlap_readmissions = 0;
    uint64_t hlod_overlap_readmission_refusals = 0;
    bool hlod_device_guard_warned = false;
    // The prepared bundle's director generations (renderer/hlod_bundle_rows.h): the row generation names the uploaded row
    // content (a change re-uploads the rows), the asset-set generation what the bundle packs (a change rebuilds it).
    uint64_t hlod_instance_generation = 0;
    uint64_t hlod_instance_asset_generation = 0;
    // Render-thread-only failure history; zero means no failed incremental refresh.
    uint64_t hlod_instance_refresh_failed_asset_generation = 0;
    uint32_t hlod_instance_rows = 0; // Instance (and grading) rows of both prepared bundles; row 0 is the world.
    // PR1b (world + node instances in one frame, renderer/hlod_world_instances.h). Render-thread state of the prepared
    // bundles: the packed node assets (instance region), the rows as last uploaded (CPU copy: the per-view instance draw
    // records take their T from it) with each row's stable instance key, and the splat-ref capacities the bundles were
    // built for.
    gs_hlod_bundle::InstanceRegion hlod_instance_region;
    // #2048: a view, the sorter or the device needs memory that unused assets hold: the next publication packs without them.
    bool hlod_unused_assets_yield_asked = false; // By a frame. In force with the next publication: a frame keeps the contract it began with.
    bool hlod_unused_assets_yield = false;
    uint64_t hlod_instance_region_extensions = 0; // Changes that packed only what the atlas lacked (#2048).
    uint64_t hlod_instance_region_keeps = 0; // Changes of the drawn objects that packed nothing.
    gs_hlod_bundle::Rows hlod_instance_row_data;
    LocalVector<uint64_t> hlod_instance_row_keys;
    // #1313: the scene's visible objects the prepared rows do not hold, as world spheres (xyz, radius); rebuilt only when
    // the scene's rows, the admitted asset set or the prepared rows changed (hlod_unprepared_objects_in_view).
    LocalVector<Plane> hlod_unprepared_spheres;
    uint64_t hlod_unprepared_key = 0;
    uint32_t hlod_relative_capacity = 0;
    uint64_t hlod_remap_asset_generation = 0;
    // The world contract's view splat cap and the clamped max_splats it came with (get_hlod_view_splat_cap).
    int hlod_view_splat_cap = 0;
    int hlod_view_splat_cap_clamped = 0;
    // PR-11a-3c2 (plan section 2.2, K3): the route's splat reserve K_res (gs_hlod_bundle::splat_reserve) and the world it
    // was admitted for (the snapshot's identity, or HLOD_OBJECTS_ONLY_RESERVE_KEY for an objects-only bundle). Every bundle
    // capacity, the sort buffers and the overlap seed are sized from it. It sinks only when another world is admitted;
    // it rises when a need outgrows it (hlod_route_splat_reserve_regrowths) or max_splats is raised above it (owner
    // decision 10: hlod_route_splat_reserve_beside_builds, the sort rebuilt next to the old one). Render thread.
    uint32_t hlod_route_splat_reserve = 0;
    uint64_t hlod_route_splat_reserve_key = 0;
    uint32_t hlod_reserve_detail_divisor = 1;
    gs_hlod_route_policy::Fingerprint max_splats_latch_detail;
    uint64_t hlod_route_splat_reserve_admissions = 0;
    uint64_t hlod_route_splat_reserve_regrowths = 0;
    uint64_t hlod_route_splat_reserve_beside_builds = 0;
    // PR-11a-3c2 (plan section 2.2, K4/K5): the validation of a splat budget against the world's real cut
    // (GaussianSplatRenderer::hlod_validate_splat_budget): its own preallocated selector history, the last result (a cache
    // keyed by snapshot, residency fingerprint, budget and LOD mode), its CPU time and counts. Never run in a frame.
    gs_hlod_runtime::CutHistory hlod_validation_history;
    uint32_t hlod_validation_history_nodes = 0;
    struct HlodSplatValidation {
        bool valid = false;
        uint64_t snapshot = 0;
        uint64_t residency = 0;
        uint64_t splats = 0;
        bool lod_enabled = true;
        bool result = false;
        uint64_t selected_splats = 0;
        String reason;
    } hlod_splat_validation;
    uint64_t hlod_budget_validations = 0;
    uint64_t hlod_budget_validation_cache_hits = 0;
    uint64_t hlod_budget_validation_usec_last = 0;
    uint64_t hlod_budget_validation_usec_max = 0;
    // The world's coarsest complete cut (splats_min of the plan): the world's floor in the object share
    // (gs_hlod_bundle::object_share_splats). One slot per LOD mode ([1] LOD on: the coarsest cut; [0] LOD off: every leaf),
    // keyed by the snapshot only: the coarsest cut does not depend on the budget validated (review M2: a validation of a
    // value that was then refused must not move the floor of the accepted one). WORLD_MIN_UNKNOWN until one ran.
    struct HlodWorldMinSlot {
        uint64_t snapshot = 0;
        uint64_t splats = gs_hlod_bundle::WORLD_MIN_UNKNOWN;
    } hlod_world_min[2];
    // The floor the reserve K_res was fixed with (hlod_latch_splat_reserve): the frame never takes a smaller one for the
    // same reserve, so a later validation cannot grow the objects' share past what the reserve holds (lowering max_splats
    // stays inside the reserve). The floor the last frame used (render stat hlod_world_min_splats).
    uint64_t hlod_route_splat_reserve_world_min = gs_hlod_bundle::WORLD_MIN_UNKNOWN;
    uint64_t hlod_world_min_frame = gs_hlod_bundle::WORLD_MIN_UNKNOWN;
    // Review M1: a refusal latch holds only under the LOD mode and residency it was refused with (render thread).
    bool max_splats_latch_lod_enabled = true;
    uint64_t max_splats_latch_residency = 0;
    // Refused max_splats / LOD changes (render stats max_splats_refusals, max_splats_last_refusal). The value whose refusal
    // was printed last, so a node that re-applies a refused value every frame prints it once.
    uint64_t max_splats_refusals = 0;
    String max_splats_last_refusal;
    int64_t max_splats_last_printed_refusal = -1;
    // Contract installs (render_data_orchestrator.cpp) validate their max_splats and LOD mode as one pair before anything is
    // installed; the setters they call afterwards do not validate the half pair again.
    bool hlod_budget_applying_contract = false;
    // #1876: while a renderer is restored that has nothing to draw. set_max_splats() then keeps a sorter that is small enough.
    bool restoring_without_data = false;
    uint64_t hlod_bundle_builds = 0; // Prepared bundle (re)builds (cumulative).
    // PR-11a-3b-1: publications whose bundle identity or readiness changed under them and that rebuilt once in the same
    // frame instead of leaving the frame to the resident direct publisher (cumulative; render stat hlod_same_frame_rebuilds).
    uint64_t hlod_same_frame_rebuilds = 0;
    uint64_t hlod_instance_row_reuploads = 0; // Row-only re-uploads of a prepared bundle (cumulative; a moving node).
    // Per main view (the last one prepared): the draw records each producer wrote and the budget rule's outcome.
    uint32_t hlod_world_draw_records = 0;
    uint32_t hlod_instance_draw_records = 0;
    // BV-04b: the last main view's world draw records per HLOD level slot (gs_hlod_level_stat_slot of the
    // node height) and the payload splats they draw (tree topology payload_count). The GPU side of
    // "records per splat per level" is PerformanceMetrics::gpu_hlod_level_records.
    uint32_t hlod_level_drawn_nodes[GS_HLOD_LEVEL_STAT_SLOTS] = {};
    uint64_t hlod_level_drawn_splats[GS_HLOD_LEVEL_STAT_SLOTS] = {};
    void clear_hlod_level_drawn() {
        for (uint32_t i = 0; i < GS_HLOD_LEVEL_STAT_SLOTS; i++) {
            hlod_level_drawn_nodes[i] = 0;
            hlod_level_drawn_splats[i] = 0;
        }
    }
    uint32_t hlod_instance_visible_objects = 0;
    uint32_t hlod_instance_admitted_objects = 0;
    uint32_t hlod_instance_refused_objects = 0; // Refused this view: hlod_instance_reserve_exceeds_object_share.
    uint64_t hlod_instance_reserve_refusal_frames = 0; // Main views that refused at least one object (cumulative).
    uint64_t hlod_instance_reserve_splats = 0;
    double hlod_instance_reserve_records = 0.0;
    // The world's overlap-record need, tracked apart from the shared storage the objects' estimate is grown into
    // (gs_hlod_bundle::world_overlap_need), the storage the last prepared view drew with, and how often the objects'
    // estimate grew it (cumulative). A stationary view with unchanged content grows it at most once.
    gs_hlod_bundle::OverlapWorldNeed hlod_overlap_world_need;
    uint32_t hlod_overlap_capacity_records = 0;
    // Last streamed view, before the 80% selection factor. -1 without
    // both a world and an admission under this frame's route limit.
    int64_t hlod_world_overlap_target_records = -1; // Legacy comparison: refinement limit or admitted R_F.
    int64_t hlod_world_overlap_refinement_limit = -1; // Zero means demand-driven, with no optional limit.
    int64_t hlod_world_overlap_seed_records = -1;
    int64_t hlod_world_overlap_admitted_records = -1;
    double hlod_world_overlap_budget_records = -1.0;
    uint64_t hlod_instance_overlap_growths = 0;
    // #1472: the storage the last world cut asked for because the record cap alone refused a step
    // (gs_hlod_bundle::world_demand_overlap_records; 0: none), the bundle build it belongs to, and how often the route
    // grew the storage for it (cumulative). Consumed at the next frame's safe point. Render thread only.
    uint32_t hlod_world_overlap_demand_records = 0;
    // The storage a complete cut would like instead: its whole record limit and the objects. 0: none. UINT32_MAX: the
    // demand above is of a view without a complete cut, and mandatory. Same build.
    uint32_t hlod_world_overlap_wish_records = 0;
    uint64_t hlod_world_overlap_demand_build = 0;
    uint64_t hlod_world_overlap_growths = 0;
    // Codex F3: overlap growths (world demand or objects' estimate) that were attempted and refused by the allocator
    // (pre-flight, sorter build, buffers, grow backoff); the storage stayed as it was. Cumulative. Render thread only.
    uint64_t hlod_overlap_growth_failures = 0;
    // #1727: the record storage is replaced by a smaller one (GaussianSplatRenderer::shrink_hlod_record_storage).
    struct RecordStorageShrink {
        gs_hlod_route_clock::WallTime spare_since; // Unset: the storage has the size its view needs, or the view is not settled.
        gs_hlod_route_clock::WallTime pool_waits_since; // A larger pool waits for the exchange, however often it was put off.
        uint64_t since_serial = 0; // The tile renderer's frame then: older measurements are of another view.
        bool drew_nothing = false; // The last main view had neither world nor objects to draw: 0 records, though no count was made.
        uint32_t target = 0; // What the last main view needs, whatever its storage holds. 0: unknown.
        uint32_t left_records = UINT32_MAX; // Its size after the last exchange, until it grows again.
        gs_hlod_route_clock::WallTime exchanged; // The last exchange.
        uint64_t spare_usec = gs_hlod_bundle::RECORD_STORAGE_SPARE_USEC; // How long it has to be spare: gs_hlod_bundle::record_storage_next_wait().
        uint64_t count = 0, failures = 0;
    } hlod_record_shrink;
    gs_hlod_objects_only::FirstOverlapReturn hlod_first_overlap_return; // Render thread only. Bundle release clears its samples.
    gs_hlod_route_clock::RendererFrame hlod_instance_view_frame{ 0 }; // Renderer frame counter of the view these counters describe.
    LocalVector<DrawnNodeGPU> hlod_instance_draws; // Scratch: this view's instance records (also drawn by an idle bundle).
    // Splat shadow casters (#1095, #1163; renderer/hlod_shadow_caster_plan.h). The record names the draw list the last
    // main view uploaded: the world cut plus the admitted objects, or (an idle streamed world) the objects alone. It is
    // invalidated at the start of every main-view preparation and on release; the shadow passes of the next frame draw
    // it. hlod_draw_list_uploads counts writes of the relative bundle's draw list (the record keys on it). Render thread only.
    gs_shadow_caster::FrameRecord hlod_shadow_caster_record;
    // The record above was published by a main view whose world cut was active (not an idle or refused streamed world,
    // which draws its objects alone). Only then do the light views cast the world (PR-5b): a world the camera does not
    // show yet casts no shadow either, as before. Render thread only.
    bool hlod_shadow_record_world_drawn = false;
    gs_shadow_refresh::PublishedContent hlod_shadow_content; // Render thread; one bounded CPU snapshot, no GPU ownership.
    gs_shadow_refresh::ContentIndex hlod_shadow_index; // Rebuilt once per owner/view before all light queries.
    // Light-view caster demand (hlod_shadow_light_view.h, one-route PR-4): the light views' list of one RS frame (the main
    // view's world records plus every casting object of the current rows), the record the passes plan against, and the
    // per-row displacement margins both the list's culling and the refresh index use. Render thread only.
    gs_shadow_light_view::Content hlod_shadow_light_view;
    gs_shadow_caster::FrameRecord hlod_shadow_light_record;
    LocalVector<real_t> hlod_shadow_row_margins;
    LocalVector<uint32_t> hlod_shadow_row_animated;
    real_t hlod_shadow_owner_margin = 0;
    // Per light view caster lists (hlod_shadow_face_cull.h): the records' caster support over the light views' list above,
    // rebuilt with it for exactly one list and RS frame. Render thread only.
    gs_shadow_face_cull::Snapshot hlod_shadow_face_cull;
    LocalVector<uint32_t> hlod_shadow_view_list; // Scratch, per light view.
    LocalVector<DrawnNodeGPU> hlod_shadow_view_draws; // Scratch, per light view: the listed records byte for byte.
    // Light-view world cuts (one-route PR-5b, #1599; renderer/hlod_light_view_cut.h): one per directional cascade of the
    // last scene render, committed by prepare_hlod_light_views() before that render's shadow passes. Each holds its own
    // world records (offsets formed against `anchor`, the caster record's camera), their caster support, the volume it was
    // selected for and its outcome. Render thread only.
    struct HlodLightViewCut {
        uint64_t key = 0;
        uint64_t viewport = 0;
        uint64_t light = 0;
        uint32_t cascade = 0;
        gs_hlod_route_clock::ServerFrame server_frame;
        uint64_t bundle_builds = 0;
        uint64_t origin_revision = 0;
        uint64_t draw_generation = 0; // ViewResult::draw_generation: the cut's own generation.
        Vector3 anchor;
        InstanceDataGPU world_row = {}; // The row 0 the offsets and supports were formed for.
        gs_light_view_cut::Volume volume;
        double texel_world_size = 0.0;
        gs_light_view_cut::WorldRefusal refusal = gs_light_view_cut::WorldRefusal::NO_CUT;
        const char *reason = ""; // The ViewSet or route reason behind `refusal`.
        LocalVector<DrawnNodeGPU> draws;
        LocalVector<AABB> boxes; // World-space caster support per record (hlod_shadow_face_cull.h, SUPPORT_WORLD_NODE_AABB).
        LocalVector<uint8_t> known;
        LocalVector<uint32_t> splats; // Node payload per record.
        uint64_t record_splats = 0;
        uint64_t splat_cap = 0; // This cascade's share of its light's cap (gs_light_view_cut::cascade_splat_cap).
        uint64_t selected_splats = 0;
        bool budget_bound = false;
        uint64_t visited_nodes = 0;
        uint32_t desired = 0;
    };
    LocalVector<HlodLightViewCut> hlod_light_view_cuts;
#ifdef TESTS_ENABLED
    // The previous scene render's cascades by key: only the frame-lag negative control (GODOTGS_TEST_LIGHT_VIEW_PREVIOUS_FRUSTA)
    // selects from them.
    struct HlodLightViewPrevious {
        uint64_t key = 0;
        Projection projection;
        Transform3D transform;
    };
    LocalVector<HlodLightViewPrevious> hlod_light_view_previous;
#endif
    // Lifetime and last-frame counters of the light views (render stats hlod_light_view_*). Render thread only.
    struct HlodLightViewStats {
        gs_hlod_route_clock::ServerFrame server_frame; // RS frame of the last commit.
        uint32_t views = 0, ready = 0, loading = 0, refused = 0; // Last commit.
        uint32_t budget_bound = 0; // Last commit: cascades the light's shared caps held coarse.
        uint64_t records = 0, record_splats = 0; // Last commit, summed over its cascades.
        uint64_t total_commits = 0, total_refused = 0, total_budget_bound = 0, total_retired = 0;
        uint64_t total_nonresident_drawn = 0; // Must stay 0: a light-view record of a node not resident-ready.
        String last_refusal; // `world refusal:reason` of the last refused cascade.
        LocalVector<uint64_t> cascade_selected_splats; // Last commit, per cascade in cull order.
        LocalVector<uint32_t> cascade_records;
        struct CascadePlan {
            uint64_t digest = UINT64_C(14695981039346656037);
            int64_t target_pages = -1, reserve_pages = -1, desired = -1;
            bool ready = false;
        };
        LocalVector<CascadePlan> cascade_plans;

        void clear_frame() {
            server_frame = {};
            views = ready = loading = refused = budget_bound = 0;
            records = record_splats = 0;
            cascade_selected_splats.clear();
            cascade_records.clear();
            cascade_plans.clear();
        }
    } hlod_light_view_stats;
    uint64_t hlod_draw_list_uploads = 0;
    gs_shadow_caster::FrameStats hlod_shadow_caster_stats;
    // Off-screen shadow route (owner decision 34). Render-thread written, read by get_render_stats() like the stats above.
    gs_shadow_caster::OffscreenPassStats hlod_shadow_offscreen_stats;
    // Render-thread diagnostics: successful pre-shadow row sync in the RS frame, independently of main-view count.
    uint64_t hlod_shadow_rows_server_frame = UINT64_MAX;
    uint64_t hlod_shadow_rows_bundle_builds = 0;
    // The frame, pending change and draw list whose shadows came from the accepted bundle (hold_hlod_shadow_bundle).
    uint64_t hlod_shadow_rows_held_frame = UINT64_MAX;
    uint64_t hlod_shadow_rows_held_change = 0;
    uint64_t hlod_shadow_rows_held_upload = UINT64_MAX;
    uint64_t hlod_shadow_rows_contract_refused_frame = UINT64_MAX; // Terminal colour refusal, including nested publishers.
    // #1545: frames whose shadow rows refused to latch over a pending contract rebuild (commit before latch), and every
    // latched-contract refusal of a publication with the site and the pending change that caused it (lifetime counts).
    uint64_t hlod_shadow_rows_commit_pending_refusals = 0;
    uint64_t hlod_shadow_rows_contract_refusals = 0;
    // The next frame leaves its shadow rows unlatched, so that its publication can change the contract. Asked for by a
    // publication that could not: refused over latched rows (#1714), or holding back a due admission retry. It ends with the
    // unlatched publication of the view that asked: another view's, earlier in the same frame, can find nothing to change. An
    // admission retry is any publication's (view 0 x 0). It ends at the latest with the server frame that gave way
    // (hlod_shadow_rows_give_way_frame, UINT64_MAX before), so no two frames in a row give way for one request.
    bool hlod_shadow_rows_give_way = false;
    Vector2i hlod_shadow_rows_give_way_view;
    uint64_t hlod_shadow_rows_give_way_frame = UINT64_MAX;
    // Frames that gave way, counted once per server frame.
    uint64_t hlod_shadow_rows_gave_way_frame = UINT64_MAX;
    uint64_t hlod_shadow_rows_gave_way_frames = 0;
    String hlod_shadow_rows_contract_refusal_site;
    uint64_t hlod_shadow_rows_generation = 0;
    gs_shadow_caster::Refusal hlod_shadow_rows_refusal = gs_shadow_caster::Refusal::ROWS_NOT_CURRENT;
    uint32_t hlod_shadow_rows_entered_this_frame_not_cast = 0; // Newly admitted rows absent from the retained list.
    // All shadow routes and early exits, recorded on the render thread like hlod_shadow_caster_stats above.
    gs_shadow_caster::LightFrameStats shadow_light_stats;
    // Published after every shadow pass. Both publication and main-thread diagnostic copies hold this mutex;
    // the recorder above remains render-thread-only. No GPU work or Dictionary construction under this lock.
    Mutex shadow_light_snapshot_mutex;
    gs_shadow_caster::LightFrameStats::Snapshot shadow_light_snapshot;
    gs_shadow_caster::RowSyncSnapshot hlod_shadow_rows_snapshot; // Same mutex as shadow_light_snapshot, including entry count.
    // The last shadow hook exit of any route (same mutex): its route label, the splats it rastered, the depth size it
    // wrote and the atlas rect it was asked for. The node-only scene gate of ADR one-route section 12.7 reads it.
    struct ShadowLastPass {
        bool valid = false;
        String route_label;
        uint64_t rastered_splats = 0;
        int32_t depth_width = 0, depth_height = 0;
        int32_t atlas_width = 0, atlas_height = 0;
        uint64_t renderer_frame = 0;
    } shadow_last_pass;
    // Shadow passes of a renderer that owns no HLOD shadow route (one-route PR-2): each writes nothing and is counted here,
    // with its cause (a key of GaussianSplatRenderer::_hlod_shadow_route_refusal()). Guarded by shadow_light_snapshot_mutex.
    uint64_t shadow_route_not_hlod_passes = 0;
    String shadow_route_not_hlod_reason;
    // Instance keys refused in the last main view, read by GaussianSplatSceneDirector::get_hlod_instance_refusal_for_node
    // from the main thread; guarded by hlod_instance_refusal_mutex (written on the render thread only).
    mutable Mutex hlod_instance_refusal_mutex;
    LocalVector<uint64_t> hlod_instance_refused_keys;
    // PR-11a-3c1: instance keys whose asset the route refused at registration (gs_hlod_budget::INSTANCE_OVER_ROUTE_BUDGET).
    // mutable: hlod_build_admitted_rows() (const) records the keys of every instance of a refused asset it leaves out.
    mutable LocalVector<uint64_t> hlod_instance_admission_refused_keys;
    // What the nodes warn about (same mutex). The serial is another one, unique among all renderers, only when that changes.
    gs_hlod_bundle::UndrawnObjects hlod_undrawn_objects;
    std::atomic<uint64_t> hlod_undrawn_serial{ 0 };
    uint32_t hlod_objects_dark_streak = 0; // Publications in a row that drew no object for want of memory (render thread).
    uint64_t hlod_grading_generation = 0;
    uint64_t hlod_prepared_owner_key = 0;
    uint32_t hlod_position_bits = 0;
    uint32_t hlod_scale_bits = 0;
    bool hlod_quantize_scales = false;
#ifdef TESTS_ENABLED
    // Failure-only seams at the actual publisher boundaries; no success override.
    std::atomic<int> hlod_test_failure{ 0 };
    std::atomic<uint64_t> hlod_test_failure_hits{ 0 };
    // PR-11a-3b-1: the failure refuses once and then clears itself (a same-frame rebuild must see it gone).
    std::atomic<bool> hlod_test_failure_one_shot{ false };
    // PR-11a-3b-2: test_force_path_b_once() armed it; the next route-owned frame without a drawing route enters path (b).
    std::atomic<bool> hlod_test_force_path_b{ false };
    // PR-11a-3b-2 (owner decision 8): whether the last emergency brake saw a prepared bundle whose contract was stale, and how
    // often publish_hlod_bundle() was asked to bind a stale bundle (its FULL_REBUILD release). The brake never asks it to.
    bool hlod_test_brake_saw_stale_bundle = false;
    uint64_t hlod_test_stale_bundle_bind_refusals = 0;
    // Called once, after the chunks of an asset are laid out and before their splats are copied: the moment a script may edit them.
    std::function<void()> resident_test_before_chunk_copy;
    // Lowers the HLOD route's device-ledger limit (0 = off) so a runtime scenario can force a memory refusal. Never raises it.
    std::atomic<uint64_t> hlod_test_route_limit_override{ 0 };
    std::atomic<bool> hlod_test_own_view_grids{ false }; // Every view gets a grid of its own size at once: none is kept for a smaller one (#1844).
    // Owner decision 16: replaces the objects-only margin (5 % of G) when not UINT64_MAX, so a test can price objects over it.
    uint64_t hlod_test_objects_only_margin_override = UINT64_MAX;
    // Review K-M4 (N-c3-5): the route limit each pricing caller last priced with (0 = not yet): publication, in-place region
    // refresh, objects-only publication, frame. The test compares it with the G it set; it changes nothing.
    enum HlodPricingCaller : uint8_t { HLOD_PRICING_PUBLICATION = 0, HLOD_PRICING_REGION_REFRESH, HLOD_PRICING_OBJECTS_ONLY, HLOD_PRICING_FRAME, HLOD_PRICING_CALLER_COUNT };
    uint64_t hlod_test_priced_limit[HLOD_PRICING_CALLER_COUNT] = {};
    // PR-11a-3c3: bytes added to the device-wide measurement only (0 = off; test_set_hlod_foreign_device_bytes): the forcing
    // control of the device guard. The route's own bytes are not touched.
    std::atomic<uint64_t> hlod_test_foreign_device_bytes{ 0 };
    // #1674: splats added to the frame's draw-list splat count before the capacity check (0 = off;
    // test_set_hlod_capacity_skew): forces the capacity/contract mismatch the check refuses.
    std::atomic<uint64_t> hlod_test_capacity_skew{ 0 };
    // PR-11a-3c1: lowers the object admission's limit only (0 = off; test_set_hlod_object_admission_limit_override).
    std::atomic<uint64_t> hlod_test_object_admission_limit_override{ 0 };
    // PR-11a-3c1 (review B1): holds the workers of every pending candidate's streamer (HlodNodeStreamer TestControl::hold_workers),
    // so its root stays absent for as many frames as a test needs. Released when cleared.
    std::atomic<bool> hlod_test_hold_candidate_workers{ false };
    // Lowers the device's storage-buffer binding range the ledger is configured with (0 = off; Codex F7), so a test can
    // place a bundle just below or above it. Never raises it.
    std::atomic<uint64_t> hlod_test_storage_buffer_range_override{ 0 };
    // Holds a world idle: every main view takes the idle fallback with the view's admitted objects (reason
    // hlod_test_world_held_idle), exactly as while a streamed cut loads. Never makes anything drawable.
    std::atomic<bool> hlod_test_hold_world_idle{ false };
    // The content generation of the last active cut publication (prepare_hlod_frame). The post-frame idle restore publishes
    // the relative bundle again with a newer generation (PR-11a-1), so the observer compares the sort against this one.
    uint64_t hlod_test_frame_content_generation = 0;
    // Actual resident sort inputs, retained before the post-frame idle restore.
    // Borrowed RID only; the observer validates lifetime, device and frame before readback.
    RID hlod_test_sort_count_buffer;
    uint64_t hlod_test_sort_frame = 0;
    uint64_t hlod_test_sort_pass_frame = 0;
    uint64_t hlod_test_sort_source = 0;
    uint64_t hlod_test_sort_input_generation = 0;
    uint64_t hlod_test_sort_device = 0;
    uint64_t hlod_test_sort_content_generation = 0;
    bool hlod_test_sort_relative = false;
#endif
	bool gpu_resources_initialized = false;
	bool gpu_initialization_pending = false;
	DeferredDeletionQueue deletion_queue;
	GSRegionOverrideBuffer region_override_buffer;
    HashMap<uint64_t, uint64_t> region_override_digests;
    uint64_t region_override_server_frame = UINT64_MAX;
    HashMap<uint64_t, uint64_t> region_override_segments; // placement -> base | (len << 32)
	RID instance_buffer;
	uint32_t instance_buffer_capacity = 0;
	// Sibling SSBO to instance_buffer: one InstanceGradingGPU row per instance, indexed
	// by SplatRefGPU.instance_id. Rebuilt alongside the instance buffer whenever instance
	// topology or grading parameters change. Sized to the same capacity (rows) so the
	// shader can always index up to instance_buffer_capacity.
	RID instance_grading_buffer;
	uint32_t instance_grading_buffer_capacity = 0;
	// Bumped whenever the renderer-wide color_grading default changes. Included
	// in the upload fingerprint so renderer-only / direct-data flows (no director
	// SharedWorld) still force a grading SSBO re-upload when the default mutates.
	// Without this, fallback-graded rows keep stale GPU values until an unrelated
	// topology change re-runs the publisher.
	//
	// Atomic: the writer runs under the director's world_mutex (via
	// invalidate_grading_for_renderer) while the fingerprint readers in the
	// streaming orchestrator may run on the render thread without that lock.
	// Relaxed ordering is sufficient because the generation is a monotonic
	// counter used only to detect "did something change since last frame".
	std::atomic<uint64_t> instance_grading_defaults_generation{ 0 };
	RID instance_visible_chunk_buffer;
	uint32_t instance_visible_chunk_capacity = 0;
	RID instance_splat_ref_buffer;
	uint32_t instance_splat_ref_capacity = 0;
	RID instance_counter_buffer;
	RID instance_chunk_dispatch_buffer;
	RID instance_indirect_count_buffer;
	RID instance_count_buffer;
	RID resident_atlas_gaussian_buffer;
	uint32_t resident_atlas_gaussian_buffer_size = 0;
	RID resident_asset_meta_buffer;
	uint32_t resident_asset_meta_buffer_size = 0;
	RID resident_asset_chunk_index_buffer;
	uint32_t resident_asset_chunk_index_buffer_size = 0;
	RID resident_chunk_meta_buffer;
	uint32_t resident_chunk_meta_buffer_size = 0;
	RID resident_quantization_buffer;
	uint32_t resident_quantization_buffer_size = 0;
	uint64_t instance_pipeline_contract_generation = 0;
	uint64_t instance_pipeline_content_generation = 0;
	uint64_t instance_pipeline_contract_fingerprint = 0;
	uint64_t instance_pipeline_upload_generation = 0;
	uint64_t instance_pipeline_upload_fingerprint = 0;
	// Atlas-only sub-generation. The resident publisher splits its source_generation into a
	// per-asset atlas hash (asset list + per-asset content_revision) and a per-frame instance
	// hash (visibility, transform, opacity, wind, grading, etc). When this matches the cached
	// value the publisher skips the expensive pack_gaussians_range loop and the four atlas
	// storage-buffer uploads, going straight to the cheap instance-buffer + grading-buffer
	// refresh. Bumped on the slow path; never bumped on instance-only updates.
	uint64_t instance_pipeline_atlas_generation = 0;
	// Cached on the slow path so the fast (instance-only) path can re-publish the contract
	// without re-running the atlas pack loop. These are derived from atlas content and stay
	// stable as long as instance_pipeline_atlas_generation matches.
	uint32_t resident_atlas_gaussian_count = 0;
	uint32_t resident_dispatch_chunk_count = 0;
	uint32_t resident_max_chunk_splats = 0;
	// Test instrumentation: increments every time the publisher actually re-runs the atlas
	// pack loop. Lets regression tests assert that per-instance state changes (visibility,
	// transform, opacity, etc) do NOT trigger an atlas repack.
	uint64_t resident_atlas_pack_count = 0;
	// Every entry into path (b), the resident direct publication (publish_resident_direct_data_contract after the HLOD
	// attempt and the paged exit), whether it repacks or not. Render stat resident_direct_entries.
	uint64_t resident_direct_entries = 0;
	// PR-11a-3b-2: hlod_reason when path (b) was last entered (render stat resident_direct_last_reason), so a red gate names
	// the cause.
	String resident_direct_last_reason;
	// Resident atlas VRAM-budget LOD clamp telemetry (#321 follow-up). Cached on the slow
	// path so the fast (instance-only) path re-surfaces the same values. `source_count` is
	// the full atlas splat count; the packed count is resident_atlas_gaussian_count above
	// (== source_count when not reduced); `keep_ratio` is the global importance-thinning
	// fraction applied per chunk. `reduced` is true whenever the atlas was clamped to fit
	// the device VRAM budget (observable, never a silent drop).
	bool resident_atlas_reduced = false;
	uint32_t resident_atlas_source_count = 0;
	float resident_atlas_keep_ratio = 1.0f;
};

// The publisher marks a frame active before the tile stage runs. When the tile stage then refuses it (its admitted
// scratch or layout does not match the frame) nothing is drawn: the frame is not active, its reason names the refusal,
// and it is not a ready (or first-ready) streamed frame. No-op for a frame that was not active.
inline void hlod_mark_tile_stage_refused(ResourceState &r_state, const String &p_cause) {
    if (!r_state.hlod_frame_active) { return; }
    r_state.hlod_frame_active = false;
    r_state.hlod_reason = String("hlod_tile_stage_refused:") + (p_cause.is_empty() ? String("tile_render_failed") : p_cause);
    ++r_state.hlod_tile_stage_refused_frames;
    r_state.hlod_view_counters.lose_drawn(r_state.hlod_reason); // #1313: the admitted list was not drawn.
    if (r_state.hlod_streaming && r_state.hlod_stream_ready_frames > 0) {
        // An active streamed frame was counted ready in this same frame (prepare_hlod_frame).
        --r_state.hlod_stream_ready_frames;
        if (uint64_t(r_state.hlod_stream_first_ready_frame) == r_state.hlod_stream_frames) { r_state.hlod_stream_first_ready_frame = 0; }
    }
}

struct TestDataState {
	LocalVector<Vector3> positions;
	LocalVector<Color> colors;
	LocalVector<Vector3> scales;
	LocalVector<Object *> mesh_instances;
	RID vertex_buffer;
	RID position_buffer;
	RID scale_buffer;
	RID rotation_buffer;
	RID sh_buffer;
	uint64_t content_generation = 0;
	uint64_t uploaded_generation = 0;
	uint32_t uploaded_count = 0;
};

struct TileRendererState {
	Ref<TileRenderer> renderer;
	GPUPerformanceMonitor gpu_performance_monitor;
	bool init_failed = false;
};

struct SubsystemState {
	Ref<RenderDeviceManager> device_manager;
	Ref<DebugOverlaySystem> debug_overlay_system;
	Ref<InteractiveStateManager> interactive_state_manager;
	Ref<TileRasterizer> rasterizer;
	Ref<GPUCuller> gpu_culler;
	Ref<class OutputCompositor> output_compositor;
	Ref<class GPUSortingPipeline> sorting_pipeline;
	Ref<class OverflowAutoTuner> overflow_auto_tuner;
	// PR-11b-2 (OD-4a): kept settable and stored for the deprecated painterly_material property; nothing draws with it.
	Ref<PainterlyMaterial> painterly_material;
};

struct ShadowBlitState {
	bool shader_source_initialized = false;
	uint64_t device_id = 0;
	std::unique_ptr<GsShadowBlitShaderRD> shader_source;
	RID shader;
	// Device the shader was compiled on. Recorded at compile time so teardown can
	// free the shader through its actual owner instead of a caller-supplied device
	// that may not own it (freeing a RID through a non-owning RenderingDevice does
	// not error -- it silently fails to release).
	GaussianSplatting::BufferOwnership shader_owner;
	PipelineCacheRD pipeline_cache;
	RID sampler;
	GaussianSplatting::BufferOwnership sampler_owner;

	void clear(RenderingDevice *p_device);
};

} // namespace GaussianRenderFacadeState

#endif // GAUSSIAN_RENDER_FACADE_STATE_TYPES_H
