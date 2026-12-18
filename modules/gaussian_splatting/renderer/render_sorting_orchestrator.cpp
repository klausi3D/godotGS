#include "render_sorting_orchestrator.h"

#include "../core/gs_vector_alloc.h" // #798: gs_resize_or_fail() for resize-then-ptrw() outputs
#include "gaussian_splat_renderer.h"
#include "hlod_drawn_node.h"
#include "render_debug_state_orchestrator.h"
#include "core/error/error_macros.h"
#include "core/math/math_funcs.h"
#include "core/math/math_defs.h"
#include "core/math/random_pcg.h"
#include "core/math/quaternion.h"
#include "core/templates/sort_array.h"
#include "core/os/os.h"
#include "core/string/ustring.h"
#include "servers/rendering/rendering_device.h"
#include "../interfaces/gpu_culler.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../logger/gs_logger.h"
#include "gpu_buffer_raii.h"
#include "gpu_sorting_config.h"
#include "gpu_sorter.h"
#include "instance_pipeline_contract.h"
#include "render_streaming_orchestrator.h"
#include "sort_benchmark_metrics.h"
#include "sort_fallback_policy.h"
#include "sorting_config.h"
#include "sorting_contract.h"
#include "tile_renderer.h"

namespace {

constexpr float kSortCameraPositionEpsilon = 1e-3f;
constexpr float kSortCameraRotationEpsilon = 1e-3f;
const float kSortCameraRotationDotThreshold = Math::cos(kSortCameraRotationEpsilon * 0.5f);

// Ignore sub-millimeter/milliradian jitter to avoid re-sorting every frame.
static bool _is_sort_camera_move_significant(const Transform3D &a, const Transform3D &b) {
	Vector3 delta = a.origin - b.origin;
	if (delta.length_squared() > kSortCameraPositionEpsilon * kSortCameraPositionEpsilon) {
		return true;
	}

	Quaternion qa(a.basis);
	Quaternion qb(b.basis);
	return Math::abs(qa.dot(qb)) < kSortCameraRotationDotThreshold;
}

static bool _get_sort_position(const GaussianSplatRenderer &p_renderer, uint32_t p_index, Vector3 &r_position) {
	const auto &streaming_state = p_renderer.get_streaming_state();
	if (streaming_state.use_streamed_data && streaming_state.streamed_indices_are_local &&
			streaming_state.current_streaming_system.is_valid()) {
		uint32_t source_index = 0;
		if (streaming_state.current_streaming_system->map_buffer_index_to_source(p_index, source_index)) {
			const auto &streamed_scene_state = p_renderer.get_scene_state();
			if (streamed_scene_state.gaussian_data.is_valid()) {
				const LocalVector<Gaussian> &gaussians = streamed_scene_state.gaussian_data->get_gaussian_storage();
				if (source_index < static_cast<uint32_t>(gaussians.size())) {
					r_position = gaussians[source_index].position;
					return true;
				}
			}
		}
	}
	if (streaming_state.use_streamed_data && !streaming_state.cached_streamed_gaussians.is_empty()) {
		const uint32_t streamed_count = static_cast<uint32_t>(streaming_state.cached_streamed_gaussians.size());
		if (p_index < streamed_count) {
			r_position = streaming_state.cached_streamed_gaussians[p_index].position;
			return true;
		}
		if (const uint32_t *mapped = streaming_state.cached_streamed_index_lookup.getptr(p_index)) {
			uint32_t mapped_index = *mapped;
			if (mapped_index < streamed_count) {
				r_position = streaming_state.cached_streamed_gaussians[mapped_index].position;
				return true;
			}
		}
	}

	const auto &scene_state = p_renderer.get_scene_state();
	if (scene_state.gaussian_data.is_valid()) {
		const LocalVector<Gaussian> &gaussians = scene_state.gaussian_data->get_gaussian_storage();
		if (p_index < static_cast<uint32_t>(gaussians.size())) {
			r_position = gaussians[p_index].position;
			return true;
		}
	}

	const auto &test_data = p_renderer.get_test_data_state();
	if (!test_data.positions.is_empty() && p_index < static_cast<uint32_t>(test_data.positions.size())) {
		r_position = test_data.positions[p_index];
		return true;
	}

	return false;
}

static void _set_instance_sort_inputs(const GaussianSplatRenderer::InstancePipelineBuffers &p_buffers,
		RenderingDevice *p_render_device, GPUSortingPipeline *p_sorting_pipeline,
		GaussianSplatRenderer *p_renderer, uint32_t p_visible_chunk_count) {
	GPUSortingPipeline::InstancePipelineInputs instance_inputs;
	instance_inputs.atlas_gaussian_buffer = p_buffers.atlas_gaussian_buffer;
	const Ref<TileRenderer> tile = p_renderer->get_tile_renderer();
	instance_inputs.tile_sort_key_bits = tile.is_valid() ? tile->get_hlod_overlap_sort_key_bits() : 32u;
	instance_inputs.atlas_record_count = p_buffers.atlas_gaussian_count;
	instance_inputs.quantization_buffer = p_buffers.quantization_required ? p_buffers.quantization_buffer : RID();
	instance_inputs.instance_buffer = p_buffers.instance_buffer;
                    instance_inputs.region_override_buffer = p_renderer->get_region_override_buffer();
	instance_inputs.chunk_meta_buffer = p_buffers.chunk_meta_buffer;
	instance_inputs.visible_chunk_buffer = p_buffers.visible_chunk_buffer;
	instance_inputs.splat_ref_buffer = p_buffers.splat_ref_buffer;
                    instance_inputs.hlod_draw_entry_buffer = p_buffers.hlod_draw_entry_buffer;
                    instance_inputs.hlod_page_table_buffer = p_buffers.hlod_page_table_buffer;
                    instance_inputs.hlod_relative = p_buffers.hlod_relative;
                    instance_inputs.hlod_source_generation = p_buffers.hlod_source_generation;
                    instance_inputs.hlod_content_generation = p_buffers.hlod_content_generation;
	instance_inputs.sort_key_buffer = p_buffers.sort_key_buffer;
	instance_inputs.sort_value_buffer = p_buffers.sort_value_buffer;
	instance_inputs.counter_buffer = p_buffers.counter_buffer;
	instance_inputs.chunk_dispatch_buffer = p_buffers.chunk_dispatch_buffer;
	instance_inputs.indirect_count_buffer = p_buffers.indirect_count_buffer;
	instance_inputs.instance_count_buffer = p_buffers.instance_count_buffer;
	instance_inputs.visible_chunk_count = MIN(p_visible_chunk_count, p_buffers.max_visible_chunks);
	instance_inputs.max_visible_chunks = p_buffers.max_visible_chunks;
	instance_inputs.max_visible_splats = p_buffers.max_visible_splats;
	instance_inputs.max_chunk_splats = p_buffers.max_chunk_splats;
	instance_inputs.world_submission_active = p_buffers.world_submission_active;
	if (p_renderer && p_renderer->get_streaming_state().current_streaming_system.is_valid()) {
		instance_inputs.sh_lod_policy = p_renderer->get_streaming_state().current_streaming_system->get_instance_sh_policy();
	}
	instance_inputs.owner_renderer = p_renderer;
	instance_inputs.device = p_render_device;
	p_sorting_pipeline->set_instance_pipeline_inputs(instance_inputs);
}

static void _bind_sort_pipeline_host_context(GPUSortingPipeline *p_sorting_pipeline, GaussianSplatRenderer *p_renderer) {
	if (!p_sorting_pipeline || !p_renderer) {
		return;
	}
	p_sorting_pipeline->set_sort_result_sink(p_renderer);
	p_sorting_pipeline->set_sort_buffer_host_context(p_renderer);
}

static SortFrameContext _build_sort_frame_context(const GaussianSplatRenderer::IFrameStateView &p_state_view,
		GaussianSplatRenderer::IFrameMutationAccess &p_state_mut, GaussianSplatRenderer::ViewState &p_view_state) {
	SortFrameContext frame_context;
	GaussianSplatRenderer::SortingState &sorting_state = p_state_mut.get_sorting_state_mut();
	GaussianSplatRenderer::FrameState &frame_state = p_state_mut.get_frame_state_mut();
	GaussianSplatRenderer::PerformanceState &performance_state = p_state_mut.get_performance_state_mut();
	frame_context.runtime.sorted_splat_count = &sorting_state.sorted_splat_count;
	frame_context.runtime.fallback_sorter_valid = sorting_state.gpu_sorter.is_valid();
	frame_context.runtime.fallback_sorter_max_elements = sorting_state.gpu_sorter.is_valid() ? sorting_state.gpu_sorter->get_max_elements() : 0;
	frame_context.runtime.sort_keys_external = &sorting_state.sort_keys_external;
	frame_context.runtime.sort_indices_external = &sorting_state.sort_indices_external;
	frame_context.runtime.sort_buffers_pipeline_managed = &sorting_state.sort_buffers_pipeline_managed;
	frame_context.runtime.sort_buffer_capacity = &sorting_state.sort_buffer_capacity;
	frame_context.runtime.visible_splat_count = &frame_state.visible_splat_count;
	frame_context.runtime.frame_counter = frame_state.frame_counter;
	frame_context.runtime.animation_time_seconds = frame_state.animation_time_seconds;
	frame_context.runtime.sort_time_ms = &frame_state.sort_time_ms;
	frame_context.runtime.sort_submission_time_ms = &performance_state.metrics.sort_submission_time_ms;
	frame_context.runtime.sort_wait_time_ms = &performance_state.metrics.sort_wait_time_ms;
	frame_context.runtime.instance_sort_sync_fallback_count = &performance_state.metrics.instance_sort_sync_fallback_count;
	frame_context.runtime.async_sort_used = &performance_state.metrics.async_sort_used;
	frame_context.runtime.async_sort_waited = &performance_state.metrics.async_sort_waited;
	frame_context.runtime.async_overlap_efficiency = &performance_state.metrics.async_overlap_efficiency;
	frame_context.view.camera_projection = p_view_state.last_camera_projection;
	frame_context.view.manual_viewport_override = p_view_state.manual_viewport_override;
	frame_context.gpu_culler = p_state_view.get_gpu_culler();
	frame_context.render_device = p_state_view.get_rendering_device();
	return frame_context;
}

// The one condition under which the instance pipeline sorts this frame: a published contract whose sort buffers satisfy
// InstancePipelineContract::has_sort_buffers, and a sorting pipeline to bind them to. _sync_instance_sort_inputs and the
// force_cpu_sort refusal both key on it (#1667 item 1), so the override is refused exactly when the frame would have gone
// to the instance pipeline's FORCE_CPU_OVERRIDE failure, and still runs the CPU sort when it would not.
static bool _instance_pipeline_sorts_this_frame(const GaussianSplatRenderer *p_renderer,
		const GPUSortingPipeline *p_sorting_pipeline) {
	return p_renderer && p_sorting_pipeline && p_renderer->has_instance_pipeline_buffers() &&
			GaussianSplatting::InstancePipelineContract::has_sort_buffers(p_renderer->get_instance_pipeline_buffers());
}

static bool _sync_instance_sort_inputs(const GaussianSplatRenderer::IFrameStateView &p_state_view,
		GaussianSplatRenderer *p_renderer, GPUSortingPipeline *p_sorting_pipeline,
		uint32_t *r_visible_chunk_count) {
	if (r_visible_chunk_count) {
		*r_visible_chunk_count = 0;
	}
	if (!_instance_pipeline_sorts_this_frame(p_renderer, p_sorting_pipeline)) {
		if (p_sorting_pipeline) {
			p_sorting_pipeline->clear_instance_pipeline_inputs();
		}
		if (p_renderer && p_sorting_pipeline && p_renderer->has_instance_pipeline_buffers()) {
			WARN_PRINT_ONCE("[GPU Sort] Instance pipeline buffers invalid for sort; using fallback path.");
		}
		return false;
	}

	const auto &buffers = p_renderer->get_instance_pipeline_buffers();
	// FIX: Use buffer capacity instead of stale async readback.
	// GPU-side counter drives actual dispatch; this is a structural guard only.
	uint32_t visible_chunk_count = buffers.max_visible_chunks;
	_set_instance_sort_inputs(buffers, p_state_view.get_rendering_device(), p_sorting_pipeline, p_renderer, visible_chunk_count);
	if (r_visible_chunk_count) {
		*r_visible_chunk_count = visible_chunk_count;
	}
	return true;
}

static GPUSorterFactory::SortingAlgorithm _get_forced_sort_algorithm(const SortingStrategyConfig &p_config) {
	switch (p_config.force_algorithm) {
		case SortingStrategyConfig::ForcedAlgorithm::RADIX:
			return GPUSorterFactory::ALGORITHM_RADIX;
		case SortingStrategyConfig::ForcedAlgorithm::BITONIC:
			return GPUSorterFactory::ALGORITHM_BITONIC;
		case SortingStrategyConfig::ForcedAlgorithm::ONESWEEP:
			return GPUSorterFactory::ALGORITHM_ONESWEEP;
		case SortingStrategyConfig::ForcedAlgorithm::AUTO:
		default:
			return GPUSorterFactory::ALGORITHM_AUTO;
	}
}

static String _algorithm_override_label(const SortingStrategyConfig &p_config) {
	return p_config.get_forced_algorithm_name();
}

static void _queue_sort_benchmark_buffer_free(GaussianSplatRenderer::IFrameMutationAccess &p_state_mut,
		RenderingDevice *p_render_device, RID &r_buffer) {
	p_state_mut.get_resource_state_mut().deletion_queue.queue_free(p_render_device, r_buffer);
	r_buffer = RID();
}

static void _reset_sort_metrics(GaussianSplatRenderer::FrameState &p_frame_state,
		GaussianSplatRenderer::PerformanceState &p_performance_state) {
	p_frame_state.sort_time_ms = 0.0f;
	p_performance_state.metrics.sort_submission_time_ms = 0.0f;
	p_performance_state.metrics.sort_wait_time_ms = 0.0f;
	p_performance_state.metrics.sort_input_build_time_ms = 0.0f;
	p_performance_state.metrics.async_sort_used = false;
	p_performance_state.metrics.async_sort_waited = false;
	p_performance_state.metrics.async_overlap_efficiency = 0.0f;
}

static void _store_visible_splat_count(GaussianSplatRenderer::FrameState &p_frame_state, uint32_t p_count,
		int64_t p_source_frame = -1) {
	p_frame_state.visible_splat_count.store(p_count, std::memory_order_release);
	p_frame_state.visible_splat_count_source_frame = p_source_frame;
}

static void _publish_rendered_splat_count(GaussianSplatRenderer::FrameState &p_frame_state,
		GaussianSplatRenderer::PerformanceState &p_performance_state, uint32_t p_count, int64_t p_source_frame) {
	_store_visible_splat_count(p_frame_state, p_count, p_source_frame);
	p_performance_state.metrics.rendered_splat_count =
			p_frame_state.visible_splat_count.load(std::memory_order_acquire);
	p_performance_state.metrics.rendered_splat_count_source_frame = p_source_frame;
}
} // namespace

