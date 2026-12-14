#include "render_instancing_orchestrator.h"

#include "core/error/error_macros.h"
#include "core/math/math_defs.h"
#include "core/os/os.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "instance_pipeline_contract.h"
#include "render_pipeline_stages.h"
#include "../interfaces/output_compositor.h"
#include <cstdint>
#ifdef TESTS_ENABLED
#include "render_debug_state_orchestrator.h"
#endif

namespace {

static void _reset_output_cache_after_readiness_failure(OutputCompositor::OutputCacheState &r_output_cache) {
	r_output_cache.has_valid_render = false;
	r_output_cache.last_viewport_copy_success = false;
	r_output_cache.last_viewport_copy_source_size = Size2i();
	r_output_cache.last_viewport_copy_dest_size = Size2i();
	r_output_cache.last_depth_test_honored = true;
	r_output_cache.last_copy_degraded = false;
	r_output_cache.last_copy_degradation_reason = String();
	r_output_cache.last_strict_depth_contract_required = false;
	r_output_cache.render_buffers_commit_pending = false;
	r_output_cache.pending_render_buffers_size = Size2i();
}

} // namespace

RenderInstancingOrchestrator::RenderInstancingOrchestrator(const Dependencies &p_dependencies) :
		renderer(p_dependencies.renderer),
		output_compositor(p_dependencies.output_compositor),
		pipeline_stages(p_dependencies.pipeline_stages),
		prepare_render_frame_context(p_dependencies.prepare_render_frame_context),
		render_sorted_splats(p_dependencies.render_sorted_splats) {
	ERR_FAIL_NULL(renderer);
	ERR_FAIL_NULL(output_compositor);
	ERR_FAIL_NULL(pipeline_stages);
	ERR_FAIL_COND_MSG(!prepare_render_frame_context, "RenderInstancingOrchestrator requires a frame context callback.");
	ERR_FAIL_COND_MSG(!render_sorted_splats, "RenderInstancingOrchestrator requires a render callback.");
}

RenderInstancingOrchestrator::InstanceReadinessResult RenderInstancingOrchestrator::evaluate_instance_pipeline_readiness(
		bool p_backend_contract_ready, bool p_has_instance_pipeline_buffers,
		const GaussianRenderPipeline::InstancePipelineBuffers &p_buffers) {
	InstanceReadinessResult result;
	if (!p_backend_contract_ready) {
		result.failure_mode = InstanceReadinessFailureMode::INSTANCE_BACKEND_CONTRACT_UNAVAILABLE;
		return result;
	}
	if (!p_has_instance_pipeline_buffers) {
		result.failure_mode = InstanceReadinessFailureMode::INSTANCE_PIPELINE_BUFFERS_UNAVAILABLE;
		return result;
	}
	if (!GaussianSplatting::InstancePipelineContract::has_cull_buffers(p_buffers) ||
			!GaussianSplatting::InstancePipelineContract::has_sort_buffers(p_buffers) ||
			!GaussianSplatting::InstancePipelineContract::has_raster_buffers(p_buffers)) {
		result.failure_mode = InstanceReadinessFailureMode::INSTANCE_PIPELINE_BUFFERS_INVALID;
		return result;
	}

	result.ready = true;
	return result;
}

void RenderInstancingOrchestrator::_warn_instanced_readiness_failure_once(
		InstanceReadinessFailureMode p_failure_mode) const {
	switch (p_failure_mode) {
		case InstanceReadinessFailureMode::NONE:
			return;
		case InstanceReadinessFailureMode::INSTANCE_BACKEND_CONTRACT_UNAVAILABLE:
			WARN_PRINT_ONCE("[GaussianSplatRenderer] Instanced render skipped: instance backend contract unavailable.");
			return;
		case InstanceReadinessFailureMode::INSTANCE_PIPELINE_BUFFERS_UNAVAILABLE:
			WARN_PRINT_ONCE("[GaussianSplatRenderer] Instanced render skipped: instance pipeline buffers are unavailable.");
			return;
		case InstanceReadinessFailureMode::INSTANCE_PIPELINE_BUFFERS_INVALID:
			WARN_PRINT_ONCE("[GaussianSplatRenderer] Instanced render skipped: required instance pipeline buffers are invalid.");
			return;
	}
}