RenderSortingOrchestrator::RenderSortingOrchestrator(const Dependencies &p_dependencies) :
		renderer(p_dependencies.renderer),
		gpu_culler(p_dependencies.gpu_culler),
		sorting_pipeline(p_dependencies.sorting_pipeline),
		performance_settings(p_dependencies.performance_settings),
		test_data_state(p_dependencies.test_data_state),
		device_state(p_dependencies.device_state),
		cull_for_view(p_dependencies.cull_for_view),
		record_rendering_error(p_dependencies.record_rendering_error),
		ensure_rendering_device_fn(p_dependencies.ensure_rendering_device) {
	ERR_FAIL_NULL(renderer);
	ERR_FAIL_NULL(gpu_culler);
	ERR_FAIL_NULL(sorting_pipeline);
	ERR_FAIL_NULL(performance_settings);
	ERR_FAIL_NULL(test_data_state);
	ERR_FAIL_NULL(device_state);
	ERR_FAIL_COND_MSG(!cull_for_view, "RenderSortingOrchestrator requires a cull callback.");
	ERR_FAIL_COND_MSG(!record_rendering_error, "RenderSortingOrchestrator requires an error reporting callback.");
	ERR_FAIL_COND_MSG(!ensure_rendering_device_fn, "RenderSortingOrchestrator requires a device bootstrap callback.");
}

static uint64_t _mix_sort_buffer_generation(uint64_t p_generation, uint64_t p_value) {
	// Same mixer as the streaming contract fingerprint (render_streaming_orchestrator.cpp).
	uint64_t x = p_generation + 0x9e3779b97f4a7c15ULL;
	x ^= p_value + (x << 6) + (x >> 2);
	return x;
}

// #980: the published instance contract carries COPIES of the sorting pipeline's sort
// buffer RIDs (the resident publisher and the streaming orchestrator take them from
// GPUSortingPipeline::get_buffer_handles() at publish time, and the per-frame sort stage
// copies the contract into the pipeline's InstancePipelineInputs). refresh_gpu_sorter()
// rebuilds the sorter, and GPUSortingPipeline::rebuild_sorter() then frees and
// reallocates those buffers (manage_buffers) -- but nothing republished the copies. The
// instance depth pass bound a freed buffer at binding 6 on every following frame and the
// splat layer vanished for the rest of the session; the resident publisher never
// republished because its skip condition sees an unchanged source generation and
// freed-but-nonzero RIDs. Reload was merely the cheapest of the triggers that reach this
// funnel (set_max_splats, set_quality_preset, the algorithm override, the benchmarks).
//
// This refreshes every copy from the pipeline's CURRENT handles and moves the contract's
// content generation, so the record is truthful and every consumer keyed on that
// generation (the instance sort cache, the raster input) sees the change. Returns true
// when a republish happened. A reallocation that bypasses this funnel is caught, with a
// named reason, by GPUSortingPipeline::_sort_instance_pipeline.
static bool _republish_instance_sort_buffers_if_changed(GaussianSplatRenderer *p_renderer,
		GPUSortingPipeline *p_sorting_pipeline, RenderingDevice *p_render_device,
		GaussianSplatRenderer::IFrameMutationAccess &p_state_mut, const SortBufferHandles &p_before,
		const char *p_context) {
	if (!p_renderer || !p_sorting_pipeline) {
		return false;
	}
	const SortBufferHandles after = p_sorting_pipeline->get_buffer_handles();
	if (after.keys_buffer == p_before.keys_buffer && after.indices_buffer == p_before.indices_buffer &&
			after.capacity == p_before.capacity) {
		return false;
	}
	if (!p_renderer->has_instance_pipeline_buffers()) {
		// No contract is published; the next publish reads the live handles itself.
		return false;
	}
	GaussianSplatRenderer::InstancePipelineBuffers buffers = p_renderer->get_instance_pipeline_buffers();
	if (buffers.sort_key_buffer == after.keys_buffer && buffers.sort_value_buffer == after.indices_buffer) {
		// Already current (a publisher republished in between).
		return false;
	}
	const RID previous_keys = buffers.sort_key_buffer;
	buffers.sort_key_buffer = after.valid ? after.keys_buffer : RID();
	buffers.sort_value_buffer = after.valid ? after.indices_buffer : RID();
	if (after.valid && after.capacity > 0 && buffers.max_visible_splats > after.capacity) {
		// Same clamp the publishers apply: never let the depth pass write past the sort buffers.
		buffers.max_visible_splats = after.capacity;
		// A relative HLOD draw list is already selected. Keep every entry so excess splats reach the depth/count
		// clamp and raise instance_count_overflow_events; truncating the list here would drop them silently.
		if (!buffers.hlod_relative) {
			buffers.max_visible_chunks = MIN<uint32_t>(buffers.max_visible_chunks, buffers.max_visible_splats);
		}
	}
	// Republish under the contract's own remap / policy / source generation.
	p_renderer->set_instance_pipeline_buffers(buffers);
	// The record changed, so its change-detector must say so: fold the new handles into
	// the content generation the instance sort cache and the raster input are keyed on.
	GaussianSplatRenderer::ResourceState &resource_state = p_state_mut.get_resource_state_mut();
	uint64_t generation = resource_state.instance_pipeline_content_generation;
	generation = _mix_sort_buffer_generation(generation, after.keys_buffer.is_valid() ? after.keys_buffer.get_id() : 0ULL);
	generation = _mix_sort_buffer_generation(generation, after.indices_buffer.is_valid() ? after.indices_buffer.get_id() : 0ULL);
	generation = _mix_sort_buffer_generation(generation, uint64_t(after.capacity));
	if (generation == resource_state.instance_pipeline_content_generation) {
		generation ^= 1ULL; // a moved record must never read as unchanged
	}
	resource_state.instance_pipeline_content_generation = generation;
	p_state_mut.get_sorting_state_mut().instance_sort_buffer_republishes++;
	// The pipeline's cached inputs are refreshed here too, not only through the per-frame
	// stage copy: the deferred triggers refresh from inside sort_gaussians_for_view(), after
	// this frame's stage copy already ran.
	if (GaussianSplatting::InstancePipelineContract::has_sort_buffers(buffers)) {
		_set_instance_sort_inputs(buffers, p_render_device, p_sorting_pipeline, p_renderer, buffers.max_visible_chunks);
	} else {
		p_sorting_pipeline->clear_instance_pipeline_inputs();
	}
	GS_LOG_GPU_SORT_INFO(vformat("[GPU Sort] Instance contract sort buffers republished after sorter refresh (%s): keys %s -> %s, capacity %d, content generation %s (#980)",
			p_context ? p_context : "unknown",
			String::num_uint64(previous_keys.is_valid() ? previous_keys.get_id() : 0ULL),
			String::num_uint64(after.keys_buffer.is_valid() ? after.keys_buffer.get_id() : 0ULL),
			int(after.capacity), String::num_uint64(generation)));
	return true;
}

bool RenderSortingOrchestrator::rebuild_gpu_sorter_beside(uint32_t p_capacity, const char *p_context) {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
	GaussianRenderState::SortingState &sorting_state = state_mut.get_sorting_state_mut();
	RenderingDevice *render_device = device_state ? device_state->rd : nullptr;
	if (!sorting_pipeline || !render_device || sorting_pipeline->get_sort_resource_device() != render_device) {
		return false;
	}
	const SortBufferHandles sort_handles_before = sorting_pipeline->get_buffer_handles();
	if (!sorting_pipeline->rebuild_sorter_beside(p_capacity)) {
		return false;
	}
	sorting_state.gpu_sorter = sorting_pipeline->get_sorter();
	sorting_state.sorter_needs_rebuild = false;
	_republish_instance_sort_buffers_if_changed(renderer, sorting_pipeline, render_device, state_mut, sort_handles_before, p_context);
	return true;
}

void RenderSortingOrchestrator::refresh_gpu_sorter(const char *p_context) {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
	GaussianRenderState::SortingState &sorting_state = state_mut.get_sorting_state_mut();
	const GaussianSplatRenderer::FrameState &frame_state = state_view.get_frame_state_view();
	const GaussianSplatRenderer::PerformanceSettings &local_performance_settings = *performance_settings;
	const GaussianSplatRenderer::TestDataState &local_test_data_state = *test_data_state;
	RenderingDevice *render_device = nullptr;

	if (!ensure_rendering_device_fn(p_context)) {
		sorting_state.sorter_needs_rebuild = false;
		return;
	}
	render_device = device_state->rd;
	ERR_FAIL_NULL(render_device);

	// GPU-003 (refs #922): repeated sorter-init failures back off exponentially
	// (capped), but NEVER latch GPU sorting off permanently -- past the
	// degradation threshold the capped interval becomes a periodic recovery
	// probe, so transient VRAM pressure at startup cannot disable GPU sorting
	// for the rest of the session. Policy + rationale: sort_fallback_policy.h.
	const uint64_t current_frame = frame_state.frame_counter;
	// frame_counter is 32-bit; compute the delta in uint32 modular arithmetic so
	// a counter wrap cannot zero-extend into a huge uint64 difference that would
	// bypass the backoff window (Codex R1, P3).
	const uint32_t frames_since_last_failure =
			frame_state.frame_counter - static_cast<uint32_t>(sorting_state.last_sorter_init_failure_frame);
	if (!GaussianSplatting::should_attempt_sorter_init(sorting_state.sorter_init_failure_count,
				frames_since_last_failure)) {
		// Still in backoff: skip this attempt and leave sorter_needs_rebuild
		// armed so the per-frame gate in sort_gaussians_for_view keeps routing
		// through here until the next eligible attempt.
		return;
	}

	// #980: snapshot the pipeline's sort buffer handles before the rebuild below can
	// reallocate them; every exit after this point republishes the instance contract if
	// they changed (see _republish_instance_sort_buffers_if_changed). This function is the
	// single funnel every sorter_needs_rebuild trigger goes through.
	const SortBufferHandles sort_handles_before = sorting_pipeline ? sorting_pipeline->get_buffer_handles() : SortBufferHandles();

	// PR-11a-3c2 (plan section 2.2, P-M3): on the HLOD route the sort is sized from the route's splat reserve K_res, not from
	// max_splats, so a cap change inside the reserve never reaches a rebuild through this funnel. Off the route, unchanged.
	const uint32_t route_reserve = renderer ? renderer->hlod_route_splat_reserve() : 0u;
	uint32_t capacity = MAX<uint32_t>(route_reserve > 0 ? route_reserve : uint32_t(MAX(0, local_performance_settings.max_splats)),
			local_test_data_state.positions.size());
	// #984 review: the instance route's capacity is the PUBLISHED requirement (instances x
	// dispatch chunks x max chunk splats, resident_instance_contract_publisher.cpp), which the
	// publishers size the sorter for and which may exceed the single-instance max_splats
	// budget. A refresh must never rebuild below it: the republish at the end would clamp the
	// contract to the smaller buffers, and the resident publisher's fast path (same source
	// generation, valid RIDs) would keep it there -- a silent, permanent drop of splats.
	if (renderer && renderer->has_instance_pipeline_buffers()) {
		capacity = MAX<uint32_t>(capacity, renderer->get_instance_pipeline_buffers().max_visible_splats);
	}
	if (capacity == 0) {
		capacity = 1;
	}
	if (g_gpu_sorting_config.enable_performance_logging) {
		const uint64_t device_id = render_device ? render_device->get_device_instance_id() : 0;
		GS_LOG_GPU_SORT_DEBUG(vformat("[GPU Sort] Refresh (%s): max_splats=%d capacity=%u device_id=%s",
				p_context ? p_context : "unknown",
				local_performance_settings.max_splats,
				capacity,
				device_id > 0 ? String::num_uint64(device_id) : String("none")));
	}

	Ref<IGPUSorter> new_sorter;
	if (sorting_pipeline) {
		SortingStrategyConfig sort_config = SortingStrategyConfig::load_from_project_settings();
		sorting_pipeline->set_forced_sort_algorithm(_get_forced_sort_algorithm(sort_config));
		new_sorter = sorting_pipeline->rebuild_sorter_if_needed(
				render_device, capacity, sorting_state.sorter_needs_rebuild);
	}

	sorting_state.gpu_sorter = new_sorter;
	sorting_state.sorter_needs_rebuild = false;

	if (!sorting_state.gpu_sorter.is_valid()) {
		// Sorter creation failed - record failure for backoff (GPU-003).
		// The sorter still needs building, so the flag stays armed: the
		// per-frame path (sort_gaussians_for_view) only calls
		// refresh_gpu_sorter while sorter_needs_rebuild is true, so clearing
		// it here would strand the recovery probes forever after the first
		// failure (Codex R1, P1). The backoff gate above - not this flag -
		// rate-limits the actual attempts.
		sorting_state.sorter_needs_rebuild = true;
		if (sorting_state.sorter_init_failure_count < UINT32_MAX) {
			sorting_state.sorter_init_failure_count++;
		}
		sorting_state.last_sorter_init_failure_frame = current_frame;
		const uint64_t backoff_frames =
				GaussianSplatting::sorter_init_backoff_frames(sorting_state.sorter_init_failure_count);
		if (GaussianSplatting::sorter_init_degraded(sorting_state.sorter_init_failure_count)) {
			// Persistent degradation keeps re-surfacing in the log (once per
			// probe interval), mirroring should_warn_unsorted_composite's
			// NOT-one-shot-forever contract.
			GS_LOG_ERROR_DEFAULT(vformat("[GPU Sort] Sorter init failed %d consecutive times - GPU sorting degraded; probing for recovery every %d frames",
					sorting_state.sorter_init_failure_count,
					backoff_frames));
			if (!sorting_state.sorter_init_degraded_reported) {
				// Surface the degraded state through diagnostics once per
				// episode, not only as a log line (GPU-003 remediation).
				sorting_state.sorter_init_degraded_reported = true;
				RenderingError error(RenderingErrorCodes::gpu_sort_unavailable(),
						RenderingError::Severity::RECOVERABLE,
						vformat("GPU sorter initialization failed %d consecutive times; GPU sorting degraded, retrying every %d frames",
								sorting_state.sorter_init_failure_count, backoff_frames));
				error.add_context("failure_count", static_cast<int64_t>(sorting_state.sorter_init_failure_count));
				error.add_context("retry_interval_frames", static_cast<int64_t>(backoff_frames));
				error.add_context("frame", static_cast<int64_t>(current_frame));
				error.add_recovery_step("Free GPU memory (close other GPU-heavy applications); the renderer retries automatically");
				error.add_recovery_step("Enable force_cpu_sort to use CPU sorting on the global route");
				record_rendering_error(error);
			}
		} else {
			GS_LOG_WARN_DEFAULT(vformat("[GPU Sort] Sorter init failed (attempt %d) - backing off for %d frames",
					sorting_state.sorter_init_failure_count,
					backoff_frames));
		}
		// #980: a failed build normally leaves the buffers untouched, but a device change
		// re-initializes the pipeline first; republish if anything moved.
		if (_republish_instance_sort_buffers_if_changed(renderer, sorting_pipeline, render_device, state_mut,
					sort_handles_before, p_context)) {
			instance_sort_cache.valid = false;
		}
		return;
	}

	// Success - reset failure counter
	if (sorting_state.sorter_init_failure_count > 0) {
		GS_LOG_INFO_DEFAULT("[GPU Sort] Sorter init succeeded after previous failures - resetting backoff");
		sorting_state.sorter_init_failure_count = 0;
		sorting_state.sorter_init_degraded_reported = false;
	}

	bool pipeline_manages_buffers = sorting_pipeline &&
			sorting_pipeline->is_managing_buffers();
	if (!pipeline_manages_buffers && sorting_pipeline) {
		_bind_sort_pipeline_host_context(sorting_pipeline, renderer);
		sorting_pipeline->release_sort_buffers();
	}
	if (sorting_pipeline) {
		_bind_sort_pipeline_host_context(sorting_pipeline, renderer);
		sorting_pipeline->ensure_sort_buffers(sorting_state.gpu_sorter->get_max_elements());
	}
	// #980: the rebuild and/or ensure_sort_buffers() above reallocated the pipeline-owned
	// sort buffers whenever the handles differ from the snapshot; the published contract
	// and the pipeline inputs are refreshed from the live handles, and the cached instance
	// order (which lived in the freed buffers) is dropped.
	if (_republish_instance_sort_buffers_if_changed(renderer, sorting_pipeline, render_device, state_mut,
				sort_handles_before, p_context)) {
		instance_sort_cache.valid = false;
	}
}

void RenderSortingOrchestrator::initialize_sorting() {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
	GaussianRenderState::SortingState &sorting_state = state_mut.get_sorting_state_mut();
	RenderingDevice *render_device = nullptr;

	sorting_state.sorter_needs_rebuild = true;
	if (sorting_pipeline) {
		sorting_pipeline->mark_sorter_dirty();
	}

	if (!ensure_rendering_device_fn("initialize_sorting")) {
		sorting_state.sorting_initialized = false;
		return;
	}
	render_device = device_state->rd;
	ERR_FAIL_NULL(render_device);

	uint64_t max_workgroup_x = render_device->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X);
	uint64_t max_invocations = render_device->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_WORKGROUP_INVOCATIONS);
	bool has_compute_limits = max_workgroup_x > 0 && max_invocations > 0;
	bool compute_supported = has_compute_limits && max_workgroup_x >= 256 && max_invocations >= 256;
	if (!compute_supported) {
		GS_LOG_ERROR_DEFAULT("[GPU Sort] Rendering device lacks compute shader capacity; GPU sorting unavailable");
		RenderingError error(RenderingErrorCodes::gpu_sort_unavailable(), RenderingError::Severity::RECOVERABLE,
				"GPU sorting unavailable: compute shader limits below requirements");
		error.add_context("max_workgroup_size_x", static_cast<int64_t>(max_workgroup_x));
		error.add_context("max_workgroup_invocations", static_cast<int64_t>(max_invocations));
		error.add_context("device_name", render_device ? render_device->get_device_name() : String());
		error.add_recovery_step("Enable force_cpu_sort to use CPU sorting fallback");
		error.add_recovery_step("Use a device with compute workgroup size >= 256");
		record_rendering_error(error);
		sorting_state.sorter_needs_rebuild = false;
		sorting_state.sorting_initialized = false;
		if (sorting_state.gpu_sorter.is_valid()) {
			sorting_state.gpu_sorter->shutdown();
			sorting_state.gpu_sorter.unref();
		}
		if (sorting_pipeline) {
			_bind_sort_pipeline_host_context(sorting_pipeline, renderer);
			sorting_pipeline->release_sort_buffers();
		}
		return;
	}

	refresh_gpu_sorter("initialize_sorting");
	sorting_state.sorting_initialized = sorting_state.gpu_sorter.is_valid();
}

Array RenderSortingOrchestrator::run_sort_benchmark(const PackedInt32Array &p_sizes) {
	Array results;
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	GaussianRenderState::SortingState &sorting_state = state_provider.get_sorting_state_mut();
	RenderingDevice *render_device = nullptr;

	if (!ensure_rendering_device_fn("run_sort_benchmark")) {
		return results;
	}
	render_device = device_state->rd;
	ERR_FAIL_NULL_V(render_device, results);

	if (sorting_state.sorter_needs_rebuild) {
		refresh_gpu_sorter("run_sort_benchmark");
	}

	if (!sorting_state.gpu_sorter.is_valid()) {
		GS_LOG_WARN_DEFAULT("[GPU Sort Benchmark] GPU sorter not initialized; skipping benchmark");
		return results;
	}

	const uint32_t sorter_capacity = sorting_state.gpu_sorter->get_max_elements();
	if (sorter_capacity == 0) {
		GS_LOG_WARN_DEFAULT("[GPU Sort Benchmark] GPU sorter has zero capacity; skipping benchmark");
		return results;
	}

	RandomPCG rng;
	rng.randomize();
	Vector<uint8_t> key_data;
	Vector<uint8_t> value_data;
	// #798: the fill loops below are bounded by `size` (<= sorter_capacity), not by the
	// vectors' own size(), and they write through reinterpret_cast<float *>(ptrw()) with no
	// bounds check. Fail closed the same way the zero-capacity branch above does: warn and
	// return the results collected so far (empty here).
	if (!gs_resize_or_fail(key_data, int64_t(sorter_capacity) * int64_t(sizeof(float)),
				"RenderSortingOrchestrator::run_sort_benchmark key_data") ||
			!gs_resize_or_fail(value_data, int64_t(sorter_capacity) * int64_t(sizeof(uint32_t)),
					"RenderSortingOrchestrator::run_sort_benchmark value_data")) {
		GS_LOG_WARN_DEFAULT("[GPU Sort Benchmark] Failed to allocate CPU benchmark buffers; skipping benchmark");
		return results;
	}

	const int size_count = p_sizes.size();
	for (int i = 0; i < size_count; i++) {
		int requested = p_sizes[i];
		if (requested <= 0) {
			continue;
		}

		uint32_t size = (uint32_t)requested;
		if (size > sorter_capacity) {
			GS_LOG_WARN_DEFAULT(vformat("[GPU Sort Benchmark] Requested size %d exceeds sorter capacity %d; skipping",
					size, sorter_capacity));
			continue;
		}

		float *keys = reinterpret_cast<float *>(key_data.ptrw());
		uint32_t *values = reinterpret_cast<uint32_t *>(value_data.ptrw());

		for (uint32_t j = 0; j < size; j++) {
			keys[j] = rng.random(0.0f, 1000.0f);
			values[j] = j;
		}
		GaussianSplatting::fill_sort_padding(keys, values, size, sorter_capacity);

		RID keys_rid = render_device->storage_buffer_create(key_data.size(), key_data);
		if (keys_rid.is_valid()) {
			render_device->set_resource_name(keys_rid, "GS_RenderSortingOrchestrator_BenchmarkKeys");
		}
		RID values_rid = render_device->storage_buffer_create(value_data.size(), value_data);
		if (values_rid.is_valid()) {
			render_device->set_resource_name(values_rid, "GS_RenderSortingOrchestrator_BenchmarkValues");
		}
		GPUBuffer keys_buffer(render_device, keys_rid);
		GPUBuffer values_buffer(render_device, values_rid);

		if (!keys_buffer.is_valid() || !values_buffer.is_valid()) {
			GS_LOG_WARN_DEFAULT("[GPU Sort Benchmark] Failed to allocate GPU buffers for benchmark");
			continue;
		}

		uint64_t submit_start = OS::get_singleton()->get_ticks_usec();
		uint64_t timeline_value = sorting_state.gpu_sorter->sort_async(
				keys_buffer.get(), values_buffer.get(), size);
		uint64_t submit_end = OS::get_singleton()->get_ticks_usec();
		float submit_time_ms = (submit_end - submit_start) / 1000.0f;

		uint64_t wait_start = OS::get_singleton()->get_ticks_usec();
		sorting_state.gpu_sorter->wait_for_completion();
		uint64_t wait_end = OS::get_singleton()->get_ticks_usec();
		const float measured_wait_ms = (wait_end - wait_start) / 1000.0f;
		const float reported_gpu_ms = sorting_state.gpu_sorter->get_last_sort_time_ms();
		const GaussianSplatting::SortBenchmarkTimingMetrics timing =
				GaussianSplatting::compute_sort_benchmark_timing(
						submit_time_ms, measured_wait_ms, reported_gpu_ms, timeline_value);
		if (!timing.async_requested && timing.waited_for_completion) {
			GS_LOG_WARN_DEFAULT(vformat("[GPU Sort Benchmark] sort_async returned no timeline token but wait_for_completion blocked for %.3fms",
					timing.wait_ms));
		}
		if (timing.gpu_ms <= 0.0f) {
			GS_LOG_WARN_DEFAULT("[GPU Sort Benchmark] Sort benchmark sample produced non-positive timing; skipping");
			continue;
		}

		Dictionary sample;
		sample["elements"] = (int)size;
		sample["submit_ms"] = timing.submit_ms;
		sample["wait_ms"] = timing.wait_ms;
		sample["gpu_ms"] = timing.gpu_ms;
		sample["throughput_mpps"] = timing.gpu_ms > 0.0f ? (double(size) / timing.gpu_ms) / 1000.0 : 0.0;
		sample["used_async"] = timing.used_async;
		sample["async_requested"] = timing.async_requested;
		sample["waited_for_completion"] = timing.waited_for_completion;
		sample["algorithm"] = sorting_state.gpu_sorter->get_algorithm_name();
		sample["capacity"] = (int)sorter_capacity;

		results.push_back(sample);

	}

	return results;
}