void RenderInstancingOrchestrator::render_instanced(RenderDataRD *p_render_data,
			const GaussianSplatManager::SharedDynamicAssetHandle &p_handle,
			const Transform3D &p_world_to_camera_transform, const Projection &p_projection, const Projection &p_render_projection,
			const LocalVector<Transform3D> &p_instance_transforms) {
	(void)p_handle;
	ERR_FAIL_NULL_MSG(renderer, "RenderInstancingOrchestrator requires a renderer.");
#ifdef TESTS_ENABLED
	renderer->get_resource_state().hlod_test_sort_count_buffer = RID();
#endif
	ERR_FAIL_NULL_MSG(pipeline_stages, "RenderInstancingOrchestrator requires pipeline stages.");
	GaussianSplatRenderer::FrameStateProvider root_state_provider(renderer);
	const GaussianSplatRenderer::IFrameStateView &root_state_view = root_state_provider;
	OutputCompositor *root_output_compositor = root_state_view.get_output_compositor();
	ERR_FAIL_COND_MSG(!root_output_compositor, "OutputCompositor not initialized");
	auto &output_cache = root_output_compositor->get_cache_state();

	bool defer_commit = p_render_data && p_render_data->render_buffers.is_valid();

	if (p_instance_transforms.is_empty()) {
		render_sorted_splats(p_render_data, p_world_to_camera_transform, p_projection, p_render_projection, defer_commit);
		return;
	}

	GaussianSplatRenderer::IFrameMutationAccess &root_state_mut = root_state_provider;
	GaussianSplatRenderer::FrameState &root_frame_state = root_state_mut.get_frame_state_mut();
	GaussianSplatRenderer::SortingState &root_sorting_state = root_state_mut.get_sorting_state_mut();
	GaussianSplatRenderer::PerformanceMetrics &metrics = root_state_mut.get_performance_state_mut().metrics;

	const bool backend_contract_ready = renderer->is_instance_contract_ready();
	const InstanceReadinessResult readiness = evaluate_instance_pipeline_readiness(
			backend_contract_ready, renderer->has_instance_pipeline_buffers(),
			renderer->get_instance_pipeline_buffers());
	if (!readiness.ready) {
		_warn_instanced_readiness_failure_once(readiness.failure_mode);
		root_frame_state.render_time_ms = 0.0f;
		root_frame_state.sort_time_ms = 0.0f;
		metrics.rendered_splat_count = 0;
		metrics.rendered_splat_count_source_frame = root_frame_state.frame_counter;
		metrics.sort_submission_time_ms = 0.0f;
		metrics.sort_wait_time_ms = 0.0f;
		metrics.sort_input_build_time_ms = 0.0f;
		metrics.async_sort_used = false;
		metrics.async_sort_waited = false;
		metrics.async_overlap_efficiency = 0.0f;
		root_frame_state.visible_splat_count.store(0, std::memory_order_release);
		root_frame_state.visible_splat_count_source_frame = root_frame_state.frame_counter;
		root_sorting_state.sorted_splat_count = 0;
		renderer->get_debug_state().last_stage_metrics = GaussianSplatRenderer::StageMetrics();
		renderer->get_debug_state().last_stage_metrics_valid = false;
		_reset_output_cache_after_readiness_failure(output_cache);
		return;
	}

	uint64_t instanced_frame_start_usec = OS::get_singleton()->get_ticks_usec();
	int64_t aggregate_count_source_frame = -1;
	bool aggregate_count_source_valid = true;
	uint64_t frames_before_instances = metrics.total_frames_rendered;
	float avg_before_instances = metrics.avg_frame_time_ms;
	float peak_before_instances = metrics.peak_frame_time_ms;

	double accumulated_render_time_ms = 0.0;
	uint64_t accumulated_rendered_splats = 0;
	uint64_t aggregated_visible_splats = 0;
	bool any_render_performed = false;
	bool any_viewport_copy = false;
	int32_t first_failed_instance_index = -1;
	int32_t first_skipped_instance_index = -1;
	Size2i last_copy_source_size;
	Size2i last_copy_dest_size;

	const int instance_count = p_instance_transforms.size();
	bool allow_deferred_commit = defer_commit && instance_count == 1;

	for (int instance_index = 0; instance_index < instance_count; instance_index++) {
		const Transform3D &instance_xform = p_instance_transforms[instance_index];

		// Combine the camera view transform with the instance transform to keep splats in world space.
		Transform3D instance_view_transform = p_world_to_camera_transform * instance_xform;

		bool instance_defer_commit = allow_deferred_commit && (instance_index == instance_count - 1);

		GaussianSplatRenderer::StageMetrics stage_metrics{};
#ifdef TESTS_ENABLED
		renderer->get_resource_state().hlod_test_sort_count_buffer = RID();
#endif
		GaussianSplatRenderer::RenderFrameContext frame_context;
		prepare_render_frame_context(p_render_data, instance_view_transform, p_projection, p_render_projection,
				instance_defer_commit, frame_context);
		frame_context.metrics = &stage_metrics;
		GaussianSplatRenderer::FrameStateProvider frame_provider(renderer, &frame_context.deps);
		const GaussianSplatRenderer::IFrameStateView &frame_state_view = frame_provider;
		GaussianSplatRenderer::IFrameMutationAccess &frame_mutation_access = frame_provider;
		frame_context.state_view = &frame_state_view;
		frame_context.mutation_access = &frame_mutation_access;
		// The nonempty resident entry executes these stages directly instead of
		// execute_frame_entry(). Admit the cut once from this actual view context,
		// before its plan/cull/sort borrow the selected contract. Keep the complete
		// bundle bound through raster/composite and restore it on every exit path.
		const bool previous_hlod_relative = renderer->get_resource_state().hlod_active;
		struct HlodContractRestore {
			GaussianSplatRenderer *owner;
			bool relative;
			GaussianSplatRenderer::RenderPassKind pass_kind;
			~HlodContractRestore() {
				owner->settle_hlod_view_sources(pass_kind); // #1313: every exit below ends the view here.
				owner->publish_hlod_bundle(relative); // Revalidates the complete current identity before restoration.
			}
		} hlod_restore{ renderer, previous_hlod_relative, frame_context.pass_kind };
		if (instance_count == 1 && instance_xform == Transform3D()) {
			renderer->prepare_hlod_frame(frame_context);
		} else if (renderer->get_resource_state().has_hlod_prepared_bundle()) {
			// This increment admits only the resident identity shim. A non-identity or repeated transform is refused
			// loudly and draws no world splat: PR-11a-1 deleted the canonical GPU-culled copy (path (c)) it drew before.
			renderer->publish_hlod_bundle(false); // The idle bundle: an empty draw list.
			if (frame_context.pass_kind == GaussianSplatRenderer::RenderPassKind::MAIN_VIEW) {
				renderer->note_hlod_view_refusal("unsupported_instance_transform_domain");
			}
			auto &hlod_state = renderer->get_resource_state();
			hlod_state.hlod_frame_active = false;
			hlod_state.hlod_cut_telemetry.valid = false;
			hlod_state.hlod_selected_nodes = hlod_state.hlod_selected_parents = hlod_state.hlod_visited_nodes = 0;
			hlod_state.hlod_selected_splats = hlod_state.hlod_cpu_cut_usec = 0;
			hlod_state.hlod_cpu_prepare_usec = 0;
			hlod_state.hlod_estimated_records = 0.0;
			hlod_state.hlod_reason = "unsupported_instance_transform_domain";
		}
		const GaussianRenderPipeline::InstancePipelineBuffers *instance_buffers = renderer->has_instance_pipeline_buffers()
				? &renderer->get_instance_pipeline_buffers()
				: nullptr;
		GaussianSplatRenderer::RenderFramePlan frame_plan = GaussianSplatRenderer::build_frame_plan(
				frame_state_view.get_scene_state(), frame_state_view.get_streaming_state(), frame_state_view.get_sorting_state_view(),
				instance_buffers, renderer->get_instance_backend_policy(), frame_state_view.get_resource_state_view(), frame_state_view.get_subsystem_state_view(), frame_state_view.get_pipeline_features(),
				true, String(), String(), GaussianSplatRenderer::RenderFallbackReason::NONE,
				GaussianSplatRenderer::RenderFallbackReason::NONE, false, false,
				&renderer->get_authoritative_route_decision());
		// Borrow invariant: `frame_plan` is a stack local; it must outlive every consumer of
		// `frame_context.deps.frame_plan`. Do not store, defer, or async-pass this pointer --
		// `RenderFrameDeps::validate()` exempts `frame_plan` (see gaussian_splat_renderer.h:387-389),
		// so a use-after-scope here will not be caught by the validator.
		frame_context.deps.frame_plan = &frame_plan;
		DEV_ASSERT(frame_context.deps.frame_plan);
		ERR_FAIL_COND(!frame_context.deps.validate());

		GaussianSplatRenderer::CullStageInput cull_input{
			frame_context.frame_id,
			frame_context.world_to_camera_transform,
			frame_context.cull_projection,
			frame_context.viewport_size,
			frame_context.metrics,
			&frame_provider
		};
		GaussianSplatRenderer::CullStageOutput cull_output;
		const GaussianSplatRenderer::StageResult cull_result =
				pipeline_stages->execute_cull_stage(cull_input, cull_output);
		GaussianSplatRenderer::SortStageOutput sort_output;
		if (cull_result.is_error || !cull_result.is_success()) {
			stage_metrics.sort = GaussianSplatRenderer::SortStageOutput();
			const String sort_reason = cull_result.reason.is_empty()
					? String("Sort skipped: cull failed")
					: vformat("Sort skipped: cull %s", cull_result.reason);
			stage_metrics.sort_result = RenderPipelineStages::make_downstream_skip_result(
					"sort", cull_result, sort_reason, cull_result.fallback_reason);
			RenderPipelineStages::stamp_stage_result_contract(stage_metrics.sort_result, "sort",
					cull_result.route_uid, cull_result.output_domain,
					GaussianSplatRenderer::IndexDomain::UNKNOWN, cull_result.output_count, 0);
		} else if (cull_output.has_visible) {
			GaussianSplatRenderer::SortStageInput sort_input{
				frame_context.frame_id,
				frame_context.world_to_camera_transform,
				cull_output.visible_count,
				frame_context.metrics,
				&frame_provider,
				cull_output.visible_domain
			};
			pipeline_stages->execute_sort_stage(sort_input, sort_output);
		} else {
			stage_metrics.sort = GaussianSplatRenderer::SortStageOutput();
			stage_metrics.sort_result = GaussianSplatRenderer::StageResult();
			stage_metrics.sort_result.status = GaussianSplatRenderer::StageResult::StageStatus::SKIPPED;
			stage_metrics.sort_result.reason = "Sort skipped: no visible splats";
			stage_metrics.sort_result.fallback_reason = GaussianSplatRenderer::RenderFallbackReason::NO_VISIBLE_SPLATS;
			RenderPipelineStages::stamp_stage_result_contract(stage_metrics.sort_result, "sort",
					cull_result.route_uid, cull_output.visible_domain,
					GaussianSplatRenderer::IndexDomain::UNKNOWN, cull_output.visible_count, 0);
		}
		frame_context.snapshot.valid = true;
		frame_context.snapshot.cull_visible_domain = cull_output.visible_domain;
		frame_context.snapshot.sorted_index_domain = sort_output.output_domain;
		if (sort_output.output_domain == GaussianSplatRenderer::IndexDomain::SPLAT_REF) {
			frame_context.snapshot.visible_splats = sort_output.sorted_count;
		} else if (sort_output.output_domain == GaussianSplatRenderer::IndexDomain::GAUSSIAN_GLOBAL) {
			frame_context.snapshot.visible_splats =
					(sort_output.sorted_count > 0 ? sort_output.sorted_count : cull_output.visible_count);
		} else if (cull_output.visible_domain == GaussianSplatRenderer::IndexDomain::CHUNK_REF) {
			frame_context.snapshot.visible_splats = sort_output.sorted_count;
		} else {
			frame_context.snapshot.visible_splats = cull_output.visible_count;
		}
		frame_context.snapshot.sorted_splats = sort_output.sorted_count;

		uint64_t before_total_frames = metrics.total_frames_rendered;
		float before_avg_time = metrics.avg_frame_time_ms;
		float before_peak_time = metrics.peak_frame_time_ms;
		uint64_t before_frame_counter = frame_state_view.get_frame_state_view().frame_counter;
		const uint32_t before_main_view_frame_counter = frame_state_view.get_frame_state_view().main_view_frame_counter;

		pipeline_stages->render_sorted_splats_with_context(frame_context);
#ifdef TESTS_ENABLED
		// Capture the actual successful resident route before HlodContractRestore
		// replaces its bound buffers. CPU sort statistics can refer to an older
		// async count sample; the test observer instead reads this GPU count RID.
		if (instance_count == 1 && instance_xform == Transform3D() && instance_buffers &&
				stage_metrics.sort.did_sort &&
				stage_metrics.sort_result.status == GaussianSplatRenderer::StageResult::StageStatus::SUCCESS &&
				stage_metrics.raster_result.status == GaussianSplatRenderer::StageResult::StageStatus::SUCCESS &&
				stage_metrics.composite_result.status == GaussianSplatRenderer::StageResult::StageStatus::SUCCESS &&
				frame_state_view.get_frame_state_view().frame_counter == frame_context.frame_id + 1 &&
				stage_metrics.sort_result.route_uid == RenderRouteUID::INSTANCE_SORT_GPU) {
			auto &test_state = renderer->get_resource_state();
			test_state.hlod_test_sort_count_buffer = instance_buffers->instance_count_buffer;
			test_state.hlod_test_sort_frame = frame_state_view.get_frame_state_view().frame_counter;
			test_state.hlod_test_sort_pass_frame = frame_context.frame_id;
			test_state.hlod_test_sort_source = renderer->get_scene_state().gaussian_data.is_valid()
					? uint64_t(renderer->get_scene_state().gaussian_data->get_instance_id()) : 0;
			test_state.hlod_test_sort_input_generation = test_state.hlod_snapshot.is_valid()
					? uint64_t(test_state.hlod_snapshot->get_instance_id()) : 0;
			test_state.hlod_test_sort_device = renderer->get_device_state().rd
					? renderer->get_device_state().rd->get_device_instance_id() : 0;
			test_state.hlod_test_sort_content_generation = instance_buffers->hlod_content_generation;
			test_state.hlod_test_sort_relative = instance_buffers->hlod_relative;
		}
#endif
		if (first_failed_instance_index < 0 && !stage_metrics.first_failure_stage.is_empty()) {
			first_failed_instance_index = instance_index;
		}
		if (first_skipped_instance_index < 0 && !stage_metrics.skip_cause_stage.is_empty()) {
			first_skipped_instance_index = instance_index;
		}

		const GaussianSplatRenderer::FrameState &render_frame_state = frame_state_view.get_frame_state_view();
		accumulated_render_time_ms += render_frame_state.render_time_ms;
		accumulated_rendered_splats += metrics.rendered_splat_count;
		const int64_t source_frame = metrics.rendered_splat_count_source_frame;
		aggregate_count_source_valid = aggregate_count_source_valid && source_frame >= 0;
		if (aggregate_count_source_frame < 0 || source_frame < aggregate_count_source_frame) {
			aggregate_count_source_frame = source_frame;
		}
		aggregated_visible_splats += render_frame_state.visible_splat_count.load(std::memory_order_acquire);
		any_render_performed = any_render_performed || output_cache.has_valid_render;
		if (output_cache.last_viewport_copy_success) {
			any_viewport_copy = true;
			last_copy_source_size = output_cache.last_viewport_copy_source_size;
			last_copy_dest_size = output_cache.last_viewport_copy_dest_size;
		}

		if (instance_count > 1 && instance_index < instance_count - 1) {
			root_frame_state.frame_counter = before_frame_counter;
			// One instanced view is one frame for frame identity too (#1519).
			root_frame_state.main_view_frame_counter = before_main_view_frame_counter;
			metrics.total_frames_rendered = before_total_frames;
			metrics.avg_frame_time_ms = before_avg_time;
			metrics.peak_frame_time_ms = before_peak_time;
		}
	}

	root_frame_state.render_time_ms = accumulated_render_time_ms;
	metrics.rendered_splat_count = accumulated_rendered_splats;
	metrics.rendered_splat_count_source_frame = aggregate_count_source_valid ? aggregate_count_source_frame : -1;
	root_frame_state.visible_splat_count_source_frame = metrics.rendered_splat_count_source_frame;
	root_frame_state.visible_splat_count.store(
			static_cast<uint32_t>(MIN<uint64_t>(aggregated_visible_splats, UINT32_MAX)),
			std::memory_order_release);
	output_cache.has_valid_render = any_render_performed;
	if (renderer->get_debug_state().last_stage_metrics_valid) {
		renderer->get_debug_state().last_stage_metrics.first_failure_instance_index = first_failed_instance_index;
		renderer->get_debug_state().last_stage_metrics.first_skipped_instance_index = first_skipped_instance_index;
	}

	if (any_viewport_copy) {
		output_cache.last_viewport_copy_success = true;
		output_cache.last_viewport_copy_source_size = last_copy_source_size;
		output_cache.last_viewport_copy_dest_size = last_copy_dest_size;
	} else {
		output_cache.last_viewport_copy_success = false;
		output_cache.last_viewport_copy_source_size = Size2i();
		output_cache.last_viewport_copy_dest_size = Size2i();
	}

	uint64_t instanced_frame_end_usec = OS::get_singleton()->get_ticks_usec();
	float aggregated_frame_time_ms = (instanced_frame_end_usec - instanced_frame_start_usec) / 1000.0f;
	uint64_t frames_after_instances = metrics.total_frames_rendered;
	if (frames_after_instances == frames_before_instances + 1) {
		float alpha = 0.05f;
		if (frames_before_instances == 0) {
			metrics.avg_frame_time_ms = aggregated_frame_time_ms;
		} else {
			metrics.avg_frame_time_ms =
					avg_before_instances * (1.0f - alpha) + aggregated_frame_time_ms * alpha;
		}
		metrics.peak_frame_time_ms =
				MAX(peak_before_instances, aggregated_frame_time_ms);
	}
}

void GaussianSplatRenderer::render_instanced(RenderDataRD *p_render_data,
		const GaussianSplatManager::SharedDynamicAssetHandle &p_handle,
		const Transform3D &p_world_to_camera_transform, const Projection &p_projection, const Projection &p_render_projection,
		const LocalVector<Transform3D> &p_instance_transforms) {
	instancing_orchestrator->render_instanced(p_render_data, p_handle, p_world_to_camera_transform,
			p_projection, p_render_projection, p_instance_transforms);
}