void RenderSortingOrchestrator::benchmark_sorting_performance() {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
	GaussianRenderState::SortingState &sorting_state = state_mut.get_sorting_state_mut();
	RenderingDevice *render_device = nullptr;

	if (!ensure_rendering_device_fn("benchmark_sorting_performance")) {
		return;
	}
	render_device = device_state->rd;
	ERR_FAIL_NULL(render_device);

	if (sorting_state.sorter_needs_rebuild) {
		refresh_gpu_sorter("benchmark_sorting_performance");
	}

	if (!sorting_state.gpu_sorter.is_valid()) {
		GS_LOG_INFO_DEFAULT("[GPU Sort Benchmark] GPU sorter not initialized; skipping benchmark");
		return;
	}

	const uint32_t sorter_capacity = sorting_state.gpu_sorter->get_max_elements();
	GS_LOG_INFO_DEFAULT("\n=== GPU Sorting Benchmark ===");
	GS_LOG_INFO_DEFAULT("Algorithm: " + sorting_state.gpu_sorter->get_algorithm_name());
	GS_LOG_INFO_DEFAULT("Capacity: " + itos(sorter_capacity) + " elements");

	uint32_t test_sizes[] = {1000, 10000, 50000, 100000, 500000};
	RandomPCG rng;
	rng.randomize();
	Vector<uint8_t> key_data;
	Vector<uint8_t> value_data;
	// #798: same shape as run_sort_benchmark — the fill loops are bounded by `size`, not by
	// the vectors' own size(). Fail closed like the "sorter not initialized" branch above.
	if (!gs_resize_or_fail(key_data, int64_t(sorter_capacity) * int64_t(sizeof(float)),
				"RenderSortingOrchestrator::benchmark_sorting_performance key_data") ||
			!gs_resize_or_fail(value_data, int64_t(sorter_capacity) * int64_t(sizeof(uint32_t)),
					"RenderSortingOrchestrator::benchmark_sorting_performance value_data")) {
		GS_LOG_WARN_DEFAULT("[GPU Sort Benchmark] Failed to allocate CPU benchmark buffers; skipping benchmark");
		return;
	}

	for (uint32_t size : test_sizes) {
		if (size > sorter_capacity) {
			continue;
		}

		float *keys = reinterpret_cast<float *>(key_data.ptrw());
		uint32_t *values = reinterpret_cast<uint32_t *>(value_data.ptrw());

		for (uint32_t i = 0; i < size; i++) {
			keys[i] = rng.random(0.0f, 1000.0f);
			values[i] = i;
		}
		GaussianSplatting::fill_sort_padding(keys, values, size, sorter_capacity);

		RID keys_buffer = render_device->storage_buffer_create(key_data.size(), key_data);
		if (keys_buffer.is_valid()) {
			render_device->set_resource_name(keys_buffer, "GS_RenderSortingOrchestrator_PerfBenchmarkKeys");
		}
		RID values_buffer = render_device->storage_buffer_create(value_data.size(), value_data);
		if (values_buffer.is_valid()) {
			render_device->set_resource_name(values_buffer, "GS_RenderSortingOrchestrator_PerfBenchmarkValues");
		}

		if (!keys_buffer.is_valid() || !values_buffer.is_valid()) {
			GS_LOG_WARN_DEFAULT("[GPU Sort Benchmark] Failed to allocate buffers for benchmark");
			_queue_sort_benchmark_buffer_free(state_mut, render_device, keys_buffer);
			_queue_sort_benchmark_buffer_free(state_mut, render_device, values_buffer);
			continue;
		}

		const float reported_before_ms = sorting_state.gpu_sorter->get_last_sort_time_ms();
		uint64_t submit_start = OS::get_singleton()->get_ticks_usec();
		uint64_t timeline_value = sorting_state.gpu_sorter->sort_async(keys_buffer, values_buffer, size);
		uint64_t submit_end = OS::get_singleton()->get_ticks_usec();
		float submit_time_ms = (submit_end - submit_start) / 1000.0f;

		uint64_t wait_start = OS::get_singleton()->get_ticks_usec();
		sorting_state.gpu_sorter->wait_for_completion();
		uint64_t wait_end = OS::get_singleton()->get_ticks_usec();
		float measured_wait_ms = (wait_end - wait_start) / 1000.0f;
		float reported_ms = sorting_state.gpu_sorter->get_last_sort_time_ms();
		const GaussianSplatting::SortBenchmarkTimingMetrics timing =
				GaussianSplatting::compute_sort_benchmark_timing(
						submit_time_ms, measured_wait_ms, reported_ms, timeline_value);
		if (timeline_value == 0 && !timing.waited_for_completion &&
				(reported_ms <= 0.0f || Math::is_equal_approx(reported_ms, reported_before_ms))) {
			GS_LOG_WARN_DEFAULT(vformat("[GPU Sort Benchmark] sort_async submit failed for %d elements; skipping benchmark sample", size));
			_queue_sort_benchmark_buffer_free(state_mut, render_device, keys_buffer);
			_queue_sort_benchmark_buffer_free(state_mut, render_device, values_buffer);
			continue;
		}
		if (!timing.async_requested && timing.waited_for_completion) {
			GS_LOG_WARN_DEFAULT(vformat("[GPU Sort Benchmark] sort_async returned no timeline token but wait_for_completion blocked for %.3fms",
					timing.wait_ms));
		}
		if (timing.gpu_ms <= 0.0f) {
			GS_LOG_WARN_DEFAULT("[GPU Sort Benchmark] Sort invocation produced non-positive timing");
			_queue_sort_benchmark_buffer_free(state_mut, render_device, keys_buffer);
			_queue_sort_benchmark_buffer_free(state_mut, render_device, values_buffer);
			continue;
		}

		float throughput = timing.gpu_ms > 0.0f ? (size / timing.gpu_ms) / 1000.0f : 0.0f;

		GS_LOG_INFO_DEFAULT(vformat("  %6d elements: submit %.2fms, wait %.2fms, GPU %.2fms, %.2fM elements/sec (async=%s)",
				size,
				timing.submit_ms,
				timing.wait_ms,
				timing.gpu_ms,
				throughput,
				timing.used_async ? "true" : "false"));

		_queue_sort_benchmark_buffer_free(state_mut, render_device, keys_buffer);
		_queue_sort_benchmark_buffer_free(state_mut, render_device, values_buffer);
	}

	GS_LOG_INFO_DEFAULT("==============================\n");
}

GaussianRenderState::SortStageSummary RenderSortingOrchestrator::sort_gaussians_for_view(
		const Transform3D &p_world_to_camera_transform, GaussianRenderState::IndexDomain p_input_domain) {
	auto &cull_state = gpu_culler->get_state();
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
	GaussianRenderState::SortingState &sorting_state = state_mut.get_sorting_state_mut();
	GaussianSplatRenderer::FrameState &frame_state = state_mut.get_frame_state_mut();
	const GaussianSplatRenderer::FrameState &frame_state_view = state_view.get_frame_state_view();
	GaussianSplatRenderer::PerformanceState &performance_state = state_mut.get_performance_state_mut();
	const GaussianSplatRenderer::PerformanceState &performance_state_view = state_view.get_performance_state_view();
	GaussianSplatRenderer::DebugState &debug_state = state_mut.get_debug_state_mut();
	GaussianSplatRenderer::ViewState &view_state = renderer->get_view_state();
	uint32_t available_splats = cull_state.culled_indices.size();
	auto resolve_output_domain_for_input = [](GaussianRenderState::IndexDomain p_domain) {
		switch (p_domain) {
			case GaussianRenderState::IndexDomain::CHUNK_REF:
				return GaussianRenderState::IndexDomain::SPLAT_REF;
			case GaussianRenderState::IndexDomain::GAUSSIAN_GLOBAL:
				return GaussianRenderState::IndexDomain::GAUSSIAN_GLOBAL;
			case GaussianRenderState::IndexDomain::UNKNOWN:
			case GaussianRenderState::IndexDomain::SPLAT_REF:
			default:
				return GaussianRenderState::IndexDomain::UNKNOWN;
		}
	};
	bool sort_executed = false;
	// PR1b: the depth sorts this renderer executed in one renderer frame (stats sort_dispatches_frame/sort_dispatch_frame).
	// On the HLOD route one sort holds the world and the node instances, so a main view with both must count exactly one.
	// Counted on every exit path, once per executed sort.
	struct SortDispatchCounter {
		GaussianRenderState::SortingState &sorting;
		const bool &executed;
		uint64_t frame;
		~SortDispatchCounter() {
			if (!executed) {
				return;
			}
			if (sorting.sort_dispatch_frame != frame) {
				sorting.sort_dispatch_frame = frame;
				sorting.sort_dispatches_frame = 0;
			}
			++sorting.sort_dispatches_frame;
		}
	} sort_dispatch_counter{ sorting_state, sort_executed, uint64_t(frame_state_view.frame_counter) };
	auto build_summary = [&]() {
		GaussianRenderState::SortStageSummary summary;
		summary.sorted_count = sorting_state.sorted_splat_count;
		summary.sort_time_ms = frame_state_view.sort_time_ms;
		summary.did_execute = sort_executed;
		summary.presort_omitted = sort_executed && sorting_pipeline && sorting_pipeline->get_depth_sort_report().state == GaussianSplatting::SortStabilityState::OMITTED;
		summary.input_domain = p_input_domain;
		summary.output_domain = resolve_output_domain_for_input(p_input_domain);
		return summary;
	};
	auto set_active_sort_algorithm = [&](const String &p_algorithm, const String &p_reason) {
		if (sorting_state.active_sort_algorithm != p_algorithm) {
			sorting_state.active_sort_algorithm = p_algorithm;
			sorting_state.sort_switch_reason = p_reason;
		} else if (!p_reason.is_empty()) {
			sorting_state.sort_switch_reason = p_reason;
		} else if (sorting_state.sort_switch_reason.is_empty() ||
				sorting_state.sort_switch_reason == "uninitialized") {
			sorting_state.sort_switch_reason = p_reason;
		}
	};

	SortingStrategyConfig sort_config = SortingStrategyConfig::load_from_project_settings();
	// PR-11a-3a: force_cpu_sort has no CPU path on the instance pipeline (the HLOD route and every instance contract): the
	// override used to send such a frame to the FORCE_CPU_OVERRIDE failure below ("incompatible with instance pipeline"),
	// which sorts nothing, so the world was never drawn and nothing said why. There the override is refused explicitly and
	// the view keeps drawing: the sort runs on the GPU, the reason key, the count and sort_effective_mode say so, and a
	// warning is printed once. #1667 item 1: the refusal keys on the condition that sent the frame to that failure
	// (_instance_pipeline_sorts_this_frame, the same as _sync_instance_sort_inputs below), not on a published contract
	// alone: a contract that fails has_sort_buffers (e.g. hlod_relative without a page table or with generation 0) does
	// not sort on the instance pipeline, so the override still runs the CPU sort there. Evaluated before the deferred
	// rebuild below, as the old branch was (with the override on, that rebuild never ran before the sync).
	const bool force_cpu_requested = sort_config.force_cpu_sort;
	const bool force_cpu_refused = force_cpu_requested && _instance_pipeline_sorts_this_frame(renderer, sorting_pipeline);
	const bool force_cpu_sort = force_cpu_requested && !force_cpu_refused;
	if (force_cpu_refused) {
		sorting_state.force_cpu_refused_reason = "force_cpu_sort_refused_instance_pipeline";
		++sorting_state.force_cpu_refused_sorts;
		WARN_PRINT_ONCE("[GPU Sort] rendering/gaussian_splatting/sorting/force_cpu_sort is refused: the instance pipeline (the HLOD "
						"route) has no CPU sort, so the frame is sorted on the GPU (render stats sort_force_cpu_refused_reason, sort_effective_mode).");
	} else {
		sorting_state.force_cpu_refused_reason = String();
	}
	const bool strict_global_sort = g_gpu_sorting_config.strict_global_sort;
	const bool force_algorithm = sort_config.is_algorithm_forced();
	const String forced_algorithm_name = _algorithm_override_label(sort_config);
	const int force_algorithm_value = static_cast<int>(sort_config.force_algorithm);
	if (sorting_pipeline) {
		sorting_pipeline->set_forced_sort_algorithm(_get_forced_sort_algorithm(sort_config));
	}

	const bool tracking_initialized = runtime_override_tracking_initialized;
	const bool cpu_override_changed = tracking_initialized && last_force_cpu_override != force_cpu_sort;
	const bool algorithm_override_changed = tracking_initialized && last_force_algorithm_override != force_algorithm_value;
	runtime_override_tracking_initialized = true;
	last_force_cpu_override = force_cpu_sort;
	last_force_algorithm_override = force_algorithm_value;
	const bool override_state_changed = cpu_override_changed || algorithm_override_changed;
	if (algorithm_override_changed) {
		sorting_state.sorter_needs_rebuild = true;
		instance_sort_cache.valid = false;
		if (sorting_pipeline) {
			sorting_pipeline->mark_sorter_dirty();
		}
		GS_LOG_GPU_SORT_INFO(vformat("[GPU Sort] Runtime algorithm override changed: %s",
				forced_algorithm_name));
	}
	if (cpu_override_changed) {
		instance_sort_cache.valid = false;
		GS_LOG_GPU_SORT_INFO(vformat("[GPU Sort] Runtime CPU fallback override %s",
				force_cpu_sort ? "enabled" : "disabled"));
	}
	if (override_state_changed) {
		if (force_cpu_sort) {
			sorting_state.sort_switch_reason = "force_cpu_sort override enabled";
		} else if (force_algorithm) {
			sorting_state.sort_switch_reason = vformat("forced GPU algorithm override: %s", forced_algorithm_name);
		} else {
			sorting_state.sort_switch_reason = "runtime sorting overrides disabled";
		}
	}
	sorting_state.override_force_cpu = force_cpu_sort;
	sorting_state.override_force_algorithm = force_algorithm;
	sorting_state.override_forced_algorithm = forced_algorithm_name;

	performance_state.metrics.sort_input_build_time_ms = 0.0f;
	// #980: a DEFERRED rebuild (set_quality_preset, the runtime algorithm override) only arms
	// sorter_needs_rebuild; the refresh used to live below the instance branches, which are
	// themselves gated on !sorter_needs_rebuild, and below the available_splats == 0 exit.
	// On the resident route the global input count IS 0, so the flag was never serviced:
	// the instance route stayed gated and the sort reported COMMON.SKIP.NO_VISIBLE for the
	// rest of the session. Service it here, before anything reads the contract or gates on
	// the flag; refresh_gpu_sorter() republishes the contract's sort buffers if the rebuild
	// reallocated them, so the sync below sees the current handles.
	if (!force_cpu_sort && sorting_state.sorter_needs_rebuild) {
		refresh_gpu_sorter("sort_gaussians_for_view(deferred rebuild)");
	}
	const bool instance_pipeline_buffers_valid = renderer->has_instance_pipeline_buffers();
	uint64_t instance_content_generation = 0;
	uint32_t instance_max_visible_splats = 0;
	uint32_t instance_visible_chunk_count = 0;
	uint32_t instance_max_chunk_splats = 0;
	const bool instance_pipeline_active = _sync_instance_sort_inputs(state_view, renderer, sorting_pipeline,
			&instance_visible_chunk_count);
	const bool input_domain_is_chunk = p_input_domain == GaussianRenderState::IndexDomain::CHUNK_REF;
	const bool input_domain_is_global = p_input_domain == GaussianRenderState::IndexDomain::GAUSSIAN_GLOBAL;
	const bool input_domain_known = input_domain_is_chunk || input_domain_is_global;
	Transform3D instance_camera_to_world;
	bool instance_camera_valid = false;
	if (instance_pipeline_buffers_valid) {
		if (!renderer->sync_region_overrides()) { return build_summary(); }
		instance_content_generation = _mix_sort_buffer_generation(renderer->get_instance_pipeline_content_generation(), renderer->get_region_override_revision());
		// The depth pass writes the instance SH policy into every splat ref, so a policy
		// change (SH setting or LOD reduction) must miss the static instance sort cache.
		if (renderer->get_streaming_state().current_streaming_system.is_valid()) {
			instance_content_generation = _mix_sort_buffer_generation(instance_content_generation,
					renderer->get_streaming_state().current_streaming_system->get_instance_sh_policy());
		}
		// The HLOD draw list holds camera-relative offsets for one origin revision; cached sort order is in that frame.
		// Camera motion WITHIN one revision is not part of this key: it moves the records' camera offsets, so the content
		// generation publish_hlod_bundle() derives from the uploaded list moves with it (#1630; it no longer bumps per
		// publication), and reuse is skipped anyway while a prepared HLOD snapshot is valid.
		// The revision is the explicit key for the case where the frame itself changes.
		instance_content_generation = gs_hlod_gpu::origin_keyed_generation(instance_content_generation,
				renderer->get_instance_pipeline_buffers().hlod_relative,
				renderer->get_instance_pipeline_buffers().hlod_origin_revision);
		instance_max_visible_splats = renderer->get_instance_pipeline_buffers().max_visible_splats;
		instance_max_chunk_splats = renderer->get_instance_pipeline_buffers().max_chunk_splats;
	}
	debug_state.sort_route_uid = RenderRouteUID::COMMON_UNSET_SORT_ROUTE;
	if (!input_domain_known) {
		GS_LOG_ERROR_DEFAULT("[GPU Sort] Index-domain contract violation: sort input domain is unknown");
		_reset_sort_metrics(frame_state, performance_state);
		sorting_state.sorted_splat_count = 0;
		_store_visible_splat_count(frame_state, 0);
		debug_state.sort_route_uid = RenderRouteUID::COMMON_FAIL_SORT_FAILED;
		return build_summary();
	}
	if (input_domain_is_chunk && !instance_pipeline_active) {
		GS_LOG_ERROR_DEFAULT("[GPU Sort] Index-domain contract violation: chunk-domain sort input requires instance pipeline inputs");
		_reset_sort_metrics(frame_state, performance_state);
		sorting_state.sorted_splat_count = 0;
		_store_visible_splat_count(frame_state, 0);
		debug_state.sort_route_uid = RenderRouteUID::COMMON_FAIL_SORT_FAILED;
		return build_summary();
	}
	if (input_domain_is_global && instance_pipeline_active) {
		GS_LOG_ERROR_DEFAULT("[GPU Sort] Index-domain contract violation: global-domain sort input is incompatible with instance pipeline sort");
		_reset_sort_metrics(frame_state, performance_state);
		sorting_state.sorted_splat_count = 0;
		_store_visible_splat_count(frame_state, 0);
		debug_state.sort_route_uid = RenderRouteUID::COMMON_FAIL_SORT_FAILED;
		return build_summary();
	}

	const bool instance_sort_inputs_ready = instance_pipeline_active;
	uint64_t current_cull_signature = 0;
	bool current_cull_signature_computed = false;
	auto compute_current_cull_signature = [&]() -> uint64_t {
		if (current_cull_signature_computed) {
			return current_cull_signature;
		}
		constexpr uint64_t fnv_offset = 1469598103934665603ULL;
		constexpr uint64_t fnv_prime = 1099511628211ULL;
		uint64_t signature = fnv_offset;
		const uint32_t cull_count = MIN(available_splats, static_cast<uint32_t>(cull_state.culled_indices.size()));
		for (uint32_t i = 0; i < cull_count; i++) {
			signature ^= (uint64_t(cull_state.culled_indices[i]) << 32) ^ uint64_t(i);
			signature *= fnv_prime;
		}
		signature ^= uint64_t(cull_count);
		signature *= fnv_prime;
		current_cull_signature = signature;
		current_cull_signature_computed = true;
		return current_cull_signature;
	};
	auto refresh_cull_signature_tracking = [&]() {
		if (instance_pipeline_active) {
			sorting_state.last_cull_indices_signature = 0;
			sorting_state.last_cull_indices_signature_valid = false;
			return;
		}
		if (available_splats == 0 || cull_state.culled_indices.is_empty()) {
			sorting_state.last_cull_indices_signature = 0;
			sorting_state.last_cull_indices_signature_valid = true;
			return;
		}
		sorting_state.last_cull_indices_signature = compute_current_cull_signature();
		sorting_state.last_cull_indices_signature_valid = true;
	};

	auto reset_sort_metrics = [&]() {
		_reset_sort_metrics(frame_state, performance_state);
	};

	auto record_gpu_sort_sample = [&]() {
		GaussianSplatRenderer::SortFrameMetrics sample;
		// Without the depth pre-sort the GPU overlap sort alone orders the frame: still a GPU-sorted frame, but its
		// zero pre-sort time is marked as omitted, never as a measurement.
		sample.presort_omitted = sorting_pipeline && sorting_pipeline->get_depth_sort_report().state == GaussianSplatting::SortStabilityState::OMITTED;
		sample.frame_index = frame_state_view.frame_counter;
		sample.element_count = sorting_state.sorted_splat_count;
		sample.total_ms = frame_state_view.sort_time_ms;
		sample.gpu_ms = frame_state_view.sort_time_ms;
		sample.cpu_ms = 0.0f;
		sample.cpu_selection_ms = performance_state_view.metrics.sort_input_build_time_ms;
		if (sorting_state.gpu_sorter.is_valid()) {
			sample.algorithm = sorting_state.gpu_sorter->get_algorithm_name();
		} else if (sorting_pipeline) {
			sample.algorithm = sorting_pipeline->get_algorithm_name();
		} else {
			sample.algorithm = StringName("GPU");
		}
		sample.used_gpu = true;
		sample.used_cpu_fallback = false;
		sample.used_hybrid = false;
		renderer->record_sort_sample(sample);
	};

	const bool previous_presort_omitted = sorting_pipeline &&
			sorting_pipeline->get_depth_sort_report().state == GaussianSplatting::SortStabilityState::OMITTED;
	auto reuse_previous_sort = [&](const String &p_reason, const char *p_route_uid) -> bool {
		if (previous_presort_omitted) {
			return false; // Compaction indices from an omitted pre-sort cannot back a sorted-order fallback.
		}
		const bool has_valid_sort_buffer = sorting_pipeline && sorting_pipeline->get_sort_indices_buffer().is_valid();
		if (strict_global_sort && has_valid_sort_buffer) {
			return false;
		}
		if (!sorting_pipeline || sorting_state.sorted_splat_count == 0) {
			return false;
		}
		RID sort_indices_buffer = sorting_pipeline->get_sort_indices_buffer();
		if (!sort_indices_buffer.is_valid()) {
			return false;
		}
		GS_LOG_WARN_DEFAULT(vformat("[GPU Sort] %s; reusing previous sorted indices", p_reason));
		reset_sort_metrics();
		debug_state.sort_route_uid = p_route_uid;
		_publish_rendered_splat_count(frame_state, performance_state, sorting_state.sorted_splat_count,
				sorting_state.sorted_splat_count_source_frame);
		set_active_sort_algorithm(sorting_state.active_sort_algorithm, p_reason);
		return true;
	};

	const auto compute_instance_visible_splat_budget = [&](uint32_t p_visible_chunk_count) -> uint32_t {
		if (instance_max_visible_splats == 0 || instance_max_chunk_splats == 0 || p_visible_chunk_count == 0) {
			return 0;
		}
		const uint64_t chunk_budget_u64 = uint64_t(p_visible_chunk_count) * uint64_t(instance_max_chunk_splats);
		const uint32_t chunk_budget = chunk_budget_u64 > uint64_t(UINT32_MAX) ? UINT32_MAX : uint32_t(chunk_budget_u64);
		return MIN(instance_max_visible_splats, chunk_budget);
	};

	// Instance sort-cache reuse with identical camera is exact (not approximate),
	// so it is safe even in strict_global_sort mode.
	if (!renderer->get_resource_state().has_hlod_prepared_bundle() && !force_cpu_sort && !sorting_state.sorter_needs_rebuild &&
			instance_pipeline_active && instance_max_visible_splats > 0 &&
			instance_visible_chunk_count > 0 && instance_max_chunk_splats > 0) {
		instance_camera_to_world = p_world_to_camera_transform.affine_inverse();
		instance_camera_valid = true;
		uint32_t cached_count = 0;
		if (_try_reuse_instance_sort_cache_with_camera(instance_camera_to_world, instance_content_generation,
					instance_max_visible_splats, instance_visible_chunk_count, cached_count)) {
			const uint32_t current_visible_budget = compute_instance_visible_splat_budget(instance_visible_chunk_count);
			// Active-path correctness guard: never reuse cached sort domains larger
			// than the current chunk-domain splat budget.
			// In the instance pipeline, cull_state.culled_indices is not splat-domain,
			// so relying on it can admit stale tails when visibility drops.
			if (cached_count > current_visible_budget) {
				// Do not reuse; fall through to execute a fresh sort below.
			} else {
				sorting_state.sorted_splat_count = cached_count;
				sorting_state.sorted_splat_count_source_frame = instance_sort_cache.count_source_frame;
				_publish_rendered_splat_count(frame_state, performance_state, cached_count,
						sorting_state.sorted_splat_count_source_frame);
				reset_sort_metrics();
				debug_state.sort_route_uid = RenderRouteUID::INSTANCE_SORT_CACHED;
				sorting_state.last_sort_world_to_camera_transform = p_world_to_camera_transform;
				sorting_state.last_sort_transform_valid = true;
				gpu_culler->get_config().cull_params_dirty = false;
				if (sorting_state.active_sort_algorithm == "uninitialized") {
					set_active_sort_algorithm("GPU (cached)", "reused cached sort indices");
				}
				refresh_cull_signature_tracking();
				return build_summary();
			}
		}
	}

	// HLOD disables reuse above and requires fresh depth/compaction; exact tile keys replace its pre-sort.
	// Its CPU cut does not populate the legacy culled_indices splat domain.
	if (!force_cpu_sort && !sorting_state.sorter_needs_rebuild &&
			instance_pipeline_active && instance_sort_inputs_ready) {
		if (sorting_pipeline) {
			_bind_sort_pipeline_host_context(sorting_pipeline, renderer);
		}
		const bool _gpu_sort_ok = sorting_pipeline && sorting_pipeline->sort_gaussians_gpu(p_world_to_camera_transform,
				_build_sort_frame_context(state_view, state_mut, view_state));
		if (_gpu_sort_ok) {
			sorting_state.sorted_splat_count_source_frame = sorting_pipeline->get_published_instance_count_source_frame();
			frame_state.visible_splat_count_source_frame = sorting_state.sorted_splat_count_source_frame;
			sort_executed = true;
			// Compatibility route UID also covers depth/compaction without pre-sort. depth_sort_stability
			// and the per-frame omission receipt distinguish it without rewriting route baselines.
			debug_state.sort_route_uid = RenderRouteUID::INSTANCE_SORT_GPU;
			sorting_state.last_sort_world_to_camera_transform = p_world_to_camera_transform;
			sorting_state.last_sort_transform_valid = true;
			gpu_culler->get_config().cull_params_dirty = false;
			String gpu_algorithm = sorting_state.gpu_sorter.is_valid()
					? sorting_state.gpu_sorter->get_algorithm_name()
					: sorting_pipeline->get_algorithm_name();
			if (gpu_algorithm.is_empty()) {
				gpu_algorithm = "GPU";
			}
			String gpu_switch_reason = force_algorithm
					? vformat("forced GPU algorithm override: %s", forced_algorithm_name)
					: String("automatic GPU algorithm selection");
			set_active_sort_algorithm(gpu_algorithm, gpu_switch_reason);
			record_gpu_sort_sample();
			if (sorting_pipeline->get_depth_sort_report().state == GaussianSplatting::SortStabilityState::OMITTED) {
				instance_sort_cache.valid = false;
			} else if (instance_max_visible_splats > 0) {
				if (!instance_camera_valid) {
					instance_camera_to_world = p_world_to_camera_transform.affine_inverse();
					instance_camera_valid = true;
				}
				_update_instance_sort_cache_with_camera(instance_camera_to_world, instance_content_generation,
						instance_max_visible_splats, instance_visible_chunk_count, sorting_state.sorted_splat_count);
			}
			refresh_cull_signature_tracking();
			return build_summary();
		}
	}

	if (available_splats == 0) {
		debug_state.sort_route_uid = RenderRouteUID::COMMON_SKIP_NO_VISIBLE;
		_store_visible_splat_count(frame_state, 0, frame_state.frame_counter);
		sorting_state.sorted_splat_count = 0;
		sorting_state.sorted_splat_count_source_frame = frame_state.frame_counter;
		_reset_sort_metrics(frame_state, performance_state);
		// Fix: Reset cull_params_dirty on early return to prevent stuck dirty state
		gpu_culler->get_config().cull_params_dirty = false;
		refresh_cull_signature_tracking();
		return build_summary();
	}

	bool camera_moved = true;
	if (sorting_state.last_sort_transform_valid) {
		camera_moved = _is_sort_camera_move_significant(
			sorting_state.last_sort_world_to_camera_transform,
			p_world_to_camera_transform);
	}
	// Async CPU readback can lag the actual sorted index buffer by a frame.
	// Keep the mismatch for diagnostics only; do not let it drive re-sort decisions.
	const bool stale_cpu_count_mismatch = (sorting_state.sorted_splat_count != available_splats);
	uint32_t instance_visible_splats = (instance_pipeline_active && sorting_pipeline && instance_max_visible_splats > 0)
			? MIN(sorting_pipeline->get_last_instance_visible_splat_count(), instance_max_visible_splats)
			: 0u;
	if (instance_visible_splats > 0 && instance_visible_chunk_count > 0 && instance_max_chunk_splats > 0) {
		const uint64_t chunk_budget_u64 = uint64_t(instance_visible_chunk_count) * uint64_t(instance_max_chunk_splats);
		const uint32_t chunk_budget = chunk_budget_u64 > uint64_t(UINT32_MAX) ? UINT32_MAX : uint32_t(chunk_budget_u64);
		instance_visible_splats = MIN(instance_visible_splats, chunk_budget);
	}

	bool cull_signature_untracked = false;
	bool cull_signature_mismatch = false;
	const bool can_validate_previous_global_sort =
			!instance_pipeline_active &&
			available_splats > 0 &&
			sorting_state.last_sort_transform_valid &&
			sorting_pipeline &&
			sorting_pipeline->get_sort_indices_buffer().is_valid();
	if (can_validate_previous_global_sort) {
		cull_signature_untracked = !sorting_state.last_cull_indices_signature_valid;
		if (!cull_signature_untracked &&
				!camera_moved &&
				!gpu_culler->get_config().cull_params_dirty &&
				!override_state_changed) {
			cull_signature_mismatch =
					sorting_state.last_cull_indices_signature != compute_current_cull_signature();
		}
	}

	bool need_sort = camera_moved ||
			!sorting_state.last_sort_transform_valid ||
			gpu_culler->get_config().cull_params_dirty ||
			override_state_changed ||
			cull_signature_untracked ||
			cull_signature_mismatch;

	// DEBUG: Track which path we're taking
	if (renderer->get_debug_config().enable_sort_path_logs) {
		static int debug_frame = 0;
		const int log_interval = renderer->get_debug_config().frame_log_frequency;
		if (log_interval > 0 && (++debug_frame == 1 || (debug_frame % log_interval == 0))) {
			GS_LOG_GPU_SORT_DEBUG(vformat("[SORT-PATH] need_sort=%s camera_moved=%s count_mismatch=%s transform_valid=%s cull_dirty=%s override_changed=%s available=%d",
				need_sort ? "YES" : "no",
				camera_moved ? "YES" : "no",
				stale_cpu_count_mismatch ? "cpu-ignored" : "no",
				sorting_state.last_sort_transform_valid ? "yes" : "NO",
				gpu_culler->get_config().cull_params_dirty ? "YES" : "no",
				override_state_changed ? "YES" : "no",
				available_splats));
		}
	}

	if (!need_sort) {
		const bool can_reuse_previous_sorted =
				!previous_presort_omitted && sorting_pipeline &&
				sorting_pipeline->get_sort_indices_buffer().is_valid() &&
				((!instance_pipeline_active && available_splats > 0) ||
						(instance_pipeline_active && sorting_state.sorted_splat_count > 0));
		if (can_reuse_previous_sorted) {
			// In the global path the current cull domain is authoritative. Reuse the
			// previous sorted buffer without trusting a possibly stale CPU-side count.
			const uint32_t reused_count = instance_pipeline_active ? sorting_state.sorted_splat_count : available_splats;
			sorting_state.sorted_splat_count = reused_count;
			if (!instance_pipeline_active) {
				sorting_state.sorted_splat_count_source_frame = frame_state.frame_counter;
			}
			_publish_rendered_splat_count(frame_state, performance_state, reused_count,
					sorting_state.sorted_splat_count_source_frame);
		} else if (available_splats > 0) {
			// No reusable sorted buffer on a camera-stable frame. Publishing an
			// unsorted identity order or seeding from current cull order would
			// produce depth-incorrect frames, so force a real sort this frame
			// instead of returning with stale/invalid state.
			need_sort = true;
			sorting_state.last_sort_transform_valid = false;
			GS_LOG_WARN_DEFAULT("[GPU Sort] Missing previous sorted buffer on camera-stable frame; forcing immediate re-sort");
		}
		if (!need_sort) {
			refresh_cull_signature_tracking();
			reset_sort_metrics();
			debug_state.sort_route_uid = RenderRouteUID::COMMON_SKIP_CAMERA_STABLE;
			return build_summary();
		}
	}

	auto apply_sort_buffer_update = [&](uint32_t p_count) {
		if (!sorting_pipeline) {
			return;
		}
		_bind_sort_pipeline_host_context(sorting_pipeline, renderer);
		sorting_pipeline->ensure_sort_buffers(p_count);
		RID sort_indices_buffer = sorting_pipeline->get_sort_indices_buffer();
		if (!sort_indices_buffer.is_valid() || sorting_state.sort_index_bytes.is_empty()) {
			return;
		}
		RenderingDevice *target_device = renderer->get_resource_owner(sort_indices_buffer, renderer->get_device_state().rd);
		if (!target_device) {
			target_device = renderer->get_device_state().rd;
		}
		if (target_device) {
			target_device->buffer_update(sort_indices_buffer, 0,
					sorting_state.sort_index_bytes.size(),
					sorting_state.sort_index_bytes.ptr());
		}
	};

	auto record_cpu_sort_sample = [&](uint32_t p_count, float p_cpu_time_ms, const StringName &p_algorithm) {
		GaussianSplatRenderer::SortFrameMetrics sample;
		sample.frame_index = frame_state_view.frame_counter;
		sample.element_count = p_count;
		sample.total_ms = p_cpu_time_ms;
		sample.gpu_ms = 0.0f;
		sample.cpu_ms = p_cpu_time_ms;
		sample.cpu_selection_ms = performance_state_view.metrics.sort_input_build_time_ms;
		sample.algorithm = p_algorithm;
		sample.used_gpu = false;
		sample.used_cpu_fallback = true;
		sample.used_hybrid = false;
		renderer->record_sort_sample(sample);
	};

	auto run_cpu_sort = [&](const String &p_reason, bool p_forced) -> bool {
		if (!input_domain_is_global) {
			GS_LOG_ERROR_DEFAULT(vformat("[CPU Sort] Index-domain contract violation: CPU fallback requires gaussian_global input (got %s)",
					GaussianRenderState::index_domain_to_string(p_input_domain)));
			return false;
		}
		uint64_t sort_start = OS::get_singleton()->get_ticks_usec();
		auto &cpu_cull_state = gpu_culler->get_state();

		const uint32_t original_distances_count = cpu_cull_state.culled_distances_sq.size();
		const uint32_t original_importance_count = cpu_cull_state.culled_importance_weights.size();

		if ((uint32_t)cpu_sort_entries_scratch.size() < available_splats) {
			cpu_sort_entries_scratch.resize(available_splats);
		}
		CpuSortEntry *entries = cpu_sort_entries_scratch.ptr();
		bool positions_ready = true;
		for (uint32_t i = 0; i < available_splats; i++) {
			Vector3 position;
			const uint32_t source_index = cpu_cull_state.culled_indices[i];
			if (!_get_sort_position(*renderer, source_index, position)) {
				positions_ready = false;
				break;
			}
			Vector3 view_pos = p_world_to_camera_transform.xform(position);
			float depth = -view_pos.z;
			if (Math::is_nan(depth) || Math::is_inf(depth)) {
				depth = 1e10f;
			}
			entries[i].depth = depth;
			entries[i].index = source_index;
			entries[i].source_index = i;
		}

		if (!GaussianSplatting::allow_unsorted_cpu_fallback_in_orchestrator(strict_global_sort, positions_ready)) {
			GS_LOG_WARN_DEFAULT(vformat("[CPU Sort] Strict global sort: positions unavailable, refusing unsorted fallback (%s).",
					p_reason));
			return false;
		}

		if (positions_ready) {
			if ((uint32_t)cpu_sort_original_distances_scratch.size() < original_distances_count) {
				cpu_sort_original_distances_scratch.resize(original_distances_count);
			}
			for (uint32_t i = 0; i < original_distances_count; i++) {
				cpu_sort_original_distances_scratch[i] = cpu_cull_state.culled_distances_sq[i];
			}
			if ((uint32_t)cpu_sort_original_importance_scratch.size() < original_importance_count) {
				cpu_sort_original_importance_scratch.resize(original_importance_count);
			}
			for (uint32_t i = 0; i < original_importance_count; i++) {
				cpu_sort_original_importance_scratch[i] = cpu_cull_state.culled_importance_weights[i];
			}

			struct CpuSortComparator {
				_FORCE_INLINE_ bool operator()(const CpuSortEntry &a, const CpuSortEntry &b) const {
					return a.depth < b.depth;
				}
			};
			SortArray<CpuSortEntry, CpuSortComparator> sorter;
			sorter.sort(entries, static_cast<int>(available_splats));

			if ((uint32_t)cpu_cull_state.culled_indices.size() != available_splats) {
				cpu_cull_state.culled_indices.resize(available_splats);
			}
			if ((uint32_t)cpu_cull_state.culled_distances_sq.size() < available_splats) {
				cpu_cull_state.culled_distances_sq.resize(available_splats);
			}
			if ((uint32_t)cpu_cull_state.culled_importance_weights.size() < available_splats) {
				cpu_cull_state.culled_importance_weights.resize(available_splats);
			}

			for (uint32_t i = 0; i < available_splats; i++) {
				const CpuSortEntry &entry = entries[i];
				cpu_cull_state.culled_indices[i] = entry.index;
				if (entry.source_index < original_distances_count) {
					cpu_cull_state.culled_distances_sq[i] = cpu_sort_original_distances_scratch[entry.source_index];
				}
				if (entry.source_index < original_importance_count) {
					cpu_cull_state.culled_importance_weights[i] = cpu_sort_original_importance_scratch[entry.source_index];
				}
			}
		}

		// #798: sort_index_bytes is a PERSISTENT scratch vector, so a failed grow leaves it
		// non-empty at its old, too-short size with a still-valid ptrw() -- writing
		// available_splats entries through it is a silent heap overflow, not a null fault
		// (CowData::_fork_allocate() only nulls _ptr when shrinking to zero). The write loop
		// is bounded by available_splats, not by the vector's own size(), so it must be
		// checked. gs_resize_or_fail() clear()s on failure, which also keeps the
		// is_empty() guard in apply_sort_buffer_update() honest. Fail closed with this
		// lambda's existing contract -- return false, publish nothing -- so the fallback
		// policy in execute_sort_fallback_policy() moves on instead of shipping a partial
		// permutation. The count is widened to int64_t so the byte product cannot wrap on a
		// 32-bit size_t build.
		if (!gs_resize_or_fail(sorting_state.sort_index_bytes,
					int64_t(available_splats) * int64_t(sizeof(uint32_t)),
					"RenderSortingOrchestrator::run_cpu_sort sort_index_bytes")) {
			return false;
		}
		uint32_t *sorted_indices = reinterpret_cast<uint32_t *>(sorting_state.sort_index_bytes.ptrw());
		for (uint32_t i = 0; i < available_splats; i++) {
			sorted_indices[i] = cpu_cull_state.culled_indices[i];
		}

		apply_sort_buffer_update(available_splats);

		uint64_t sort_end = OS::get_singleton()->get_ticks_usec();
		float cpu_time_ms = (sort_end - sort_start) / 1000.0f;

		sort_executed = true;
		sorting_state.sorted_splat_count = available_splats;
		sorting_state.sorted_splat_count_source_frame = frame_state.frame_counter;
		_publish_rendered_splat_count(frame_state, performance_state, available_splats, frame_state.frame_counter);
		frame_state.sort_time_ms = cpu_time_ms;
		performance_state.metrics.sort_submission_time_ms = cpu_time_ms;
		performance_state.metrics.sort_wait_time_ms = 0.0f;
		performance_state.metrics.async_sort_used = false;
		performance_state.metrics.async_sort_waited = false;
		performance_state.metrics.async_overlap_efficiency = 0.0f;

		sorting_state.last_sort_world_to_camera_transform = p_world_to_camera_transform;
		sorting_state.last_sort_transform_valid = true;
		gpu_culler->get_config().cull_params_dirty = false;

		StringName algorithm = positions_ready ? StringName(p_forced ? "CPU (forced)" : "CPU") : StringName("CPU (unsorted)");
		String switch_reason = p_forced
				? String("force_cpu_sort override enabled")
				: p_reason;
		if (!positions_ready) {
			switch_reason += " (positions unavailable)";
		}
		set_active_sort_algorithm(String(algorithm), switch_reason);
		record_cpu_sort_sample(available_splats, cpu_time_ms, algorithm);
		refresh_cull_signature_tracking();

		if (!positions_ready) {
			GS_LOG_WARN_DEFAULT(vformat("[CPU Sort] %s; using unsorted culled order", p_reason));
		}
		return true;
	};

		auto execute_sort_fallback_policy = [&](GaussianSplatting::SortFallbackScenario p_scenario,
												const String &p_reason,
												const String &p_failure_log = String()) {
			const GaussianSplatting::SortFallbackPolicyDecision policy =
					GaussianSplatting::build_sort_fallback_policy(p_scenario, instance_pipeline_active, strict_global_sort);
			const char *reuse_route_uid = instance_pipeline_active
					? RenderRouteUID::INSTANCE_SORT_CACHED
					: RenderRouteUID::COMMON_FAIL_SORT_FAILED;
			for (uint32_t i = 0; i < policy.action_count; i++) {
				switch (policy.actions[i]) {
				case GaussianSplatting::SortFallbackAction::REUSE_PREVIOUS_SORT:
					if (reuse_previous_sort(p_reason, reuse_route_uid)) {
						return;
					}
					break;
				case GaussianSplatting::SortFallbackAction::RUN_CPU_SORT:
					if (run_cpu_sort(p_reason, policy.cpu_sort_forced)) {
						debug_state.sort_route_uid = RenderRouteUID::INSTANCE_SORT_CPU_FALLBACK;
						return;
					}
					break;
				case GaussianSplatting::SortFallbackAction::FAIL:
				default:
					if (!p_failure_log.is_empty()) {
						GS_LOG_WARN_DEFAULT(p_failure_log);
					}
					reset_sort_metrics();
					debug_state.sort_route_uid = RenderRouteUID::COMMON_FAIL_SORT_FAILED;
					sorting_state.sorted_splat_count = 0;
					sorting_state.last_sort_transform_valid = false;
					_store_visible_splat_count(frame_state, 0);
					return;
			}
		}
		reset_sort_metrics();
		debug_state.sort_route_uid = RenderRouteUID::COMMON_FAIL_SORT_FAILED;
		sorting_state.sorted_splat_count = 0;
		sorting_state.last_sort_transform_valid = false;
		_store_visible_splat_count(frame_state, 0);
	};

	if (force_cpu_sort) {
		const String reason = instance_pipeline_active
				? String("force_cpu_sort override incompatible with instance pipeline")
				: String("CPU sort forced");
		const String failure_log = instance_pipeline_active
				? String("[GPU Sort] force_cpu_sort override requested with instance pipeline but no valid fallback was available")
				: String();
		execute_sort_fallback_policy(GaussianSplatting::SortFallbackScenario::FORCE_CPU_OVERRIDE, reason, failure_log);
		return build_summary();
	}

	if (!renderer->ensure_rendering_device("sort_gaussians_for_view")) {
		GS_LOG_ERROR_DEFAULT("[GPU Sort] Rendering device unavailable; skipping sort");
		reset_sort_metrics();
		debug_state.sort_route_uid = RenderRouteUID::COMMON_FAIL_NO_DEVICE;
		sorting_state.sorted_splat_count = 0;
		sorting_state.last_sort_transform_valid = false;
		_store_visible_splat_count(frame_state, 0);
		return build_summary();
	}

	if (sorting_state.sorter_needs_rebuild) {
		refresh_gpu_sorter("sort_gaussians_for_view");
	}

	if (!sorting_state.gpu_sorter.is_valid()) {
		GS_LOG_WARN_DEFAULT(vformat("[GPU Sort] Requested sorter unavailable (requested=%s); falling back",
				forced_algorithm_name));
		execute_sort_fallback_policy(
				GaussianSplatting::SortFallbackScenario::SORTER_UNAVAILABLE,
				vformat("Requested sorter unavailable (requested=%s)", forced_algorithm_name));
		return build_summary();
	}

	if (sorting_pipeline) {
		_bind_sort_pipeline_host_context(sorting_pipeline, renderer);
	}
	if (sorting_pipeline &&
			sorting_pipeline->sort_gaussians_gpu(p_world_to_camera_transform,
					_build_sort_frame_context(state_view, state_mut, view_state))) {
		sorting_state.sorted_splat_count_source_frame = instance_pipeline_active
				? sorting_pipeline->get_published_instance_count_source_frame() : -1;
		frame_state.visible_splat_count_source_frame = sorting_state.sorted_splat_count_source_frame;
		sort_executed = true;
		debug_state.sort_route_uid = RenderRouteUID::INSTANCE_SORT_GPU;
		sorting_state.last_sort_world_to_camera_transform = p_world_to_camera_transform;
		sorting_state.last_sort_transform_valid = true;
		gpu_culler->get_config().cull_params_dirty = false;
		refresh_cull_signature_tracking();
		String gpu_algorithm = sorting_state.gpu_sorter->get_algorithm_name();
		if (gpu_algorithm.is_empty()) {
			gpu_algorithm = "GPU";
		}
		String gpu_switch_reason = force_algorithm
				? vformat("forced GPU algorithm override: %s", forced_algorithm_name)
				: String("automatic GPU algorithm selection");
		set_active_sort_algorithm(gpu_algorithm, gpu_switch_reason);
		record_gpu_sort_sample();
		return build_summary();
	}

	GS_LOG_WARN_DEFAULT("[GPU Sort] GPU sort failed; falling back");
	execute_sort_fallback_policy(
			GaussianSplatting::SortFallbackScenario::GPU_SORT_FAILED,
			"GPU sort failed");
	return build_summary();
}

void RenderSortingOrchestrator::force_sort_for_view(const Transform3D &p_world_to_camera_transform) {
	if (!renderer->ensure_rendering_device("force_sort_for_view")) {
		return;
	}

	// #351: force_sort_for_view runs OUTSIDE render_scene_instance and never produces a
	// per-frame route decision. Its streaming path reaches build_frame_plan via
	// render_streaming_frame -> execute_frame_entry, which consumes the renderer's
	// authoritative decision. Reset it here (as the shadow pass does) so that decision is
	// derived fresh from the current backend policy for this sort, never inherited stale
	// from a prior resident/streaming/skip frame.
	renderer->reset_authoritative_route_decision();

	Transform3D view_transform = p_world_to_camera_transform.affine_inverse();

	const auto &view_state = renderer->get_view_state();
	Projection projection = view_state.last_camera_projection;
	if (projection.get_z_far() <= projection.get_z_near()) {
		projection.set_perspective(60.0f, 16.0f / 9.0f, 0.1f, 1000.0f);
	}

	Size2i viewport_size = view_state.manual_viewport_override;
	if (viewport_size.x <= 0 || viewport_size.y <= 0) {
		viewport_size = Size2i(1280, 720);
	}

	// Runtime validation invokes force_sort_for_view outside render_scene_instance().
	// Route through streaming orchestration first so instance cull/sort buffers are
	// built and GPU radix has valid inputs.
	GaussianSplatRenderer::FrameBackendPlan backend_plan =
			renderer->build_frame_backend_plan(renderer->get_streaming_state().current_streaming_system.is_valid());
	if (renderer->streaming_orchestrator) {
		if (backend_plan.should_attempt_streaming_bootstrap &&
				renderer->streaming_orchestrator->ensure_instance_streaming_system(backend_plan)) {
			backend_plan.streaming_ready = renderer->get_streaming_state().current_streaming_system.is_valid();
		}
		auto &streaming_state = renderer->get_streaming_state();
		if (!backend_plan.prefer_resident_backend &&
				backend_plan.streaming_requested && backend_plan.streaming_ready &&
				streaming_state.current_streaming_system.is_valid()) {
			const bool stream_rendered = renderer->streaming_orchestrator->render_streaming_frame(
					nullptr,
					p_world_to_camera_transform,
					view_transform,
					projection,
					projection,
					nullptr,
					backend_plan);
			if (stream_rendered) {
				return;
			}
			WARN_PRINT_ONCE("[GaussianSplatRenderer] force_sort_for_view streaming path not ready; using cull+sort fallback.");
		}
	}

	GaussianRenderState::CullStageOutput cull_output = cull_for_view(view_transform, projection, viewport_size);
	(void)sort_gaussians_for_view(view_transform, cull_output.visible_domain);
}

void GaussianSplatRenderer::refresh_gpu_sorter(const char *p_context) {
	sorting_orchestrator->refresh_gpu_sorter(p_context);
}

bool GaussianSplatRenderer::rebuild_gpu_sorter_beside(uint32_t p_capacity, const char *p_context) {
	return sorting_orchestrator && sorting_orchestrator->rebuild_gpu_sorter_beside(p_capacity, p_context);
}

void GaussianSplatRenderer::initialize_sorting() {
	sorting_orchestrator->initialize_sorting();
}

void GaussianSplatRenderer::reload_gpu_sorting_config_from_project_settings() {
	g_gpu_sorting_config.load_from_project_settings();
	if (!g_gpu_sorting_config.validate()) {
		GS_LOG_GPU_SORT_ERROR(vformat("[GPU Sort] Invalid runtime sorting config; restoring defaults: %s",
				g_gpu_sorting_config.get_validation_errors()));
		g_gpu_sorting_config.reset_to_defaults();
	} else {
		// #634: valid but possibly non-portable (e.g. radix_bits=8 x workgroup_size=512
		// needs 18 KB scatter shared memory). Warn on the reachable path; the runtime
		// probe already degrades gracefully, so this stays a non-fatal warning.
		const String portability_warnings = g_gpu_sorting_config.get_portability_warnings();
		if (!portability_warnings.is_empty()) {
			GS_LOG_GPU_SORT_WARN(vformat("[GPU Sort] %s", portability_warnings));
		}
	}
	if (sorting_orchestrator) {
		SortingState &sorting_state = get_sorting_state();
		sorting_state.sorter_needs_rebuild = true;
	}
	if (subsystem_state.sorting_pipeline.is_valid()) {
		subsystem_state.sorting_pipeline->mark_sorter_dirty();
	}
	refresh_gpu_sorter("reload_gpu_sorting_config_from_project_settings");
}

Array GaussianSplatRenderer::run_sort_benchmark(const PackedInt32Array &p_sizes) {
	return sorting_orchestrator->run_sort_benchmark(p_sizes);
}

void GaussianSplatRenderer::benchmark_sorting_performance() {
	sorting_orchestrator->benchmark_sorting_performance();
}

void GaussianSplatRenderer::force_sort_for_view(const Transform3D &p_world_to_camera_transform) {
	RenderingServer *rs = RenderingServer::get_singleton();
	bool dispatch_submitted = false;
	if (rs && !rs->is_on_render_thread()) {
		if (_dispatch_call_on_render_thread_blocking(
					callable_mp(this, &GaussianSplatRenderer::_force_sort_for_view_on_render_thread).bind(p_world_to_camera_transform),
					&dispatch_submitted)) {
			return;
		}
		if (dispatch_submitted) {
			GS_LOG_RENDERER_WARN("[GaussianSplatRenderer] force_sort_for_view dispatch timed out after submit; skipping unsafe local fallback");
			return;
		}
	}
	sorting_orchestrator->force_sort_for_view(p_world_to_camera_transform);
}

void GaussianSplatRenderer::_force_sort_for_view_on_render_thread(uint64_t p_request_id, const Transform3D &p_world_to_camera_transform) {
	sorting_orchestrator->force_sort_for_view(p_world_to_camera_transform);
	_notify_render_thread_dispatch_completed(p_request_id);
}

// Sort cache methods (merged from RenderSortCacheOrchestrator)

void RenderSortingOrchestrator::set_static_sort_cache_enabled(bool p_enabled) {
	gpu_culler->get_state().static_sort_cache_enabled = p_enabled;
	if (!p_enabled) {
		instance_sort_cache.valid = false;
	}
}

void RenderSortingOrchestrator::invalidate_static_chunk_caches(bool p_free_rids) {
	instance_sort_cache.valid = false;

	// The visible-static-chunk list lives in the culler's CullingState, so an absent culler
	// means there is nothing to free. Guarding is required, not defensive dressing: this runs
	// from _teardown_resources, which is reached AFTER the culler has been released -- an
	// unguarded deref crashed teardown outright once the culler-unavailable state became
	// genuinely constructible. (#694)
	if (p_free_rids && gpu_culler != nullptr) {
		gpu_culler->get_state().visible_static_chunk_indices.clear();
	}
}

const Transform3D &RenderSortingOrchestrator::_get_camera_to_world_cached(const Transform3D &p_world_to_camera_transform) {
	if (!cached_camera_to_world_valid ||
			!p_world_to_camera_transform.origin.is_equal_approx(cached_world_to_camera.origin) ||
			!p_world_to_camera_transform.basis.is_equal_approx(cached_world_to_camera.basis)) {
		cached_world_to_camera = p_world_to_camera_transform;
		cached_camera_to_world = p_world_to_camera_transform.affine_inverse();
		cached_camera_to_world_valid = true;
	}
	return cached_camera_to_world;
}

bool RenderSortingOrchestrator::try_reuse_instance_sort_cache(const Transform3D &p_world_to_camera_transform,
		uint64_t p_content_generation, uint32_t p_max_visible_splats, uint32_t p_visible_chunk_count,
		uint32_t &r_sorted_count) {
	const Transform3D &camera_to_world = _get_camera_to_world_cached(p_world_to_camera_transform);
	return _try_reuse_instance_sort_cache_with_camera(camera_to_world, p_content_generation,
			p_max_visible_splats, p_visible_chunk_count, r_sorted_count);
}

void RenderSortingOrchestrator::update_instance_sort_cache(const Transform3D &p_world_to_camera_transform,
		uint64_t p_content_generation, uint32_t p_max_visible_splats, uint32_t p_visible_chunk_count,
		uint32_t p_sorted_count) {
	const Transform3D &camera_to_world = _get_camera_to_world_cached(p_world_to_camera_transform);
	_update_instance_sort_cache_with_camera(camera_to_world, p_content_generation, p_max_visible_splats,
			p_visible_chunk_count, p_sorted_count);
}

bool RenderSortingOrchestrator::_try_reuse_instance_sort_cache_with_camera(const Transform3D &p_camera_to_world,
		uint64_t p_content_generation, uint32_t p_max_visible_splats, uint32_t p_visible_chunk_count,
		uint32_t &r_sorted_count) {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
	GaussianSplatRenderer::PerformanceState &performance_state = state_mut.get_performance_state_mut();
	if (!gpu_culler->get_state().static_sort_cache_enabled) {
		return false;
	}
	if (!instance_sort_cache.valid || p_max_visible_splats == 0) {
		performance_state.metrics.sort_cache_misses++;
		return false;
	}
	if (instance_sort_cache.content_generation != p_content_generation ||
			instance_sort_cache.max_visible_splats != p_max_visible_splats ||
			instance_sort_cache.visible_chunk_count != p_visible_chunk_count) {
		performance_state.metrics.sort_cache_misses++;
		return false;
	}
	if (!sorting_pipeline || !sorting_pipeline->get_sort_indices_buffer().is_valid()) {
		performance_state.metrics.sort_cache_misses++;
		return false;
	}

	Vector3 camera_forward = -p_camera_to_world.basis.get_column(2);
	if (!camera_forward.is_zero_approx()) {
		camera_forward.normalize();
	} else {
		camera_forward = Vector3(0, 0, -1);
	}
	Vector3 camera_position = p_camera_to_world.origin;

	float dot = instance_sort_cache.camera_direction.is_zero_approx()
			? -1.0f
			: camera_forward.dot(instance_sort_cache.camera_direction);
	if (gpu_culler->get_state().sort_cache_angle_cos_threshold > 0.0f &&
			dot < gpu_culler->get_state().sort_cache_angle_cos_threshold) {
		performance_state.metrics.sort_cache_misses++;
		return false;
	}

	if (gpu_culler->get_state().sort_cache_position_threshold_sq > 0.0f) {
		Vector3 delta = instance_sort_cache.camera_position - camera_position;
		if (delta.length_squared() > gpu_culler->get_state().sort_cache_position_threshold_sq) {
			performance_state.metrics.sort_cache_misses++;
			return false;
		}
	}

	instance_sort_cache.camera_direction = camera_forward;
	instance_sort_cache.camera_position = camera_position;
	r_sorted_count = p_visible_chunk_count == 0
			? 0u
			: MIN(instance_sort_cache.sorted_count, p_max_visible_splats);
	performance_state.metrics.sort_cache_hits++;
	return true;
}

void RenderSortingOrchestrator::_update_instance_sort_cache_with_camera(const Transform3D &p_camera_to_world,
		uint64_t p_content_generation, uint32_t p_max_visible_splats, uint32_t p_visible_chunk_count,
		uint32_t p_sorted_count) {
	if (!gpu_culler->get_state().static_sort_cache_enabled) {
		instance_sort_cache.valid = false;
		return;
	}
	if (p_max_visible_splats == 0) {
		instance_sort_cache.valid = false;
		return;
	}

	Vector3 camera_forward = -p_camera_to_world.basis.get_column(2);
	if (!camera_forward.is_zero_approx()) {
		camera_forward.normalize();
	} else {
		camera_forward = Vector3(0, 0, -1);
	}

	instance_sort_cache.camera_direction = camera_forward;
	instance_sort_cache.camera_position = p_camera_to_world.origin;
	instance_sort_cache.content_generation = p_content_generation;
	instance_sort_cache.max_visible_splats = p_max_visible_splats;
	instance_sort_cache.visible_chunk_count = p_visible_chunk_count;
	instance_sort_cache.sorted_count = p_sorted_count;
	instance_sort_cache.count_source_frame = renderer->get_sorting_state().sorted_splat_count_source_frame;
	instance_sort_cache.valid = true;
}

void GaussianSplatRenderer::set_static_sort_cache_enabled(bool p_enabled) {
	sorting_orchestrator->set_static_sort_cache_enabled(p_enabled);
}

void GaussianSplatRenderer::_invalidate_static_chunk_caches(bool p_free_rids) {
	sorting_orchestrator->invalidate_static_chunk_caches(p_free_rids);
}

bool GaussianSplatRenderer::_try_reuse_instance_sort_cache(const Transform3D &p_world_to_camera_transform,
		uint64_t p_content_generation, uint32_t p_max_visible_splats, uint32_t p_visible_chunk_count,
		uint32_t &r_sorted_count) {
	return sorting_orchestrator->try_reuse_instance_sort_cache(p_world_to_camera_transform, p_content_generation,
			p_max_visible_splats, p_visible_chunk_count, r_sorted_count);
}

void GaussianSplatRenderer::_update_instance_sort_cache(const Transform3D &p_world_to_camera_transform,
		uint64_t p_content_generation, uint32_t p_max_visible_splats, uint32_t p_visible_chunk_count,
		uint32_t p_sorted_count) {
	sorting_orchestrator->update_instance_sort_cache(p_world_to_camera_transform, p_content_generation,
			p_max_visible_splats, p_visible_chunk_count, p_sorted_count);
}
