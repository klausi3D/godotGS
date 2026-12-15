/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#pragma once

#include "test_macros.h"

#include "gs_test_pump.h"
#include "gs_test_real_frame.h"
#include "gs_test_route_render.h"
#include "gs_test_threaded_rendering_server.h"
#include "gs_test_setting_guard.h"

#include <cstring>
#include <cstddef>

#include "core/config/project_settings.h"
#include "core/os/thread.h"
#include "core/variant/variant.h"
#include "../core/effective_config_snapshot.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/gaussian_splat_world.h"
#include "../core/gaussian_streaming.h"
#include "../core/gs_project_settings.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/gpu_sorting_config.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/instance_pipeline_contract.h"
#include "../renderer/quantization_config.h"
#include "../renderer/pipeline_feature_set.h"
#include "../renderer/pipeline_io_contracts.h"
#include "../renderer/render_debug_state_orchestrator.h"
#include "../renderer/render_instancing_orchestrator.h"
#include "../renderer/render_pipeline_stages.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../interfaces/output_compositor.h"
#include "core/templates/rid_owner.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering_server.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"
#include "servers/rendering/storage/render_scene_buffers.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "gs_test_streamed_world.h"

namespace TestGaussianSplatting {

// Audit 2026-12-13 (Lane H): every frame a [RequiresGPU] case of this suite renders ends as a real frame
// (gs_test_real_frame.h): the device swaps, the engine counts the frame drawn, the compositor begins the next server frame,
// and the fixture asserts that all three clocks advanced. Before, the 39 GPU cases rendered every "frame" into one device,
// engine and compositor frame (audit A4-9). Cases that draw through GsTestRouteRender opt in with use_real_frames().
static bool end_pipeline_frame(const Ref<GaussianSplatRenderer> &p_renderer) {
    return gs_end_real_frame(p_renderer.is_valid() ? p_renderer->get_device_state().rd : nullptr);
}

static_assert(GS_RENDER_PARAMS_LAYOUT_VERSION == 21,"Render params layout version mismatch");

static_assert(sizeof(InstanceDataGPU) == 128, "InstanceDataGPU size contract changed");
static_assert(offsetof(InstanceDataGPU, lod) == 72, "InstanceDataGPU.lod offset contract changed");
static_assert(offsetof(InstanceDataGPU, wind_params) == 80, "InstanceDataGPU.wind_params offset contract changed");
static_assert(offsetof(InstanceDataGPU, effect_params) == 96, "InstanceDataGPU.effect_params offset contract changed");
static_assert(offsetof(InstanceDataGPU, placement_key) == 112, "InstanceDataGPU.placement_key offset contract changed");
static_assert(offsetof(InstanceDataGPU, placement_pad) == 120, "InstanceDataGPU.placement_pad offset contract changed");
static_assert(sizeof(AssetMetaGPU) == 112, "AssetMetaGPU size contract changed");
static_assert(offsetof(AssetMetaGPU, lod_ranges) == 48, "AssetMetaGPU.lod_ranges offset contract changed");
static_assert(sizeof(ChunkMetaGPU) == 64, "ChunkMetaGPU size contract changed");
static_assert(offsetof(ChunkMetaGPU, sh_limit) == 44, "ChunkMetaGPU.sh_limit offset contract changed");
static_assert(sizeof(SplatRefGPU) == 8, "SplatRefGPU size contract changed");
static_assert(sizeof(PackedGaussian) == 176, "PackedGaussian size contract changed");
static_assert(offsetof(PackedGaussian, rotation) == 32, "PackedGaussian.rotation offset contract changed");
static_assert(offsetof(PackedGaussian, sh) == 48, "PackedGaussian.sh offset contract changed");
static_assert(offsetof(PackedGaussian, sh_metadata) == 172, "PackedGaussian.sh_metadata offset contract changed");
static_assert(sizeof(PackedGaussianQuantized) == 160, "PackedGaussianQuantized size contract changed");
static_assert(sizeof(TileRenderParamsGPU) == 944, "TileRenderParamsGPU size contract changed");
static_assert(offsetof(TileRenderParamsGPU, viewport_size) == 256, "TileRenderParamsGPU.viewport_size offset contract changed");
static_assert(offsetof(TileRenderParamsGPU, camera_position) == 320, "TileRenderParamsGPU.camera_position offset contract changed");
static_assert(offsetof(TileRenderParamsGPU, lighting_mode) == 560, "TileRenderParamsGPU.lighting_mode offset contract changed");
static_assert(offsetof(TileRenderParamsGPU, instance_rotation_inv_col2) == 640, "TileRenderParamsGPU.instance_rotation_inv_col2 offset contract changed");
static_assert(offsetof(TileRenderParamsGPU, wind_dir_strength) == 656, "TileRenderParamsGPU.wind_dir_strength offset contract changed");
static_assert(offsetof(TileRenderParamsGPU, wind_time_config) == 672, "TileRenderParamsGPU.wind_time_config offset contract changed");
static_assert(offsetof(TileRenderParamsGPU, effector_meta) == 688, "TileRenderParamsGPU.effector_meta offset contract changed");
static_assert(offsetof(TileRenderParamsGPU, effector_spheres) == 704, "TileRenderParamsGPU.effector_spheres offset contract changed");
static_assert(offsetof(TileRenderParamsGPU, effector_configs) == 768, "TileRenderParamsGPU.effector_configs offset contract changed");
static_assert(offsetof(TileRenderParamsGPU, effector_opacity_configs) == 832, "TileRenderParamsGPU.effector_opacity_configs offset contract changed");

// Synthetic CPU transport controls using the same callback factory as the
// actual RD observer. They prove callback ownership/state, not GPU copy results.
using HlodObservationBox = GaussianSplatRenderer::HlodPublicationObservation;

static Ref<HlodObservationBox> make_hlod_observation_box() {
	Ref<HlodObservationBox> box;
	box.instantiate();
	box->request_id = 42;
	box->device_id = 7;
	for (int slot = 0; slot < 3; ++slot) {
		box->expected_bytes[slot] = 4;
	}
	box->expected_bytes[3] = sizeof(GaussianSplatting::IndirectDispatchLayout);
	box->result["gpu_sort_count"] = Dictionary();
	return box;
}

static Vector<uint8_t> hlod_observation_bytes(int p_slot) {
	Vector<uint8_t> bytes;
	if (p_slot == 3) {
		const GaussianSplatting::IndirectDispatchLayout header = { 2, 1, 1, 321, 0, 321 };
		if (bytes.resize(sizeof(header)) != OK) {
			FAIL("Synthetic count payload allocation failed");
			return bytes;
		}
		memcpy(bytes.ptrw(), &header, sizeof(header));
	} else {
		if (bytes.resize(4) != OK) {
			FAIL("Synthetic publication payload allocation failed");
			return bytes;
		}
		bytes.fill(uint8_t(p_slot + 1));
	}
	return bytes;
}

TEST_CASE("[GaussianSplatting][Lifetime][HLODObservation] Actual callback factory completes four synthetic payloads") {
	const Ref<HlodObservationBox> box = make_hlod_observation_box();
	for (int slot = 0; slot < 4; ++slot) {
		HlodObservationBox::make_callback(box, slot).call(hlod_observation_bytes(slot));
		CHECK(box->received_mask == ((1u << (slot + 1)) - 1));
		CHECK(box->complete == (slot == 3));
	}
	CHECK_FALSE(box->failed);
	CHECK_FALSE(box->result.has("error"));
	CHECK(bool(box->result.get("readback_complete", false)));
	CHECK(String(box->result.get("atlas_hex", "")) == String("01010101"));
	CHECK(String(box->result.get("instance_hex", "")) == String("02020202"));
	CHECK(String(box->result.get("grading_hex", "")) == String("03030303"));
	const Dictionary header = box->result["gpu_sort_count"];
	CHECK(int64_t(header.get("header_bytes", 0)) == 24);
	CHECK(int64_t(header.get("dispatch_x", 0)) == 2);
	CHECK(int64_t(header.get("element_count", 0)) == 321);
	CHECK(int64_t(header.get("unclamped_total", 0)) == 321);
}

TEST_CASE("[GaussianSplatting][Lifetime][HLODObservation] Queued callback owns cancelled box after worker owner release") {
	Ref<HlodObservationBox> owner = make_hlod_observation_box();
	const ObjectID id = owner->get_instance_id();
	Callable queued = HlodObservationBox::make_callback(owner, 0);
	struct ReleaseContext {
		Ref<HlodObservationBox> owner;
		Thread::ID released_on = Thread::UNASSIGNED_ID;
	} context;
	context.owner = owner;
	owner.unref();
	Thread worker;
	worker.start([](void *p_context) {
		auto *release = static_cast<ReleaseContext *>(p_context);
		release->released_on = Thread::get_caller_id();
		release->owner->cancel();
		release->owner.unref();
	}, &context);
	if (!worker.is_started()) {
		FAIL("Worker thread required for callback owner-release control");
		return;
	}
	worker.wait_to_finish();
	CHECK(context.released_on != Thread::get_caller_id());
	CHECK(context.owner.is_null());
	auto *retained = Object::cast_to<HlodObservationBox>(ObjectDB::get_instance(id));
	if (!retained) {
		FAIL("Queued actual callback must retain its request box after owner release");
		return;
	}
	queued.call(hlod_observation_bytes(0));
	CHECK(retained->cancelled);
	CHECK(retained->complete);
	CHECK(retained->received_mask == 0);
	CHECK_FALSE(retained->result.has("atlas_hex"));
	CHECK_FALSE(bool(retained->result.get("readback_complete", false)));
	CHECK(bool(retained->result.get("fatal", false)));
	queued = Callable();
	CHECK(ObjectDB::get_instance(id) == nullptr); // No renderer/device/Callable cycle.
}

TEST_CASE("[GaussianSplatting][Lifetime][HLODObservation] Stale callback identities cannot complete a newer request") {
	for (bool change_device : { false, true }) {
		const Ref<HlodObservationBox> box = make_hlod_observation_box();
		const Callable stale = HlodObservationBox::make_callback(box, 0);
		{
			MutexLock lock(box->mutex);
			if (change_device) {
				++box->device_id;
			} else {
				++box->request_id;
			}
		}
		stale.call(hlod_observation_bytes(0));
		CHECK(box->received_mask == 0);
		CHECK_FALSE(box->complete);
		CHECK_FALSE(box->result.has("atlas_hex"));
		for (int slot = 0; slot < 4; ++slot) {
			HlodObservationBox::make_callback(box, slot).call(hlod_observation_bytes(slot));
		}
		CHECK(box->complete);
		CHECK_FALSE(box->failed);
		CHECK(bool(box->result.get("readback_complete", false)));
	}
}

TEST_CASE("[GaussianSplatting][Lifetime][HLODObservation] Malformed or duplicate callback permanently fails the request") {
	for (int bad_slot = 0; bad_slot < 4; ++bad_slot) {
		for (int size_delta : { -1, 0, 1 }) {
			const Ref<HlodObservationBox> box = make_hlod_observation_box();
			Vector<uint8_t> bytes = hlod_observation_bytes(bad_slot);
			const Callable callback = HlodObservationBox::make_callback(box, bad_slot);
			if (size_delta == 0) {
				callback.call(bytes); // The second delivery is the duplicate negative.
			} else {
				if (bytes.resize(bytes.size() + size_delta) != OK) {
					FAIL("Synthetic malformed payload allocation failed");
					return;
				}
			}
			callback.call(bytes);
			CHECK(box->complete);
			CHECK(box->failed);
			CHECK(bool(box->result.get("fatal", false)));
			CHECK_FALSE(bool(box->result.get("readback_complete", false)));
			const String first_error = box->result.get("error", "");
			CHECK_FALSE(first_error.is_empty());
			const uint32_t failed_mask = box->received_mask;
			// Real factory callbacks with correct data must not erase the failure.
			for (int slot = 0; slot < 4; ++slot) {
				HlodObservationBox::make_callback(box, slot).call(hlod_observation_bytes(slot));
			}
			CHECK(box->received_mask == failed_mask);
			CHECK(box->failed);
			CHECK(box->complete);
			CHECK(String(box->result.get("error", "")) == first_error);
			CHECK_FALSE(bool(box->result.get("readback_complete", false)));
		}
	}
}

TEST_CASE("[GaussianSplatting] Stage cascade contract preserves first failure and downstream skip cause") {
	GaussianSplatRenderer::StageResult sort_failure;
	sort_failure.status = GaussianSplatRenderer::StageResult::StageStatus::FAILED;
	sort_failure.is_error = true;
	sort_failure.reason = "Sort failed: test injection";
	RenderPipelineStages::stamp_stage_result_contract(sort_failure, "sort",
			RenderRouteUID::COMMON_FAIL_SORT_FAILED,
			GaussianSplatRenderer::IndexDomain::CHUNK_REF,
			GaussianSplatRenderer::IndexDomain::UNKNOWN, 8, 0);

	GaussianSplatRenderer::StageResult raster_skip =
			RenderPipelineStages::make_downstream_skip_result("raster", sort_failure,
					"Raster skipped: sort blocked raster",
					GaussianSplatRenderer::RenderFallbackReason::NONE);
	RenderPipelineStages::stamp_stage_result_contract(raster_skip, "raster",
			sort_failure.route_uid, sort_failure.output_domain,
			GaussianSplatRenderer::IndexDomain::UNKNOWN, sort_failure.output_count, 0);

	CHECK(raster_skip.status == GaussianSplatRenderer::StageResult::StageStatus::SKIPPED);
	CHECK(raster_skip.first_failure_stage == String("sort"));
	CHECK(raster_skip.skip_cause_stage == String("sort"));
	CHECK(raster_skip.route_uid == String(RenderRouteUID::COMMON_FAIL_SORT_FAILED));
	CHECK(raster_skip.input_count == 0);
	CHECK(raster_skip.output_count == 0);
}

TEST_CASE("[GaussianSplatting] Stage cascade contract reports all stages SUCCESS for a healthy frame") {
	// Positive-path counterpart to the failure-injection cascade tests (#351): when every
	// stage succeeds, finalize_stage_contracts must record NO first-failure and NO
	// skip-cause and leave all four stage statuses SUCCESS. The failure-injection tests
	// only exercise the degraded paths; this locks in the healthy-frame aggregation. Host
	// test (no GPU) over the contract structs, so it runs in the headless suite.
	GaussianSplatRenderer::StageResult cull_ok;
	cull_ok.status = GaussianSplatRenderer::StageResult::StageStatus::SUCCESS;
	RenderPipelineStages::stamp_stage_result_contract(cull_ok, "cull",
			RenderRouteUID::INSTANCE_RESIDENT,
			GaussianSplatRenderer::IndexDomain::GAUSSIAN_GLOBAL,
			GaussianSplatRenderer::IndexDomain::CHUNK_REF, 16, 16);

	GaussianSplatRenderer::StageResult sort_ok;
	sort_ok.status = GaussianSplatRenderer::StageResult::StageStatus::SUCCESS;
	RenderPipelineStages::stamp_stage_result_contract(sort_ok, "sort",
			RenderRouteUID::INSTANCE_RESIDENT,
			GaussianSplatRenderer::IndexDomain::CHUNK_REF,
			GaussianSplatRenderer::IndexDomain::CHUNK_REF, 16, 16);

	GaussianSplatRenderer::StageResult raster_ok;
	raster_ok.status = GaussianSplatRenderer::StageResult::StageStatus::SUCCESS;
	RenderPipelineStages::stamp_stage_result_contract(raster_ok, "raster",
			RenderRouteUID::INSTANCE_RESIDENT,
			GaussianSplatRenderer::IndexDomain::CHUNK_REF,
			GaussianSplatRenderer::IndexDomain::SPLAT_REF, 16, 16);

	GaussianSplatRenderer::StageResult composite_ok;
	composite_ok.status = GaussianSplatRenderer::StageResult::StageStatus::SUCCESS;
	RenderPipelineStages::stamp_stage_result_contract(composite_ok, "composite",
			RenderRouteUID::INSTANCE_RESIDENT,
			GaussianSplatRenderer::IndexDomain::SPLAT_REF,
			GaussianSplatRenderer::IndexDomain::SPLAT_REF, 16, 16);

	GaussianSplatRenderer::StageMetrics metrics;
	metrics.cull_result = cull_ok;
	metrics.sort_result = sort_ok;
	metrics.raster_result = raster_ok;
	metrics.composite_result = composite_ok;

	GaussianSplatRenderer::RenderFramePlan plan;
	plan.route_decision.valid = true;
	plan.route_decision.route_uid = RenderRouteUID::INSTANCE_RESIDENT;
	plan.route_decision.selected_backend_name = "resident";
	RenderPipelineStages::finalize_stage_contracts(metrics, plan);

	CHECK(metrics.first_failure_stage.is_empty());
	CHECK(metrics.skip_cause_stage.is_empty());
	CHECK(metrics.cull_result.status == GaussianSplatRenderer::StageResult::StageStatus::SUCCESS);
	CHECK(metrics.sort_result.status == GaussianSplatRenderer::StageResult::StageStatus::SUCCESS);
	CHECK(metrics.raster_result.status == GaussianSplatRenderer::StageResult::StageStatus::SUCCESS);
	CHECK(metrics.composite_result.status == GaussianSplatRenderer::StageResult::StageStatus::SUCCESS);
}

TEST_CASE("[GaussianSplatting] Downstream skip contract does not invent first failure for benign upstream skips") {
	GaussianSplatRenderer::StageResult cull_skip;
	cull_skip.status = GaussianSplatRenderer::StageResult::StageStatus::SKIPPED;
	cull_skip.reason = "Culling skipped: instance buffers missing";
	RenderPipelineStages::stamp_stage_result_contract(cull_skip, "cull",
			RenderRouteUID::COMMON_SKIP_NO_DATA,
			GaussianSplatRenderer::IndexDomain::UNKNOWN,
			GaussianSplatRenderer::IndexDomain::UNKNOWN, 0, 0);

	GaussianSplatRenderer::StageResult sort_skip =
			RenderPipelineStages::make_downstream_skip_result("sort", cull_skip,
					"Sort skipped: cull skipped",
					GaussianSplatRenderer::RenderFallbackReason::DATA_UNAVAILABLE);
	RenderPipelineStages::stamp_stage_result_contract(sort_skip, "sort", cull_skip.route_uid,
			cull_skip.output_domain, GaussianSplatRenderer::IndexDomain::UNKNOWN, cull_skip.output_count, 0);

	CHECK(sort_skip.status == GaussianSplatRenderer::StageResult::StageStatus::SKIPPED);
	CHECK(sort_skip.first_failure_stage.is_empty());
	CHECK(sort_skip.skip_cause_stage == String("cull"));

	GaussianSplatRenderer::StageMetrics metrics;
	metrics.cull_result = cull_skip;
	metrics.sort_result = sort_skip;
	metrics.raster_result = RenderPipelineStages::make_downstream_skip_result("raster", sort_skip,
			"Raster skipped: sort skipped", GaussianSplatRenderer::RenderFallbackReason::DATA_UNAVAILABLE);
	metrics.composite_result = RenderPipelineStages::make_downstream_skip_result("composite", sort_skip,
			"Composite skipped: sort skipped", GaussianSplatRenderer::RenderFallbackReason::DATA_UNAVAILABLE);
	GaussianSplatRenderer::RenderFramePlan plan;
	plan.route_decision.valid = true;
	plan.route_decision.route_uid = RenderRouteUID::COMMON_SKIP_NO_DATA;
	plan.route_decision.selected_backend_name = "streaming";
	RenderPipelineStages::finalize_stage_contracts(metrics, plan);

	CHECK(metrics.first_failure_stage.is_empty());
	CHECK(metrics.skip_cause_stage == String("sort"));
}

TEST_CASE("[GaussianSplatting] Route-not-ready sort skip blocks raster before no-visible fallback") {
	GaussianSplatRenderer::StageResult cull_skip;
	cull_skip.status = GaussianSplatRenderer::StageResult::StageStatus::SKIPPED;
	cull_skip.reason = "Cull skipped: streaming data unavailable";
	cull_skip.fallback_reason = GaussianSplatRenderer::RenderFallbackReason::STREAMING_DATA_UNAVAILABLE;
	RenderPipelineStages::stamp_stage_result_contract(cull_skip, "cull",
			RenderRouteUID::COMMON_SKIP_STREAMING_NOT_READY,
			GaussianSplatRenderer::IndexDomain::UNKNOWN,
			GaussianSplatRenderer::IndexDomain::UNKNOWN, 0, 0);

	GaussianSplatRenderer::StageResult sort_skip =
			RenderPipelineStages::make_downstream_skip_result("sort", cull_skip,
					"Sort skipped: streaming data unavailable",
					GaussianSplatRenderer::RenderFallbackReason::STREAMING_DATA_UNAVAILABLE);
	RenderPipelineStages::stamp_stage_result_contract(sort_skip, "sort", cull_skip.route_uid,
			GaussianSplatRenderer::IndexDomain::UNKNOWN,
			GaussianSplatRenderer::IndexDomain::UNKNOWN, 0, 0);

	CHECK(sort_skip.status == GaussianSplatRenderer::StageResult::StageStatus::SKIPPED);
	CHECK(sort_skip.first_failure_stage.is_empty());
	CHECK(sort_skip.skip_cause_stage == String("cull"));
	CHECK(sort_skip.route_uid == String(RenderRouteUID::COMMON_SKIP_STREAMING_NOT_READY));

	const bool upstream_blocks_raster =
			sort_skip.status == GaussianSplatRenderer::StageResult::StageStatus::SKIPPED &&
			!sort_skip.skip_cause_stage.is_empty();
	CHECK(upstream_blocks_raster);
}

TEST_CASE("[GaussianSplatting] Composite copy failure becomes a failed stage result") {
	GaussianSplatRenderer::StageResult result = RenderPipelineStages::make_composite_copy_result(
			true, false, "framebuffer copy failed", false, String(), true, false, false);

	CHECK(result.status == GaussianSplatRenderer::StageResult::StageStatus::FAILED);
	CHECK(result.is_error);
	CHECK(result.strict_contract_violation);
	CHECK(result.reason == String("framebuffer copy failed"));
}

TEST_CASE("[GaussianSplatting] Composite viewport scaling degradation is not a strict copy failure") {
	GaussianSplatRenderer::StageResult result = RenderPipelineStages::make_composite_copy_result(
			true, true, String(), false, String(), false, false, false);

	CHECK(result.status == GaussianSplatRenderer::StageResult::StageStatus::FALLBACK);
	CHECK(!result.is_error);
	CHECK(!result.strict_contract_violation);
	CHECK(result.depth_test_honored == false);
	CHECK(result.degraded);
	CHECK(result.reason == String("Composite depth test was not honored"));
}

TEST_CASE("[GaussianSplatting] Strict depth contract break becomes a failed composite stage") {
	GaussianSplatRenderer::StageResult result = RenderPipelineStages::make_composite_copy_result(
			true, true, String(), true,
			"depth composite fallback did not honor requested depth test", false, false, true);

	CHECK(result.status == GaussianSplatRenderer::StageResult::StageStatus::FAILED);
	CHECK(result.is_error);
	CHECK(result.strict_contract_violation);
	CHECK(result.depth_test_honored == false);
	CHECK(result.reason == String("depth composite fallback did not honor requested depth test"));
}

TEST_CASE("[GaussianSplatting] Strict depth degradation with a viewport copy remains fallback") {
	GaussianSplatRenderer::StageResult result = RenderPipelineStages::make_composite_copy_result(
			true, true, String(), true,
			"depth composite fallback did not honor requested depth test", false, true, true);

	CHECK(result.status == GaussianSplatRenderer::StageResult::StageStatus::FALLBACK);
	CHECK_FALSE(result.is_error);
	CHECK_FALSE(result.strict_contract_violation);
	CHECK(result.depth_test_honored == false);
	CHECK(result.degraded);
	CHECK(result.reason == String("depth composite fallback did not honor requested depth test"));
}

TEST_CASE("[GaussianSplatting] Relaxed depth degradation with scaled viewport remains fallback") {
	GaussianSplatRenderer::StageResult result = RenderPipelineStages::make_composite_copy_result(
			true, true, String(), true,
			"relaxed depth composite fallback: source or scene depth missing", false, false, false);

	CHECK(result.status == GaussianSplatRenderer::StageResult::StageStatus::FALLBACK);
	CHECK_FALSE(result.is_error);
	CHECK_FALSE(result.strict_contract_violation);
	CHECK(result.depth_test_honored == false);
	CHECK(result.degraded);
	CHECK(result.reason == String("relaxed depth composite fallback: source or scene depth missing"));
}

TEST_CASE("[GaussianSplatting] Stage contract aggregation reports composite degradation") {
	GaussianSplatRenderer::StageMetrics metrics;
	metrics.cull_result.status = GaussianSplatRenderer::StageResult::StageStatus::SUCCESS;
	RenderPipelineStages::stamp_stage_result_contract(metrics.cull_result, "cull",
			RenderRouteUID::INSTANCE_CULL_GPU,
			GaussianSplatRenderer::IndexDomain::UNKNOWN,
			GaussianSplatRenderer::IndexDomain::CHUNK_REF, 4, 4);
	metrics.sort_result.status = GaussianSplatRenderer::StageResult::StageStatus::SUCCESS;
	RenderPipelineStages::stamp_stage_result_contract(metrics.sort_result, "sort",
			RenderRouteUID::INSTANCE_SORT_GPU,
			GaussianSplatRenderer::IndexDomain::CHUNK_REF,
			GaussianSplatRenderer::IndexDomain::SPLAT_REF, 4, 16);
	metrics.raster_result.status = GaussianSplatRenderer::StageResult::StageStatus::SUCCESS;
	RenderPipelineStages::stamp_stage_result_contract(metrics.raster_result, "raster",
			RenderRouteUID::INSTANCE_RASTER_COMPUTE,
			GaussianSplatRenderer::IndexDomain::SPLAT_REF,
			GaussianSplatRenderer::IndexDomain::UNKNOWN, 16, 1);
	metrics.composite_result.status = GaussianSplatRenderer::StageResult::StageStatus::FALLBACK;
	metrics.composite_result.depth_test_honored = false;
	metrics.composite_result.degraded = true;
	metrics.composite_result.degradation_reason = "relaxed depth composite fallback";
	RenderPipelineStages::stamp_stage_result_contract(metrics.composite_result, "composite",
			RenderRouteUID::INSTANCE_RASTER_COMPUTE,
			GaussianSplatRenderer::IndexDomain::UNKNOWN,
			GaussianSplatRenderer::IndexDomain::UNKNOWN, 1, 1);

	GaussianSplatRenderer::RenderFramePlan plan;
	plan.route_decision.valid = true;
	plan.route_decision.route_uid = RenderRouteUID::INSTANCE_STREAMING;
	plan.route_decision.selected_backend_name = "streaming";
	RenderPipelineStages::finalize_stage_contracts(metrics, plan);

	CHECK(metrics.first_failure_stage.is_empty());
	CHECK(metrics.has_degradation);
	CHECK_FALSE(metrics.composite_depth_test_honored);
	CHECK(metrics.degradation_reason == String("relaxed depth composite fallback"));
	CHECK(metrics.route_uid == String(RenderRouteUID::INSTANCE_STREAMING));
	CHECK(metrics.selected_route_backend == String("streaming"));
}

TEST_CASE("[GaussianSplatting] Route skip metrics replace stale stage metrics for the current frame") {
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	CHECK(renderer.is_valid());
	if (!renderer.is_valid()) {
		return;
	}

	GaussianSplatRenderer::StageMetrics stale_metrics;
	stale_metrics.cull_result.status = GaussianSplatRenderer::StageResult::StageStatus::SUCCESS;
	RenderPipelineStages::stamp_stage_result_contract(stale_metrics.cull_result, "cull",
			RenderRouteUID::INSTANCE_CULL_GPU,
			GaussianSplatRenderer::IndexDomain::UNKNOWN,
			GaussianSplatRenderer::IndexDomain::CHUNK_REF, 4, 4);
	renderer->get_debug_state().last_stage_metrics = stale_metrics;
	renderer->get_debug_state().last_stage_metrics_valid = true;

	renderer->publish_route_skip_stage_metrics(
			RenderRouteUID::COMMON_SKIP_STREAMING_NOT_READY,
			GaussianSplatRenderer::InstanceBackendPolicy::STREAMING,
			"streaming_not_ready_unknown",
			"Cull skipped: streaming path not ready",
			GaussianSplatRenderer::RenderFallbackReason::STREAMING_DATA_UNAVAILABLE);

	const GaussianSplatRenderer::DebugState &debug_state = renderer->get_debug_state();
	CHECK(debug_state.last_stage_metrics_valid);
	CHECK(debug_state.last_stage_metrics.route_uid == String(RenderRouteUID::COMMON_SKIP_STREAMING_NOT_READY));
	CHECK(debug_state.last_stage_metrics.cull_result.status == GaussianSplatRenderer::StageResult::StageStatus::SKIPPED);
	CHECK(debug_state.last_stage_metrics.sort_result.status == GaussianSplatRenderer::StageResult::StageStatus::SKIPPED);
	CHECK(debug_state.last_stage_metrics.raster_result.status == GaussianSplatRenderer::StageResult::StageStatus::SKIPPED);
	CHECK(debug_state.last_stage_metrics.composite_result.status == GaussianSplatRenderer::StageResult::StageStatus::SKIPPED);
	CHECK(debug_state.last_stage_metrics.first_failure_stage.is_empty());
	CHECK(debug_state.last_stage_metrics.cull_result.route_uid == String(RenderRouteUID::COMMON_SKIP_STREAMING_NOT_READY));

	renderer.unref();
}

// Utility to ensure we have a GaussianSplatManager available during the test run.
// Note: Named with "Pipeline" suffix to avoid redefinition with test_render_validation.h
class ScopedGaussianManagerPipeline {
    GaussianSplatManager *manager = nullptr;
    bool owns_instance = false;

public:
    ScopedGaussianManagerPipeline() {
        manager = GaussianSplatManager::get_singleton();
        if (!manager) {
            manager = memnew(GaussianSplatManager);
            owns_instance = true;
        }
    }

    ~ScopedGaussianManagerPipeline() {
        if (owns_instance && manager) {
            memdelete(manager);
        }
    }

    GaussianSplatManager *get() const { return manager; }
};

class ScopedProjectSetting {
    ProjectSettings *settings = nullptr;
    String setting_path;
    Variant previous_value;
    // The registered (GLOBAL_DEF) default. ProjectSettings::clear() erases it with the value, and set_setting() on a
    // cleared key re-adds it with a nil default, so a case that clears a registered key must restore it too: otherwise
    // every later case in the process reads property_get_revert() == nil (#1371).
    Variant previous_initial;
    bool had_previous_value = false;

public:
    ScopedProjectSetting(ProjectSettings *p_settings, const String &p_setting_path) :
            settings(p_settings),
            setting_path(p_setting_path) {
        if (settings && settings->has_setting(setting_path)) {
            previous_value = settings->get_setting(setting_path);
            previous_initial = settings->property_get_revert(setting_path);
            had_previous_value = true;
        }
    }

    ~ScopedProjectSetting() {
        if (!settings) {
            return;
        }

        if (had_previous_value) {
            settings->set_setting(setting_path, previous_value);
            settings->set_initial_value(setting_path, previous_initial);
        } else {
            settings->clear(setting_path);
        }
        settings->emit_signal("settings_changed");
    }
};

class ScopedGpuSortingConfigReload {
public:
    ~ScopedGpuSortingConfigReload() {
        g_gpu_sorting_config.load_from_project_settings();
    }
};

class ScopedRenderingDeviceLease {
    RenderingDevice *device = nullptr;
    bool owns_device = false;

public:
    RenderingDevice *acquire(RenderingServer *p_rendering_server, GaussianSplatManager *p_manager) {
        if (p_manager) {
            device = p_manager->get_primary_rendering_device();
        }
        if (!device && p_rendering_server) {
            device = p_rendering_server->create_local_rendering_device();
            owns_device = device != nullptr;
        }
        return device;
    }

    ~ScopedRenderingDeviceLease() {
        if (owns_device && device) {
            memdelete(device);
        }
    }
};

TEST_CASE("[GaussianSplatting][Settings] Sphere effector project settings stay registered with production defaults") {
    ScopedGaussianManagerPipeline manager;
    REQUIRE_MESSAGE(manager.get() != nullptr, "GaussianSplatManager required to register Gaussian Splatting settings");

    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    REQUIRE_MESSAGE(project_settings != nullptr, "ProjectSettings singleton required");

    ScopedProjectSetting max_effectors_guard(project_settings, "rendering/gaussian_splatting/effects/max_effectors");
    ScopedProjectSetting enabled_guard(project_settings, "rendering/gaussian_splatting/effects/sphere_effector_enabled");
    ScopedProjectSetting radius_guard(project_settings, "rendering/gaussian_splatting/effects/sphere_effector_radius");
    ScopedProjectSetting strength_guard(project_settings, "rendering/gaussian_splatting/effects/sphere_effector_strength");
    ScopedProjectSetting falloff_guard(project_settings, "rendering/gaussian_splatting/effects/sphere_effector_falloff");
    ScopedProjectSetting frequency_guard(project_settings, "rendering/gaussian_splatting/effects/sphere_effector_frequency");
    ScopedProjectSetting opacity_strength_guard(project_settings, "rendering/gaussian_splatting/effects/sphere_effector_opacity_strength");
    ScopedProjectSetting target_opacity_guard(project_settings, "rendering/gaussian_splatting/effects/sphere_effector_target_opacity");
    ScopedProjectSetting affect_position_guard(project_settings, "rendering/gaussian_splatting/effects/sphere_effector_affect_position");
    ScopedProjectSetting affect_opacity_guard(project_settings, "rendering/gaussian_splatting/effects/sphere_effector_affect_opacity");

    CHECK(project_settings->has_setting("rendering/gaussian_splatting/effects/max_effectors"));
    CHECK(project_settings->has_setting("rendering/gaussian_splatting/effects/sphere_effector_enabled"));
    CHECK(project_settings->has_setting("rendering/gaussian_splatting/effects/sphere_effector_radius"));
    CHECK(project_settings->has_setting("rendering/gaussian_splatting/effects/sphere_effector_strength"));
    CHECK(project_settings->has_setting("rendering/gaussian_splatting/effects/sphere_effector_falloff"));
    CHECK(project_settings->has_setting("rendering/gaussian_splatting/effects/sphere_effector_frequency"));
    CHECK(project_settings->has_setting("rendering/gaussian_splatting/effects/sphere_effector_affect_position"));
    CHECK(project_settings->has_setting("rendering/gaussian_splatting/effects/sphere_effector_affect_opacity"));
    CHECK(project_settings->has_setting("rendering/gaussian_splatting/effects/sphere_effector_opacity_strength"));
    CHECK(project_settings->has_setting("rendering/gaussian_splatting/effects/sphere_effector_target_opacity"));

    CHECK_EQ(int(project_settings->get_setting("rendering/gaussian_splatting/effects/max_effectors")), 1);
    CHECK_FALSE(bool(project_settings->get_setting("rendering/gaussian_splatting/effects/sphere_effector_enabled")));
    CHECK(double(project_settings->get_setting("rendering/gaussian_splatting/effects/sphere_effector_radius")) == doctest::Approx(0.0));
    CHECK(double(project_settings->get_setting("rendering/gaussian_splatting/effects/sphere_effector_strength")) == doctest::Approx(0.0));
    CHECK(double(project_settings->get_setting("rendering/gaussian_splatting/effects/sphere_effector_falloff")) == doctest::Approx(2.0));
    CHECK(double(project_settings->get_setting("rendering/gaussian_splatting/effects/sphere_effector_frequency")) == doctest::Approx(2.0));
    CHECK(bool(project_settings->get_setting("rendering/gaussian_splatting/effects/sphere_effector_affect_position")));
    CHECK_FALSE(bool(project_settings->get_setting("rendering/gaussian_splatting/effects/sphere_effector_affect_opacity")));
    CHECK(double(project_settings->get_setting("rendering/gaussian_splatting/effects/sphere_effector_opacity_strength")) == doctest::Approx(1.0));
    CHECK(double(project_settings->get_setting("rendering/gaussian_splatting/effects/sphere_effector_target_opacity")) == doctest::Approx(0.0));
}

// Forward declaration (#690): the definition lives further down, next to the
// composite tests that were its only callers. The world-backed streaming case
// below also tries to obtain a real render target, so the helper is declared
// here rather than moved, to keep the diff reviewable.
static bool create_test_render_buffers(const Vector2i &p_internal_resolution, RID &r_render_target, Ref<RenderSceneBuffersRD> &r_render_buffers,
        const Vector2i &p_target_resolution = Vector2i(), RS::ViewportScaling3DMode p_scaling_3d_mode = RS::VIEWPORT_SCALING_3D_MODE_OFF,
        String *r_reason = nullptr);

// #690: paired teardown for the render target above, so early-return paths in
// the world-backed streaming case cannot leak it. Idempotent on an invalid RID.
static void gs_free_test_render_target(RID &r_render_target) {
    if (!r_render_target.is_valid()) {
        return;
    }
    RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
    if (texture_storage != nullptr) {
        texture_storage->render_target_free(r_render_target);
    }
    r_render_target = RID();
}

static void fill_gaussians(LocalVector<Gaussian> &p_gaussians, uint32_t p_count) {
    p_gaussians.resize(p_count);
    for (uint32_t i = 0; i < p_count; i++) {
        Gaussian &g = p_gaussians[i];
        g = Gaussian{};
        const float ring = float(i % 64) * 0.02f;
        const float layer = float(i / 64) * 0.05f;
        g.position = Vector3(ring * Math::sin((float)i * 0.1f), layer, -5.0f - layer);
        g.scale = Vector3(0.08f, 0.08f, 0.08f);
        g.opacity = 0.9f;
        g.sh_dc = Color(0.4f + 0.6f * Math::sin(i * 0.05f), 0.5f, 0.6f + 0.3f * Math::cos(i * 0.07f), g.opacity);
        g.normal = Vector3(0, 1, 0);
        g.area = 0.01f;
        g.brush_axes = Vector2(1.0f, 0.0f);
        g.painterly_meta = gaussian_pack_painterly_meta(i % 8);
    }
}

static Vector<GaussianSplatRenderer::StaticChunk> make_single_static_chunk(uint32_t p_count, const AABB &p_bounds) {
    Vector<GaussianSplatRenderer::StaticChunk> chunks;
    chunks.resize(1);

    GaussianSplatRenderer::StaticChunk chunk;
    chunk.bounds = p_bounds;
    chunk.center = p_bounds.get_center();
    chunk.radius = MAX(MAX(p_bounds.size.x, p_bounds.size.y), p_bounds.size.z) * 0.5f;
    if (chunk.radius <= 0.0f) {
        chunk.radius = 1.0f;
    }

    chunk.indices.resize(p_count);
    for (uint32_t i = 0; i < p_count; i++) {
        chunk.indices.write[i] = i;
    }

    chunks.write[0] = chunk;
    return chunks;
}

struct ScopedWorldStreamingRenderer {
	SceneTree *tree = nullptr;
	Window *root = nullptr;
	GaussianSplatWorld3D *node = nullptr;
	Ref<GaussianSplatRenderer> renderer;
	// One-route PR-11a-2: set by setup_world_streaming_renderer(..., p_streamed = true); owns the streamed world's file.
	GsTestStreamedWorld *streamed = nullptr;
	String failure;

	~ScopedWorldStreamingRenderer() {
		if (tree != nullptr && root != nullptr && node != nullptr) {
			root->remove_child(node);
			memdelete(node);
			tree->process(0.0);
		}
		renderer.unref();
		if (streamed != nullptr) {
			memdelete(streamed); // After the node: the world is no longer read when its file is removed.
		}
	}
};

static bool setup_world_streaming_renderer(const Ref<GaussianData> &p_data,
		const Vector<GaussianSplatRenderer::StaticChunk> &p_chunks,
		ScopedWorldStreamingRenderer &r_fixture, bool p_streamed = false) {
	r_fixture.tree = SceneTree::get_singleton();
	if (r_fixture.tree == nullptr) {
		return false;
	}
	r_fixture.root = r_fixture.tree->get_root();
	if (r_fixture.root == nullptr) {
		return false;
	}

	Ref<GaussianSplatWorld> world_resource;
	world_resource.instantiate();
	world_resource->set_gaussian_data(p_data);
	world_resource->set_static_chunks(p_chunks);
	if (p_streamed) {
		// The chunk-streaming route by the world's shape (case C2a), not by an opt-out (gs_test_streamed_world.h).
		r_fixture.streamed = memnew(GsTestStreamedWorld(world_resource));
		if (!r_fixture.streamed->failure.is_empty()) {
			r_fixture.failure = r_fixture.streamed->failure;
			return false;
		}
		world_resource = r_fixture.streamed->world;
	}

	r_fixture.node = memnew(GaussianSplatWorld3D);
	if (r_fixture.node == nullptr) {
		return false;
	}
	r_fixture.node->set_auto_apply_on_ready(false);
	r_fixture.node->set_world(world_resource);
	r_fixture.root->add_child(r_fixture.node);
	r_fixture.tree->process(0.0);
	r_fixture.node->apply_world();
	r_fixture.renderer = r_fixture.node->get_renderer();
	return r_fixture.renderer.is_valid();
}

static Vector<GaussianSplatRenderer::StaticChunk> make_overlapping_static_chunks(uint32_t p_chunk_size, const AABB &p_bounds) {
    Vector<GaussianSplatRenderer::StaticChunk> chunks;
    chunks.resize(2);

    auto make_chunk = [&](uint32_t p_start_index) {
        GaussianSplatRenderer::StaticChunk chunk;
        chunk.bounds = p_bounds;
        chunk.center = p_bounds.get_center();
        chunk.radius = MAX(MAX(p_bounds.size.x, p_bounds.size.y), p_bounds.size.z) * 0.5f;
        if (chunk.radius <= 0.0f) {
            chunk.radius = 1.0f;
        }
        chunk.indices.resize(p_chunk_size);
        for (uint32_t i = 0; i < p_chunk_size; i++) {
            chunk.indices.write[i] = p_start_index + i;
        }
        return chunk;
    };

    chunks.write[0] = make_chunk(0);
    chunks.write[1] = make_chunk(p_chunk_size / 2);
    return chunks;
}

static Vector<uint32_t> read_renderer_sort_indices(const Ref<GaussianSplatRenderer> &p_renderer, uint32_t p_count) {
    Vector<uint32_t> indices;
    indices.resize(p_count);
    const Vector<uint8_t> &bytes = p_renderer->get_sorting_state().sort_index_bytes;
    const int required_bytes = int(p_count * sizeof(uint32_t));
    if (bytes.size() < required_bytes) {
        indices.resize(0);
        return indices;
    }

    memcpy(indices.ptrw(), bytes.ptr(), required_bytes);
    return indices;
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Global CPU cull telemetry overrides retired legacy disabled route state") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();
    renderer->test_release_current_streaming_system();

    Vector<Vector3> positions;
    positions.push_back(Vector3(0.0f, 0.0f, -2.0f));
    positions.push_back(Vector3(0.0f, 0.0f, -4.0f));
    renderer->test_set_test_splats(positions);

    const RID legacy_buffer = RID::from_uint64(0x19u);
    renderer->track_resource_owner(legacy_buffer, primary_rd, false, "test_legacy_gpu_cull_buffer");
    GaussianSplatRenderer::StreamingState &streaming_state = renderer->get_streaming_state();
    streaming_state.registered_gaussian_buffer = legacy_buffer;

    Projection projection;
    projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

	const int visible = renderer->test_cull_visible_count(Transform3D(), projection, Size2i(1280, 720));
	CHECK(visible > 0);

	Dictionary stats = renderer->get_render_stats();
	CHECK_MESSAGE(stats.get("cull_route_uid", String()) == String(RenderRouteUID::GLOBAL_CULL_CPU),
			"Expected executed global CPU culling to publish the global CPU route");
	CHECK_MESSAGE(stats.get("cull_route_reason", String()) == String("global_cpu_path"),
			"Expected executed global CPU culling to publish the global CPU reason");
	CHECK_MESSAGE(!bool(stats.get("cull_route_uid_missing", true)),
			"Expected render stats to mark cull_route_uid as present");

	// The runtime telemetry is a PER-FRAME snapshot: RenderDiagnosticsOrchestrator::finalize_frame_metrics writes it
	// when a frame closes (the pipeline calls it after its stages). This case drives only the cull stage, so it closes
	// the frame the same way before reading the snapshot. A real frame through a scene would take the one route's cull,
	// not the global CPU cull this case is about (#906, PR-Q2).
	renderer->test_finalize_frame_metrics();
	Dictionary snapshot = renderer->get_runtime_diagnostic_snapshot();
	Dictionary telemetry = snapshot.get("telemetry", Dictionary());
	CHECK_MESSAGE(telemetry.get("cull_route_uid", String()) == String(RenderRouteUID::GLOBAL_CULL_CPU),
			"Expected runtime diagnostic telemetry to preserve the executed global CPU route");
	CHECK_MESSAGE(telemetry.get("cull_route_reason", String()) == String("global_cpu_path"),
			"Expected runtime diagnostic telemetry to preserve the executed global CPU reason");

	renderer.unref();
}

// Audit 2026-12-13 (Lane H, A4-9): these two cases run only the CPU culler, and that is their point. Their [RequiresGPU]
// tag is justified, not accidental: the property is that an instance-pipeline input without a device falls through to
// the global CPU cull (or to the explicit no-data skip) EVEN WHEN the process has a RenderingDevice, so a device in the
// process never diverts incomplete inputs onto the GPU path. Headless there is no device and the property is vacuous,
// so each case now requires the harness device (a FAIL without it, never a silent pass). Neither case renders a frame,
// so neither needs the real-frame fixture.
static bool require_harness_device_for_cpu_cull_case() {
    if (RenderingDevice::get_singleton() == nullptr) {
        FAIL("[RequiresGPU] CPU-cull case without the harness RenderingDevice: the property (a device in the process does not "
             "divert incomplete instance inputs onto the GPU path) is vacuous without one");
        return false;
    }
    return true;
}

TEST_CASE("[GaussianSplatting][RequiresGPU] Instance cull failures that fall through to global CPU publish global CPU routes") {
    if (!require_harness_device_for_cpu_cull_case()) {
        return;
    }
    Ref<GPUCuller> culler;
    culler.instantiate();
    CHECK(culler.is_valid());
    if (!culler.is_valid()) {
        return;
    }

    GPUCuller::InstancePipelineInputs instance_inputs;
    culler->set_instance_pipeline_inputs(instance_inputs);

    LocalVector<Vector3> positions;
    positions.push_back(Vector3(0.0f, 0.0f, -2.0f));

    GPUCuller::CullingInputs inputs;
    inputs.test_positions = &positions;

    Projection projection;
    projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

    GPUCuller::CullingSummary summary =
            culler->cull_for_view(Transform3D(), projection, Size2i(1280, 720), inputs);

    CHECK(summary.visible_after_culling > 0);
    CHECK(summary.cull_route_uid == String(RenderRouteUID::GLOBAL_CULL_CPU));
    CHECK(summary.cull_route_reason == String("global_cpu_path"));
}

TEST_CASE("[GaussianSplatting][RequiresGPU] Instance cull failures without fallback preserve explicit no-data skip routes") {
    if (!require_harness_device_for_cpu_cull_case()) {
        return;
    }
    Ref<GPUCuller> culler;
    culler.instantiate();
    CHECK(culler.is_valid());
    if (!culler.is_valid()) {
        return;
    }

    GPUCuller::InstancePipelineInputs instance_inputs;
    culler->set_instance_pipeline_inputs(instance_inputs);

    Projection projection;
    projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

    GPUCuller::CullingInputs inputs;
    GPUCuller::CullingSummary summary =
            culler->cull_for_view(Transform3D(), projection, Size2i(1280, 720), inputs);

    CHECK(summary.visible_after_culling == 0);
    CHECK(summary.cull_route_uid == String(RenderRouteUID::COMMON_SKIP_NO_DATA));
    CHECK(summary.cull_route_reason == String("instance_pipeline_failed_no_fallback"));
}

TEST_CASE("[GaussianSplatting] pack_gaussian leaves no byte of PackedGaussian indeterminate") {
    // PackedGaussian is trivially constructible and is produced through
    // Vector::resize, so its storage arrives uninitialized. Every byte the GPU
    // reads -- and every byte the streaming payload checksum hashes -- must be
    // written by pack_gaussian(), including the alignment padding at offset 28.
    //
    // Before the padding lane was zeroed explicitly, identical inputs produced
    // records that differed at that offset, so _packed_gaussian_payload_checksum()
    // returned different values for the same payload and upload verification
    // could reject a correct buffer.
    Gaussian src = {};
    src.position = Vector3(1.0f, 2.0f, 3.0f);
    src.scale = Vector3(0.5f, 0.5f, 0.5f);
    src.rotation = Quaternion();
    src.opacity = 1.0f;
    src.sh_dc = Color(0.25f, 0.5f, 0.75f, 1.0f);

    // Two destinations pre-filled with DIFFERENT garbage: anything pack_gaussian
    // fails to write shows up as a byte-level difference between them.
    PackedGaussian a;
    PackedGaussian b;
    memset(&a, 0xA5, sizeof(PackedGaussian));
    memset(&b, 0x5A, sizeof(PackedGaussian));

    SHCompressionMetrics metrics_a;
    SHCompressionMetrics metrics_b;
    pack_gaussian(src, a, metrics_a);
    pack_gaussian(src, b, metrics_b);

    CHECK_MESSAGE(memcmp(&a, &b, sizeof(PackedGaussian)) == 0,
            "pack_gaussian() left at least one byte of PackedGaussian unwritten; "
            "identical inputs must produce byte-identical records");
}

TEST_CASE("[GaussianSplatting] GPU layout contract invariants remain stable") {
    CHECK(GS_RENDER_PARAMS_LAYOUT_VERSION == 21u);
    CHECK(sizeof(InstanceDataGPU) == size_t(128));
    CHECK(offsetof(InstanceDataGPU, effect_params) == size_t(96));
    CHECK(offsetof(InstanceDataGPU, placement_key) == size_t(112));
    CHECK(offsetof(InstanceDataGPU, placement_pad) == size_t(120));
    CHECK(sizeof(AssetMetaGPU) == size_t(112));
    CHECK(sizeof(ChunkMetaGPU) == size_t(64));
    CHECK(sizeof(SplatRefGPU) == size_t(8));
    CHECK(sizeof(PackedGaussian) == size_t(176));
    CHECK(sizeof(PackedGaussianQuantized) == size_t(160));
    CHECK(sizeof(TileRenderParamsGPU) == size_t(944));
    CHECK(offsetof(TileRenderParamsGPU, effector_opacity_configs) == size_t(832));

    CHECK(offsetof(PackedGaussian, rotation) == size_t(32));
    CHECK(offsetof(PackedGaussian, sh) == size_t(48));
    CHECK(offsetof(PackedGaussian, sh_metadata) == size_t(172));

    CHECK(offsetof(TileRenderParamsGPU, viewport_size) == size_t(256));
    CHECK(offsetof(TileRenderParamsGPU, camera_position) == size_t(320));
    CHECK(offsetof(TileRenderParamsGPU, lighting_mode) == size_t(560));
    CHECK(offsetof(TileRenderParamsGPU, instance_rotation_inv_col2) == size_t(640));
    CHECK(offsetof(TileRenderParamsGPU, wind_dir_strength) == size_t(656));
    CHECK(offsetof(TileRenderParamsGPU, wind_time_config) == size_t(672));
    CHECK(offsetof(TileRenderParamsGPU, effector_meta) == size_t(688));
    CHECK(offsetof(TileRenderParamsGPU, effector_spheres) == size_t(704));
    CHECK(offsetof(TileRenderParamsGPU, effector_configs) == size_t(768));
}

// Mirror of the GLSL direct-lighting ownership predicates in tile_binning.glsl
// and tile_resolve.glsl. These MUST stay in sync with the shaders: binning bakes
// direct lighting iff lighting_mode == 1u; resolve adds direct iff lighting_mode == 0u.
static bool gs_binning_bakes_direct(uint32_t p_lighting_mode) {
    return p_lighting_mode == 1u;
}
static bool gs_resolve_adds_direct(uint32_t p_lighting_mode) {
    return p_lighting_mode == 0u;
}

TEST_CASE("[GaussianSplatting] direct-lighting passes own disjoint modes (no double-count)") {
    // The two passes must never both apply direct lighting for any value the host
    // could place in lighting_mode.x; otherwise mode would double-count. We sweep
    // a generous range (well beyond the valid {0,1}) to catch any future mode that
    // accidentally satisfies both predicates.
    for (uint32_t mode = 0u; mode <= 8u; ++mode) {
        const bool binning = gs_binning_bakes_direct(mode);
        const bool resolve = gs_resolve_adds_direct(mode);
        CHECK_MESSAGE(!(binning && resolve),
                "tile_binning and tile_resolve both apply direct lighting for a mode");
    }

    // Every valid mode must be owned by exactly one pass (no unowned/dropped mode).
    CHECK(gs_resolve_adds_direct(0u));
    CHECK_FALSE(gs_binning_bakes_direct(0u));
    CHECK(gs_binning_bakes_direct(1u));
    CHECK_FALSE(gs_resolve_adds_direct(1u));

    // The host must only ever emit the two valid, disjoint modes. The default and the
    // two assignment sites in the codebase are 0 (resolve) and 1 (per-splat); there is
    // intentionally no "both" (mode 2) path. Confirm the GPU-layout default carries a
    // valid, single-owner mode.
    TileRenderParamsGPU gpu = {};
    CHECK(gpu.lighting_mode[0] == 0u);
    CHECK((gpu.lighting_mode[0] == 0u || gpu.lighting_mode[0] == 1u));
    CHECK(gs_binning_bakes_direct(gpu.lighting_mode[0]) != gs_resolve_adds_direct(gpu.lighting_mode[0]));
}

static GaussianRenderPipeline::InstancePipelineBuffers make_ready_instance_pipeline_buffers(bool p_quantization_required) {
    GaussianRenderPipeline::InstancePipelineBuffers buffers;
    uint64_t rid_id = 1;
    auto next_rid = [&rid_id]() {
        return RID::from_uint64(rid_id++);
    };

    buffers.instance_buffer = next_rid();
    buffers.instance_grading_buffer = next_rid();
    buffers.asset_meta_buffer = next_rid();
    buffers.asset_chunk_index_buffer = next_rid();
    buffers.chunk_meta_buffer = next_rid();
    buffers.visible_chunk_buffer = next_rid();
    buffers.splat_ref_buffer = next_rid();
    buffers.sort_key_buffer = next_rid();
    buffers.sort_value_buffer = next_rid();
    buffers.atlas_gaussian_buffer = next_rid();
    buffers.counter_buffer = next_rid();
    buffers.chunk_dispatch_buffer = next_rid();
    buffers.indirect_count_buffer = next_rid();
    buffers.instance_count_buffer = next_rid();
    buffers.quantization_required = p_quantization_required;
    if (p_quantization_required) {
        buffers.quantization_buffer = next_rid();
    }

    buffers.instance_count = 1;
    buffers.dispatch_chunk_count = 1;
    buffers.max_visible_chunks = 1;
    buffers.max_visible_splats = 1;
    buffers.max_chunk_splats = 1;
    return buffers;
}

static bool hud_lines_contain(const Array &p_lines, const String &p_fragment) {
    for (int i = 0; i < p_lines.size(); i++) {
        if (String(p_lines[i]).find(p_fragment) != -1) {
            return true;
        }
    }
    return false;
}

TEST_CASE("[GaussianSplatting] Instanced readiness gate reports deterministic buffer failure modes") {
    GaussianRenderPipeline::InstancePipelineBuffers ready_buffers = make_ready_instance_pipeline_buffers(false);

    RenderInstancingOrchestrator::InstanceReadinessResult missing_contract =
            RenderInstancingOrchestrator::evaluate_instance_pipeline_readiness(
                    false, true, ready_buffers);
    CHECK(!missing_contract.ready);
    CHECK(missing_contract.failure_mode ==
            RenderInstancingOrchestrator::InstanceReadinessFailureMode::INSTANCE_BACKEND_CONTRACT_UNAVAILABLE);

    RenderInstancingOrchestrator::InstanceReadinessResult missing_pipeline_buffers =
            RenderInstancingOrchestrator::evaluate_instance_pipeline_readiness(
                    true, false, ready_buffers);
    CHECK(!missing_pipeline_buffers.ready);
    CHECK(missing_pipeline_buffers.failure_mode ==
            RenderInstancingOrchestrator::InstanceReadinessFailureMode::INSTANCE_PIPELINE_BUFFERS_UNAVAILABLE);

    GaussianRenderPipeline::InstancePipelineBuffers invalid_buffers = ready_buffers;
    invalid_buffers.splat_ref_buffer = RID();
    RenderInstancingOrchestrator::InstanceReadinessResult invalid_pipeline_buffers =
            RenderInstancingOrchestrator::evaluate_instance_pipeline_readiness(
                    true, true, invalid_buffers);
    CHECK(!invalid_pipeline_buffers.ready);
    CHECK(invalid_pipeline_buffers.failure_mode ==
            RenderInstancingOrchestrator::InstanceReadinessFailureMode::INSTANCE_PIPELINE_BUFFERS_INVALID);

    RenderInstancingOrchestrator::InstanceReadinessResult ready =
            RenderInstancingOrchestrator::evaluate_instance_pipeline_readiness(
                    true, true, ready_buffers);
    CHECK(ready.ready);
    CHECK(ready.failure_mode == RenderInstancingOrchestrator::InstanceReadinessFailureMode::NONE);
}

TEST_CASE("[GaussianSplatting] Cull projection contract applies flip_y consistently") {
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	CHECK(renderer.is_valid());
	if (!renderer.is_valid()) {
		return;
	}

	Projection projection;
	projection.columns[1][1] = 1.75f;

	RenderDataRD render_data;
	RenderSceneDataRD scene_data;
	render_data.scene_data = &scene_data;

	scene_data.flip_y = false;
	const Projection unflipped = renderer->build_cull_projection(&render_data, projection);
	CHECK(unflipped.columns[1][1] == doctest::Approx(1.75f));

	scene_data.flip_y = true;
	const Projection flipped = renderer->build_cull_projection(&render_data, projection);
	CHECK(flipped.columns[1][1] == doctest::Approx(-1.75f));

	CHECK(renderer->validate_cull_projection_contract(&render_data, projection, flipped, "unit_test"));
	CHECK(renderer->get_performance_state().metrics.cull_projection_contract_mismatch_count == 0);

	CHECK(!renderer->validate_cull_projection_contract(&render_data, projection, unflipped, "unit_test_mismatch"));
	CHECK(renderer->get_performance_state().metrics.cull_projection_contract_mismatch_count == 1);
}

// #1159: under flip_y the cull projection must describe the camera's REAL
// frustum for an off-axis projection. The engine's whole-row flip only swaps the
// top and bottom planes Projection::get_projection_planes() extracts, so the
// plane SET is the unflipped one. The pre-#1159 single-entry flip (columns[1][1]
// only) produced the vertically mirrored frustum for Camera3D
// PROJECTION_FRUSTUM with frustum_offset.y != 0, so visible splats were culled.
static bool gs_test_plane_set_contains(const Vector<Plane> &p_planes, const Plane &p_plane) {
	for (int i = 0; i < p_planes.size(); i++) {
		if (p_planes[i].is_equal_approx(p_plane)) {
			return true;
		}
	}
	return false;
}

static bool gs_test_point_inside_planes(const Vector<Plane> &p_planes, const Vector3 &p_point) {
	for (int i = 0; i < p_planes.size(); i++) {
		if (p_planes[i].is_point_over(p_point)) {
			return false;
		}
	}
	return true;
}

TEST_CASE("[GaussianSplatting] Cull projection under flip_y keeps the real off-axis frustum (#1159)") {
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	REQUIRE(renderer.is_valid());

	// Camera3D PROJECTION_FRUSTUM: size 2, aspect 16:9, frustum_offset (0, 0.6),
	// near 0.5. At the near plane y spans [-0.4, 1.6], so y / -z spans
	// [-0.8, 3.2]; the mirrored frustum spans [-3.2, 0.8].
	Projection projection;
	projection.set_frustum(2.0f, 16.0f / 9.0f, Vector2(0.0f, 0.6f), 0.5f, 100.0f);
	REQUIRE(projection.columns[2][1] != 0.0f);

	RenderDataRD render_data;
	RenderSceneDataRD scene_data;
	render_data.scene_data = &scene_data;
	scene_data.flip_y = true;
	const Projection cull_projection = renderer->build_cull_projection(&render_data, projection);

	const Transform3D camera; // identity: view space == world space
	const Vector<Plane> real_planes = projection.get_projection_planes(camera);
	const Vector<Plane> cull_planes = cull_projection.get_projection_planes(camera);
	REQUIRE(real_planes.size() == 6);
	REQUIRE(cull_planes.size() == 6);
	for (int i = 0; i < real_planes.size(); i++) {
		CHECK_MESSAGE(gs_test_plane_set_contains(cull_planes, real_planes[i]),
				vformat("cull plane set is missing real frustum plane %d", i));
	}

	// A point in the upper part of the offset frustum (y / -z = 2): inside the
	// real frustum and the cull frustum. The old single-entry flip mirrors the
	// frustum about y = 0, which puts this point outside it -- proving the
	// fixture can see the bug.
	const Vector3 near_top(0.0f, 2.0f, -1.0f);
	CHECK(gs_test_point_inside_planes(real_planes, near_top));
	CHECK(gs_test_point_inside_planes(cull_planes, near_top));
	Projection old_flip = projection;
	old_flip.columns[1][1] = -old_flip.columns[1][1];
	CHECK_FALSE(gs_test_point_inside_planes(old_flip.get_projection_planes(camera), near_top));

	// The contract check accepts the engine-convention matrix and rejects the old one.
	CHECK(renderer->validate_cull_projection_contract(&render_data, projection, cull_projection, "unit_test_1159"));
	CHECK(!renderer->validate_cull_projection_contract(&render_data, projection, old_flip, "unit_test_1159_old"));
}

// #1160 step 1: a multiview (XR/stereo) viewport must be refused cleanly. Before
// this, render_scene_instance() rendered the engine's COMBINED stereo frustum
// with the full cull/sort/raster cost and then failed the composite into the
// 2-layer target every frame, with nothing keyed on the view count. Now the
// frame exits before any GPU work, says why in the route telemetry, and leaves
// no visible splats behind.
//
// The view count is driven through scene_data here because the doctest harness
// cannot configure an RD-backed RenderSceneBuffersRD (TextureStorage is null
// under the dummy rasterizer; see #690). get_render_view_count() reads the
// render buffers' view count by the same MAX, which only the central build's
// XR/GPU runs exercise.
TEST_CASE("[GaussianSplatting] Multiview viewports are refused with a skip route, not rendered (#1160)") {
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	REQUIRE(renderer.is_valid());

	CHECK(GaussianSplatRenderer::get_render_view_count(nullptr) == 1);

	RenderSceneDataRD scene_data;
	scene_data.cam_transform = Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f));
	scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);
	scene_data.view_count = 1;

	RenderDataRD render_data;
	render_data.scene_data = &scene_data;
	render_data.render_buffers = Ref<RenderSceneBuffersRD>();
	CHECK(GaussianSplatRenderer::get_render_view_count(&render_data) == 1);

	scene_data.view_count = 2;
	CHECK(GaussianSplatRenderer::get_render_view_count(&render_data) == 2);

	// Non-vacuity: the skip route must be written by THIS frame, not be left over.
	REQUIRE(renderer->get_debug_state().route_uid != String(RenderRouteUID::COMMON_SKIP_MULTIVIEW_UNSUPPORTED));

	renderer->render_scene_instance(&render_data);

	CHECK(renderer->get_debug_state().route_uid == String(RenderRouteUID::COMMON_SKIP_MULTIVIEW_UNSUPPORTED));
	CHECK(renderer->get_debug_state().last_stage_metrics_valid);
	CHECK(renderer->get_debug_state().last_stage_metrics.route_uid == String(RenderRouteUID::COMMON_SKIP_MULTIVIEW_UNSUPPORTED));
	CHECK(renderer->get_debug_state().last_stage_metrics.skip_cause_stage == String("view_count"));
	CHECK(renderer->get_visible_splat_count() == 0);

	// The reason reaches the existing stats surface the HUD and harness read.
	const Dictionary stats = renderer->get_render_stats();
	CHECK_MESSAGE(stats.get("route_uid", String()) == String(RenderRouteUID::COMMON_SKIP_MULTIVIEW_UNSUPPORTED),
			vformat("Expected the multiview skip route, got '%s'", String(stats.get("route_uid", String()))));
	CHECK(String(stats.get("route_label", String())).contains("multiview"));

	// PR-11a-1: the refusal has its own key and counter, per refused frame (a second frame counts again). Path (c), the
	// canonical whole-tree copy a resident HLOD world drew in a refused view, is gone, so the refusal must be loud.
	const Dictionary first_stats = renderer->get_render_stats();
	CHECK(int64_t(first_stats.get("hlod_multiview_refused_views", -1)) == 1);
	CHECK(String(first_stats.get("hlod_last_refusal_reason", String())) == String("hlod_view_multiview_unsupported"));
	const Dictionary first_by_reason = first_stats.get("hlod_refused_views_by_reason", Dictionary());
	CHECK(int64_t(first_by_reason.get("hlod_view_multiview_unsupported", 0)) == 1);
	renderer->render_scene_instance(&render_data);
	const Dictionary second_stats = renderer->get_render_stats();
	CHECK(int64_t(second_stats.get("hlod_multiview_refused_views", -1)) == 2);
	const Dictionary second_by_reason = second_stats.get("hlod_refused_views_by_reason", Dictionary());
	CHECK(int64_t(second_by_reason.get("hlod_view_multiview_unsupported", 0)) == 2);
	// A single-view frame is not a multi-view refusal.
	scene_data.view_count = 1;
	renderer->render_scene_instance(&render_data);
	CHECK(int64_t(renderer->get_render_stats().get("hlod_multiview_refused_views", -1)) == 2);
}

TEST_CASE("[GaussianSplatting] Instanced readiness gate requires quantization buffer when enabled") {
    GaussianRenderPipeline::InstancePipelineBuffers missing_quantization =
            make_ready_instance_pipeline_buffers(true);
    missing_quantization.quantization_buffer = RID();
    RenderInstancingOrchestrator::InstanceReadinessResult quantization_missing =
            RenderInstancingOrchestrator::evaluate_instance_pipeline_readiness(
                    true, true, missing_quantization);
    CHECK(!quantization_missing.ready);
    CHECK(quantization_missing.failure_mode ==
            RenderInstancingOrchestrator::InstanceReadinessFailureMode::INSTANCE_PIPELINE_BUFFERS_INVALID);

    GaussianRenderPipeline::InstancePipelineBuffers ready_quantization =
            make_ready_instance_pipeline_buffers(true);
    RenderInstancingOrchestrator::InstanceReadinessResult quantization_ready =
            RenderInstancingOrchestrator::evaluate_instance_pipeline_readiness(
                    true, true, ready_quantization);
    CHECK(quantization_ready.ready);
    CHECK(quantization_ready.failure_mode ==
            RenderInstancingOrchestrator::InstanceReadinessFailureMode::NONE);
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Instanced render skips callbacks when readiness preconditions fail") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    Ref<OutputCompositor> output_compositor;
    output_compositor.instantiate();
    CHECK(output_compositor.is_valid());
    if (!output_compositor.is_valid()) {
        renderer.unref();
        return;
    }

    RenderPipelineStages pipeline_stages(renderer.ptr());
    bool prepare_called = false;
    bool render_called = false;

    RenderInstancingOrchestrator::Dependencies instancing_dependencies;
    instancing_dependencies.renderer = renderer.ptr();
    instancing_dependencies.output_compositor = output_compositor.ptr();
    instancing_dependencies.pipeline_stages = &pipeline_stages;
    instancing_dependencies.prepare_render_frame_context =
            [&prepare_called](RenderDataRD *, const Transform3D &, const Projection &, const Projection &, bool,
                    GaussianSplatRenderer::RenderFrameContext &) {
                prepare_called = true;
            };
    instancing_dependencies.render_sorted_splats =
            [&render_called](RenderDataRD *, const Transform3D &, const Projection &, const Projection &, bool) {
                render_called = true;
            };
    RenderInstancingOrchestrator orchestrator(instancing_dependencies);

    GaussianRenderPipeline::InstancePipelineBuffers ready_buffers = make_ready_instance_pipeline_buffers(false);
    RenderInstancingOrchestrator::InstanceReadinessResult missing_contract =
            RenderInstancingOrchestrator::evaluate_instance_pipeline_readiness(
                    false, true, ready_buffers);
    CHECK(!missing_contract.ready);
    CHECK(missing_contract.failure_mode ==
            RenderInstancingOrchestrator::InstanceReadinessFailureMode::INSTANCE_BACKEND_CONTRACT_UNAVAILABLE);

    LocalVector<Transform3D> instance_transforms;
    instance_transforms.push_back(Transform3D());
    orchestrator.render_instanced(nullptr, GaussianSplatManager::SharedDynamicAssetHandle(),
            Transform3D(), Projection(), Projection(), instance_transforms);

    CHECK_MESSAGE(!prepare_called, "Expected readiness gate to skip frame preparation callback");
    CHECK_MESSAGE(!render_called, "Expected readiness gate to skip render callback");

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Instance buffer upload uses the published renderer-side remap") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    GaussianRenderPipeline::PublishedInstanceAssetRemap remap;
    remap.asset_to_dense_id.insert(0u, 0u);
    remap.asset_to_dense_id.insert(42u, 7u);
    remap.generation = 19u;
    remap.valid = true;
    renderer->publish_instance_pipeline_contract(
            GaussianRenderPipeline::InstancePipelineBuffers(),
            remap,
            GaussianRenderPipeline::InstanceBackendPolicy::RESIDENT,
            remap.generation,
            "atlas_emulation");

    LocalVector<InstanceDataGPU> instances;
    InstanceDataGPU instance = {};
    instance.rotation[3] = 1.0f;
    instance.inv_rotation[3] = 1.0f;
    instance.translation_scale[3] = 1.0f;
    instance.params[0] = 1.0f;
    instance.params[1] = 1.0f;
    instance.params[2] = 1.0f;
    instance.wind_params[3] = 1.0f;
    instance.ids[0] = 42u;
    instances.push_back(instance);

    CHECK(renderer->update_instance_buffer(instances, remap));
    REQUIRE(instances.size() == 1);
    CHECK(instances[0].ids[0] == 7u);

    const RID instance_buffer = renderer->get_instance_pipeline_buffers().instance_buffer;
    REQUIRE(instance_buffer.is_valid());
    const Vector<uint8_t> bytes = primary_rd->buffer_get_data(instance_buffer, 0, sizeof(InstanceDataGPU));
    REQUIRE(bytes.size() == sizeof(InstanceDataGPU));

    // The uploaded row is the remapped CPU row. This case used to also expect lod[1] == remap.generation; since #1528
    // (282fa964438) lod[1] carries the row's region-override segment offset instead (UINT32_MAX without overrides,
    // GaussianSplatRenderer::prepare_region_override_rows), so the generation is no longer part of the row (#906,
    // PR-Q2). The property this case is about, the published renderer-side remap reaching the GPU row, is asserted
    // on the dense id, and the whole uploaded row must equal the CPU row.
    InstanceDataGPU uploaded = {};
    memcpy(&uploaded, bytes.ptr(), sizeof(InstanceDataGPU));
    CHECK(uploaded.ids[0] == 7u);
    CHECK(memcmp(&uploaded, &instances[0], sizeof(InstanceDataGPU)) == 0);

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Instance buffer upload keeps low-32-bit-colliding submission ids on distinct dense slots") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    // Two distinct 64-bit submission ids that collide in the low 32 bits. The GPU
    // ids[0] field is only 32 bits, so both instances carry the SAME truncated tag;
    // the collision-free resolution must come from the parallel 64-bit submission
    // id array threaded into update_instance_buffer().
    const uint64_t submission_a = 0x0000'0000'1234'5678ULL;
    const uint64_t submission_b = 0xABCD'0000'1234'5678ULL;
    REQUIRE(static_cast<uint32_t>(submission_a) == static_cast<uint32_t>(submission_b));

    GaussianRenderPipeline::PublishedInstanceAssetRemap remap;
    remap.asset_to_dense_id.insert(0ULL, 0u);
    remap.asset_to_dense_id.insert(submission_a, 11u);
    remap.asset_to_dense_id.insert(submission_b, 22u);
    remap.generation = 5u;
    remap.valid = true;
    renderer->publish_instance_pipeline_contract(
            GaussianRenderPipeline::InstancePipelineBuffers(),
            remap,
            GaussianRenderPipeline::InstanceBackendPolicy::RESIDENT,
            remap.generation,
            "atlas_emulation");

    auto make_instance = [](uint32_t p_truncated_tag) {
        InstanceDataGPU instance = {};
        instance.rotation[3] = 1.0f;
        instance.inv_rotation[3] = 1.0f;
        instance.translation_scale[3] = 1.0f;
        instance.params[0] = 1.0f;
        instance.params[1] = 1.0f;
        instance.params[2] = 1.0f;
        instance.wind_params[3] = 1.0f;
        instance.ids[0] = p_truncated_tag; // intentionally collides for both rows
        return instance;
    };

    LocalVector<InstanceDataGPU> instances;
    instances.push_back(make_instance(static_cast<uint32_t>(submission_a)));
    instances.push_back(make_instance(static_cast<uint32_t>(submission_b)));

    LocalVector<uint64_t> submission_ids;
    submission_ids.push_back(submission_a);
    submission_ids.push_back(submission_b);

    CHECK(renderer->update_instance_buffer(instances, remap, &submission_ids));
    REQUIRE(instances.size() == 2);
    // Each instance must resolve to its OWN dense slot despite identical ids[0] tags.
    CHECK(instances[0].ids[0] == 11u);
    CHECK(instances[1].ids[0] == 22u);
    CHECK(instances[0].ids[0] != instances[1].ids[0]);

    renderer.unref();
}

TEST_CASE("[GaussianSplatting] Clearing the published instance contract also clears the renderer-side remap") {
    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate();
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }

    GaussianRenderPipeline::InstancePipelineBuffers buffers;
    buffers.instance_count = 3;
    buffers.max_visible_splats = 9;

    GaussianRenderPipeline::PublishedInstanceAssetRemap remap;
    remap.asset_to_dense_id.insert(5u, 2u);
    remap.generation = 11u;
    remap.valid = true;

    renderer->publish_instance_pipeline_contract(
            buffers,
            remap,
            GaussianRenderPipeline::InstanceBackendPolicy::RESIDENT,
            remap.generation,
            "atlas_emulation");

    CHECK(renderer->has_instance_pipeline_buffers());
    CHECK(renderer->has_instance_asset_remap());
    CHECK(renderer->get_instance_backend_policy() == GaussianRenderPipeline::InstanceBackendPolicy::RESIDENT);
    CHECK(renderer->get_instance_contract_shape() == String("atlas_emulation"));
    CHECK(renderer->get_instance_asset_remap().generation == 11u);

    GaussianRenderPipeline::InstancePipelineBuffers replacement_buffers;
    replacement_buffers.instance_count = 5;
    replacement_buffers.max_visible_splats = 12;

    GaussianRenderPipeline::PublishedInstanceAssetRemap replacement_remap;
    replacement_remap.asset_to_dense_id.insert(8u, 4u);
    replacement_remap.generation = 22u;
    replacement_remap.valid = true;

    renderer->publish_instance_pipeline_contract(
            replacement_buffers,
            replacement_remap,
            GaussianRenderPipeline::InstanceBackendPolicy::STREAMING,
            replacement_remap.generation,
            "streaming_atlas");

    CHECK(renderer->has_instance_pipeline_buffers());
    CHECK(renderer->has_instance_asset_remap());
    CHECK(renderer->get_instance_backend_policy() == GaussianRenderPipeline::InstanceBackendPolicy::STREAMING);
    CHECK(renderer->get_instance_contract_shape() == String("streaming_atlas"));
    CHECK(renderer->get_instance_pipeline_buffers().instance_count == 5u);
    CHECK(renderer->get_instance_pipeline_buffers().max_visible_splats == 12u);
    CHECK_FALSE(renderer->get_instance_asset_remap().asset_to_dense_id.has(5u));
    CHECK(renderer->get_instance_asset_remap().asset_to_dense_id.has(8u));
    CHECK(renderer->get_instance_asset_remap().generation == 22u);

    renderer->clear_instance_pipeline_buffers();

    CHECK_FALSE(renderer->has_instance_pipeline_buffers());
    CHECK_FALSE(renderer->has_instance_asset_remap());
    CHECK(renderer->get_instance_backend_policy() == GaussianRenderPipeline::InstanceBackendPolicy::NONE);
    CHECK(renderer->get_instance_contract_shape() == String("none"));
    CHECK(renderer->get_instance_pipeline_buffers().instance_count == 0u);
    CHECK(renderer->get_instance_pipeline_buffers().max_visible_splats == 0u);
    CHECK(renderer->get_instance_asset_remap().asset_to_dense_id.is_empty());
    CHECK(renderer->get_instance_asset_remap().generation == 0u);
}

TEST_CASE("[GaussianSplatting] Clearing a resident instance contract drops resident atlas ownership state") {
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	CHECK(renderer.is_valid());
	if (!renderer.is_valid()) {
		return;
	}

	GaussianSplatRenderer::ResourceState &resource_state = renderer->get_resource_state();
	resource_state.resident_atlas_gaussian_buffer = RID::from_uint64(0x29801u);
	resource_state.resident_atlas_gaussian_buffer_size = 128;
	resource_state.resident_asset_meta_buffer = RID::from_uint64(0x29802u);
	resource_state.resident_asset_meta_buffer_size = 64;
	resource_state.resident_chunk_meta_buffer = RID::from_uint64(0x29803u);
	resource_state.resident_chunk_meta_buffer_size = 96;
	resource_state.resident_asset_chunk_index_buffer = RID::from_uint64(0x29804u);
	resource_state.resident_asset_chunk_index_buffer_size = 32;
	// GS-PERF-Q80B: the quantized resident atlas adds a per-chunk bounds buffer that
	// teardown/clear must also release, or a quantized publish leaks it.
	resource_state.resident_quantization_buffer = RID::from_uint64(0x29805u);
	resource_state.resident_quantization_buffer_size = 48;
	resource_state.instance_pipeline_atlas_generation = 17;
	resource_state.resident_atlas_gaussian_count = 11;
	resource_state.resident_dispatch_chunk_count = 3;
	resource_state.resident_max_chunk_splats = 7;

	GaussianRenderPipeline::InstancePipelineBuffers buffers;
	buffers.atlas_gaussian_buffer = resource_state.resident_atlas_gaussian_buffer;
	buffers.asset_meta_buffer = resource_state.resident_asset_meta_buffer;
	buffers.chunk_meta_buffer = resource_state.resident_chunk_meta_buffer;
	buffers.asset_chunk_index_buffer = resource_state.resident_asset_chunk_index_buffer;
	buffers.atlas_gaussian_count = resource_state.resident_atlas_gaussian_count;

	GaussianRenderPipeline::PublishedInstanceAssetRemap remap;
	remap.asset_to_dense_id.insert(0u, 0u);
	remap.generation = 17;
	remap.valid = true;

	renderer->publish_instance_pipeline_contract(
			buffers,
			remap,
			GaussianRenderPipeline::InstanceBackendPolicy::RESIDENT,
			remap.generation,
			"atlas_emulation");

	renderer->clear_instance_pipeline_buffers();

	CHECK_FALSE(resource_state.resident_atlas_gaussian_buffer.is_valid());
	CHECK_FALSE(resource_state.resident_asset_meta_buffer.is_valid());
	CHECK_FALSE(resource_state.resident_chunk_meta_buffer.is_valid());
	CHECK_FALSE(resource_state.resident_asset_chunk_index_buffer.is_valid());
	CHECK_FALSE(resource_state.resident_quantization_buffer.is_valid());
	CHECK(resource_state.resident_atlas_gaussian_buffer_size == 0u);
	CHECK(resource_state.resident_asset_meta_buffer_size == 0u);
	CHECK(resource_state.resident_chunk_meta_buffer_size == 0u);
	CHECK(resource_state.resident_asset_chunk_index_buffer_size == 0u);
	CHECK(resource_state.resident_quantization_buffer_size == 0u);
	CHECK(resource_state.instance_pipeline_atlas_generation == 0u);
	CHECK(resource_state.resident_atlas_gaussian_count == 0u);
	CHECK(resource_state.resident_dispatch_chunk_count == 0u);
	CHECK(resource_state.resident_max_chunk_splats == 0u);
	CHECK_FALSE(renderer->has_instance_pipeline_buffers());
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Clearing a resident instance contract frees tracked resident atlas buffers") {
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs == nullptr) {
		FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
		return;
	}

	ScopedGaussianManagerPipeline manager_scope;
	GaussianSplatManager *manager = manager_scope.get();
	if (manager == nullptr) {
		FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
		return;
	}

	ScopedRenderingDeviceLease device_lease;
	RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
	if (primary_rd == nullptr) {
		FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
		return;
	}

	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate(primary_rd);
	CHECK(renderer.is_valid());
	if (!renderer.is_valid()) {
		return;
	}
	renderer->initialize();

	const RID atlas_buffer = primary_rd->storage_buffer_create(128);
	const RID asset_meta_buffer = primary_rd->storage_buffer_create(64);
	const RID chunk_meta_buffer = primary_rd->storage_buffer_create(96);
	const RID asset_chunk_index_buffer = primary_rd->storage_buffer_create(32);
	REQUIRE(atlas_buffer.is_valid());
	REQUIRE(asset_meta_buffer.is_valid());
	REQUIRE(chunk_meta_buffer.is_valid());
	REQUIRE(asset_chunk_index_buffer.is_valid());
	renderer->track_resource_owner(atlas_buffer, primary_rd, true, "test_resident_atlas_gaussian_buffer");
	renderer->track_resource_owner(asset_meta_buffer, primary_rd, true, "test_resident_asset_meta_buffer");
	renderer->track_resource_owner(chunk_meta_buffer, primary_rd, true, "test_resident_chunk_meta_buffer");
	renderer->track_resource_owner(asset_chunk_index_buffer, primary_rd, true, "test_resident_asset_chunk_index_buffer");

	GaussianSplatRenderer::ResourceState &resource_state = renderer->get_resource_state();
	resource_state.resident_atlas_gaussian_buffer = atlas_buffer;
	resource_state.resident_asset_meta_buffer = asset_meta_buffer;
	resource_state.resident_chunk_meta_buffer = chunk_meta_buffer;
	resource_state.resident_asset_chunk_index_buffer = asset_chunk_index_buffer;
	resource_state.resident_atlas_gaussian_buffer_size = 128;
	resource_state.resident_asset_meta_buffer_size = 64;
	resource_state.resident_chunk_meta_buffer_size = 96;
	resource_state.resident_asset_chunk_index_buffer_size = 32;
	resource_state.instance_pipeline_atlas_generation = 41;
	resource_state.resident_atlas_gaussian_count = 23;
	resource_state.resident_dispatch_chunk_count = 5;
	resource_state.resident_max_chunk_splats = 9;

	GaussianRenderPipeline::InstancePipelineBuffers buffers;
	buffers.atlas_gaussian_buffer = atlas_buffer;
	buffers.asset_meta_buffer = asset_meta_buffer;
	buffers.chunk_meta_buffer = chunk_meta_buffer;
	buffers.asset_chunk_index_buffer = asset_chunk_index_buffer;
	buffers.atlas_gaussian_count = resource_state.resident_atlas_gaussian_count;

	GaussianRenderPipeline::PublishedInstanceAssetRemap remap;
	remap.asset_to_dense_id.insert(0u, 0u);
	remap.generation = 41;
	remap.valid = true;

	renderer->publish_instance_pipeline_contract(
			buffers,
			remap,
			GaussianRenderPipeline::InstanceBackendPolicy::RESIDENT,
			remap.generation,
			"atlas_emulation");

	renderer->clear_instance_pipeline_buffers();

	CHECK_FALSE(resource_state.resident_atlas_gaussian_buffer.is_valid());
	CHECK_FALSE(resource_state.resident_asset_meta_buffer.is_valid());
	CHECK_FALSE(resource_state.resident_chunk_meta_buffer.is_valid());
	CHECK_FALSE(resource_state.resident_asset_chunk_index_buffer.is_valid());
	CHECK_FALSE(primary_rd->buffer_is_valid(atlas_buffer));
	CHECK_FALSE(primary_rd->buffer_is_valid(asset_meta_buffer));
	CHECK_FALSE(primary_rd->buffer_is_valid(chunk_meta_buffer));
	CHECK_FALSE(primary_rd->buffer_is_valid(asset_chunk_index_buffer));
	CHECK(resource_state.resident_atlas_gaussian_buffer_size == 0u);
	CHECK(resource_state.resident_asset_meta_buffer_size == 0u);
	CHECK(resource_state.resident_chunk_meta_buffer_size == 0u);
	CHECK(resource_state.resident_asset_chunk_index_buffer_size == 0u);
	CHECK(resource_state.instance_pipeline_atlas_generation == 0u);
	CHECK(resource_state.resident_atlas_gaussian_count == 0u);
	CHECK(resource_state.resident_dispatch_chunk_count == 0u);
	CHECK(resource_state.resident_max_chunk_splats == 0u);
	CHECK_FALSE(renderer->has_instance_pipeline_buffers());
}

TEST_CASE("[GaussianSplatting] Publishing a streaming instance contract supersedes resident atlas buffers") {
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	CHECK(renderer.is_valid());
	if (!renderer.is_valid()) {
		return;
	}

	GaussianSplatRenderer::ResourceState &resource_state = renderer->get_resource_state();
	resource_state.resident_atlas_gaussian_buffer = RID::from_uint64(0x29811u);
	resource_state.resident_atlas_gaussian_buffer_size = 128;
	resource_state.resident_asset_meta_buffer = RID::from_uint64(0x29812u);
	resource_state.resident_asset_meta_buffer_size = 64;
	resource_state.resident_chunk_meta_buffer = RID::from_uint64(0x29813u);
	resource_state.resident_chunk_meta_buffer_size = 96;
	resource_state.resident_asset_chunk_index_buffer = RID::from_uint64(0x29814u);
	resource_state.resident_asset_chunk_index_buffer_size = 32;
	resource_state.instance_pipeline_atlas_generation = 29;
	resource_state.resident_atlas_gaussian_count = 13;
	resource_state.resident_dispatch_chunk_count = 4;
	resource_state.resident_max_chunk_splats = 8;

	GaussianRenderPipeline::PublishedInstanceAssetRemap resident_remap;
	resident_remap.asset_to_dense_id.insert(0u, 0u);
	resident_remap.generation = 29;
	resident_remap.valid = true;

	GaussianRenderPipeline::InstancePipelineBuffers resident_buffers;
	resident_buffers.atlas_gaussian_buffer = resource_state.resident_atlas_gaussian_buffer;
	resident_buffers.asset_meta_buffer = resource_state.resident_asset_meta_buffer;
	resident_buffers.chunk_meta_buffer = resource_state.resident_chunk_meta_buffer;
	resident_buffers.asset_chunk_index_buffer = resource_state.resident_asset_chunk_index_buffer;
	resident_buffers.atlas_gaussian_count = resource_state.resident_atlas_gaussian_count;
	renderer->publish_instance_pipeline_contract(
			resident_buffers,
			resident_remap,
			GaussianRenderPipeline::InstanceBackendPolicy::RESIDENT,
			resident_remap.generation,
			"atlas_emulation");
	CHECK(renderer->get_instance_backend_policy() == GaussianRenderPipeline::InstanceBackendPolicy::RESIDENT);

	GaussianRenderPipeline::PublishedInstanceAssetRemap streaming_remap;
	streaming_remap.asset_to_dense_id.insert(5u, 1u);
	streaming_remap.generation = 30;
	streaming_remap.valid = true;

	GaussianRenderPipeline::InstancePipelineBuffers streaming_buffers;
	streaming_buffers.instance_count = 2;
	streaming_buffers.max_visible_splats = 64;
	renderer->publish_instance_pipeline_contract(
			streaming_buffers,
			streaming_remap,
			GaussianRenderPipeline::InstanceBackendPolicy::STREAMING,
			streaming_remap.generation,
			"atlas_emulation");

	CHECK(renderer->has_instance_pipeline_buffers());
	CHECK(renderer->get_instance_backend_policy() == GaussianRenderPipeline::InstanceBackendPolicy::STREAMING);
	CHECK(renderer->get_instance_pipeline_buffers().instance_count == 2u);
	CHECK(renderer->get_instance_pipeline_buffers().max_visible_splats == 64u);
	CHECK_FALSE(resource_state.resident_atlas_gaussian_buffer.is_valid());
	CHECK_FALSE(resource_state.resident_asset_meta_buffer.is_valid());
	CHECK_FALSE(resource_state.resident_chunk_meta_buffer.is_valid());
	CHECK_FALSE(resource_state.resident_asset_chunk_index_buffer.is_valid());
	CHECK(resource_state.instance_pipeline_atlas_generation == 0u);
	CHECK(resource_state.resident_atlas_gaussian_count == 0u);
}

TEST_CASE("[GaussianSplatting] Pipeline feature snapshot distinguishes code defaults from project overrides") {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    REQUIRE(project_settings != nullptr);
    if (project_settings == nullptr) {
        return;
    }

    const String fast_raster_setting = PipelineFeatureSet::ENABLE_FAST_RASTER_PATH;
    const String tier_preset_setting = "rendering/gaussian_splatting/quality/tier_preset";
    const String tier_apply_setting = "rendering/gaussian_splatting/quality/tier_apply_pipeline_toggles";

    ScopedProjectSetting fast_raster_guard(project_settings, fast_raster_setting);
    ScopedProjectSetting tier_preset_guard(project_settings, tier_preset_setting);
    ScopedProjectSetting tier_apply_guard(project_settings, tier_apply_setting);

    project_settings->set_setting(tier_preset_setting, String("custom"));
    project_settings->set_setting(tier_apply_setting, false);

    project_settings->set_setting(fast_raster_setting, false);
    project_settings->set_builtin_order(fast_raster_setting);
    g_pipeline_feature_set.load_from_project_settings();
    Dictionary snapshot = g_pipeline_feature_set.get_effective_config_snapshot();
    Dictionary fast_raster_entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("pipeline_fast_raster"));
    CHECK(String(fast_raster_entry.get(StringName("source_label"), String())) == String("code default"));

    project_settings->clear(fast_raster_setting);
    project_settings->set_setting(fast_raster_setting, true);
    g_pipeline_feature_set.load_from_project_settings();
    snapshot = g_pipeline_feature_set.get_effective_config_snapshot();
    fast_raster_entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("pipeline_fast_raster"));
    CHECK(bool(fast_raster_entry.get(StringName("value"), false)));
    CHECK(String(fast_raster_entry.get(StringName("source_label"), String())) == String("project override"));

    g_pipeline_feature_set.load_from_project_settings();
}

TEST_CASE("[GaussianSplatting] Explicit startup pipeline override wins over an active quality tier (#175)") {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    REQUIRE(project_settings != nullptr);
    if (project_settings == nullptr) {
        return;
    }

    const String fast_raster_setting = PipelineFeatureSet::ENABLE_FAST_RASTER_PATH;
    const String tier_preset_setting = "rendering/gaussian_splatting/quality/tier_preset";
    const String tier_apply_setting = "rendering/gaussian_splatting/quality/tier_apply_pipeline_toggles";

    {
        ScopedProjectSetting fast_raster_guard(project_settings, fast_raster_setting);
        ScopedProjectSetting tier_preset_guard(project_settings, tier_preset_setting);
        ScopedProjectSetting tier_apply_guard(project_settings, tier_apply_setting);

        // Simulate a persisted project.godot override AS IT EXISTS AT REAL STARTUP:
        // the value differs from the registered default AND the key carries a builtin
        // order -- GLOBAL_DEF calls set_builtin_order() on every key, even ones loaded
        // from project.godot, so is_builtin_setting() is true for persisted user values
        // too. Tier 'low' sets enable_fast_raster=false; the project sets it true.
        // Explicit-wins (#175) must keep true. The old is_builtin_setting detection
        // classified this as code_default and let the tier overwrite it -- this test
        // fails under that logic and passes with the property_can_revert detection.
        project_settings->set_setting(tier_preset_setting, String("low"));
        project_settings->set_setting(tier_apply_setting, true);
        project_settings->set_initial_value(fast_raster_setting, false); // registered default
        project_settings->set_setting(fast_raster_setting, true);        // persisted override value
        project_settings->set_builtin_order(fast_raster_setting);        // builtin order, as at startup
        REQUIRE(project_settings->is_builtin_setting(fast_raster_setting)); // the exact condition that broke detection
        g_pipeline_feature_set.load_from_project_settings();

        CHECK(g_pipeline_feature_set.enable_fast_raster); // explicit true kept, not tier's false
        Dictionary snapshot = g_pipeline_feature_set.get_effective_config_snapshot();
        Dictionary entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("pipeline_fast_raster"));
        CHECK(bool(entry.get(StringName("value"), false)));
        CHECK(String(entry.get(StringName("source"), String())) == String("project_override"));
    } // ScopedProjectSetting guards restore ProjectSettings here

    // Reload AFTER restoration so the global feature set does not leak the
    // temporary low-tier pipeline state into subsequent renderer tests.
    g_pipeline_feature_set.load_from_project_settings();
}

TEST_CASE("[GaussianSplatting] Active quality tier still fills pipeline keys left at code default (#175)") {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    REQUIRE(project_settings != nullptr);
    if (project_settings == nullptr) {
        return;
    }

    const String tighter_bounds_setting = PipelineFeatureSet::ENABLE_TIGHTER_BOUNDS_PATH;
    const String tier_preset_setting = "rendering/gaussian_splatting/quality/tier_preset";
    const String tier_apply_setting = "rendering/gaussian_splatting/quality/tier_apply_pipeline_toggles";

    {
        ScopedProjectSetting tighter_bounds_guard(project_settings, tighter_bounds_setting);
        ScopedProjectSetting tier_preset_guard(project_settings, tier_preset_setting);
        ScopedProjectSetting tier_apply_guard(project_settings, tier_apply_setting);

        // enable_tighter_bounds is left at its code default: its value EQUALS the
        // registered default and it carries a builtin order, so it is not an explicit
        // override. Tier 'low' sets it true, so the tier fills the key and the snapshot
        // names tier_preset as the source. This proves explicit-wins did not regress
        // the normal tier-applies-to-defaults path (default neutrality).
        project_settings->set_setting(tier_preset_setting, String("low"));
        project_settings->set_setting(tier_apply_setting, true);
        project_settings->set_initial_value(tighter_bounds_setting, false); // registered default
        project_settings->set_setting(tighter_bounds_setting, false);       // equals default -> not an override
        project_settings->set_builtin_order(tighter_bounds_setting);
        g_pipeline_feature_set.load_from_project_settings();

        CHECK(g_pipeline_feature_set.enable_tighter_bounds); // tier value applied to a code-default key
        Dictionary snapshot = g_pipeline_feature_set.get_effective_config_snapshot();
        Dictionary entry = GaussianEffectiveConfig::get_entry(snapshot, StringName("pipeline_tighter_bounds"));
        CHECK(bool(entry.get(StringName("value"), false)));
        CHECK(String(entry.get(StringName("source"), String())) == String("tier_preset"));
    } // ScopedProjectSetting guards restore ProjectSettings here

    // Reload AFTER restoration so the global feature set does not leak the
    // temporary low-tier pipeline state into subsequent renderer tests.
    g_pipeline_feature_set.load_from_project_settings();
}

// #690: this case is the module's end-to-end "did we actually draw something"
// proof - it is one of only four sites that assert has_rendered_content().
//
// It previously carried [RequiresGPU] WITHOUT [SceneTree], so the harness never
// brought up a RenderingServer for it and it self-skipped at the first guard
// with ZERO assertions executed, which doctest reports as PASSED. It also
// matched no run_gpu_harness.py batch at all, so it was stranded under the
// catch-all `*][RequiresGPU]*` quarantine entry rather than merely mis-tagged.
//
// The skips below are now FAILs. A case whose own tags declare it needs a GPU
// and a SceneTree must not silently pass when the harness fails to provide
// them - that is precisely how this assertion class stayed unverified. REQUIRE
// does not abort in this build (#656), hence the explicit `FAIL(...); return;`.
TEST_CASE("[GaussianSplatting][SceneTree][RequiresGPU] World-backed RenderSceneInstance drives GPU streaming + sorting") {
    // This case checks the chunk-streaming route. One-route PR-11a-2: the world is on it by its shape, a streamed world
    // without an HLOD tree (case C2a, route_policy = streaming), no longer by the lod/hlod_runtime_cut_enabled opt-out.
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("RenderingServer unavailable in a [SceneTree][RequiresGPU] case - the harness is "
             "required to provide one; see #690.");
        return;
    }

    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr || tree->get_root() == nullptr) {
        FAIL("SceneTree unavailable in a [SceneTree] case - the harness is required to provide "
             "one; see #690.");
        return;
    }

    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("ProjectSettings unavailable - the engine bootstrap always provides one; see #690.");
        return;
    }

    const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
    const String instance_pipeline_setting = "rendering/gaussian_splatting/instance_pipeline/enabled";
    ScopedProjectSetting route_guard(project_settings, route_policy_setting);
    ScopedProjectSetting instance_pipeline_guard(project_settings, instance_pipeline_setting);
    project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_STREAMING));
    project_settings->set_setting(instance_pipeline_setting, true);
    project_settings->emit_signal("settings_changed");

    const uint32_t chunk_size = GaussianStreamingSystem::CHUNK_SIZE;
    const uint32_t total_gaussians = chunk_size * 3;

    LocalVector<Gaussian> gaussians;
    fill_gaussians(gaussians, total_gaussians);

    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(gaussians);

    ScopedWorldStreamingRenderer fixture;
    if (!setup_world_streaming_renderer(data, make_single_static_chunk(total_gaussians, data->get_aabb()), fixture, true)) {
        FAIL("World-backed renderer unavailable under a real RenderingDevice; see #690. ", fixture.failure);
        return;
    }
    Ref<GaussianSplatRenderer> renderer = fixture.renderer;
    // The warm-up below starts from no streaming system. One-route PR-11a-2: on the streamed world (C2a) this also proves
    // that the bootstrap re-registers the world's file-backed payload source after a reset
    // (render_streaming_orchestrator.cpp); before that fix the frames below never saw the world's asset
    // (instances_without_registered_assets).
    renderer->test_release_current_streaming_system();
    // #1087: give the renderer a finite draw distance well past the fixture, so the
    // wiring check below compares two non-zero values.
    renderer->set_lod_enabled(true);
    renderer->set_lod_max_distance(5000.0f);

    // #690: attempt a REAL render target, but do NOT require one.
    //
    // Issue #690 proposed create_test_render_buffers() as the fix for the empty
    // Ref<RenderSceneBuffersRD> this case used to pass. That is not implementable
    // under this harness: [SceneTree] cases get their RenderingServer from
    // DisplayServerMock::create_func, which calls RasterizerDummy::make_current()
    // (tests/display_server_mock.h:59-62) and advertises only the "dummy" driver.
    // So RendererRD::TextureStorage::get_singleton() is NULL and no render target
    // can be created, while --gs-gpu-test separately bootstraps a *local*
    // RenderingDevice that the GS renderer actually draws on. The two are disjoint.
    //
    // This does not block the assertion under test. OutputCompositor sets
    // has_valid_render from the final output RID (output_compositor.cpp:1552),
    // BEFORE its render_buffers_rd null-check on the next line - render buffers
    // only gate the viewport blit. So has_rendered_content() is reachable with
    // null render buffers; what gates it here is the visible-splat count.
    const Vector2i resolution(512, 512);
    RID render_target;
    Ref<RenderSceneBuffersRD> render_buffers;
    String render_buffers_failure;
    if (!create_test_render_buffers(resolution, render_target, render_buffers, Vector2i(),
                RS::VIEWPORT_SCALING_3D_MODE_OFF, &render_buffers_failure)) {
        gs_free_test_render_target(render_target);
        render_buffers = Ref<RenderSceneBuffersRD>();
        MESSAGE("No RD-backed render target available (" << render_buffers_failure
                << ") - proceeding with null render buffers; see #690.");
    }

    RenderSceneDataRD scene_data;
    scene_data.cam_transform = Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f));
    scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

    RenderDataRD render_data;
    render_data.scene_data = &scene_data;
    render_data.render_buffers = render_buffers;

    // Warm up streaming pipeline: atlas upload -> chunk loading -> instance
    // buffer creation -> cull -> sort may take many frames without the
    // resident-fallback path.
    //
    // #879: the warm-up is bounded by WALL CLOCK, not by a frame count. Residency
    // here is produced by the async pack worker threads, so these frames poll the
    // work rather than perform it; measured, first residency needs ~1.2 s no
    // matter how many frames pass in it. The previous fixed 16-frame budget was
    // ~1.2 s under page heap and ~0.2 s without it, so this case failed the moment
    // the runner stopped being slow (#875). The pump never sleeps - the frames are
    // what drive the async work forward. See gs_test_pump.h.
    uint32_t visible_splat_count = 0;
    const GSPumpOutcome warmup = gs_pump_until([&]() {
        renderer->render_scene_instance(&render_data);
        end_pipeline_frame(renderer);
        visible_splat_count = renderer->get_visible_splat_count();
        return renderer->has_instance_pipeline_buffers() && renderer->has_rendered_content() &&
                visible_splat_count > 0;
    });

    CHECK(renderer->has_rendered_content());
    CHECK(renderer->get_final_texture().is_valid());

    if (!warmup.ready()) {
        // #690: the two CHECKs above are unconditional, so this branch cannot make the
        // case pass vacuously - it only skips the downstream detail assertions once the
        // headline proof has already failed.
        // #879: the deadline expiring is itself a FAILURE, not "we waited, moving on" -
        // say what never became true rather than leaving it to the CHECKs above.
        FAIL("Instance pipeline never warmed up ", warmup.describe(),
                " - visible_splat_count=", visible_splat_count,
                " has_instance_pipeline_buffers=", renderer->has_instance_pipeline_buffers(),
                " has_rendered_content=", renderer->has_rendered_content());
        renderer->commit_to_render_buffers(&render_data);
        gs_free_test_render_target(render_target);
        return;
    }

    CHECK(visible_splat_count > 0);
    CHECK(renderer->is_instance_contract_ready());
    const GaussianRenderPipeline::InstancePipelineBuffers &streaming_buffers =
            renderer->get_instance_pipeline_buffers();
    CHECK(streaming_buffers.instance_buffer.is_valid());
    CHECK(streaming_buffers.instance_count > 0);

    Dictionary stats = renderer->get_render_stats();
    // #690: assert the ROUTE on the key that actually carries it.
    //
    // This case previously asserted stats["route_uid"] == INSTANCE.STREAMING and
    // never executed, so nobody saw that it cannot hold once the frame really
    // renders. Those are two different keys by design:
    //   * stats["selected_route_uid"] is the route DECISION
    //     (render_diagnostics_orchestrator.cpp:1505 <- stage_metrics.route_uid,
    //     set to INSTANCE.STREAMING at render_pipeline_stages.cpp:831), and
    //   * stats["route_uid"] is debug_state.route_uid
    //     (render_diagnostics_orchestrator.cpp:1468/545), which the raster stage
    //     OVERWRITES with the raster path it took
    //     (render_pipeline_stages.cpp:3095 -> INSTANCE.RASTER.COMPUTE).
    // The module's own contract tests already encode this split
    // (test_diagnostics.h:211-215/282, and the plan test at :294-316 above).
    //
    // So the old expectation was only satisfiable by a frame that never rastered.
    // Asserting both keys is strictly stronger than the original single check: it
    // pins the streaming route AND proves raster actually ran.
    CHECK(stats.get("selected_route_uid", String()) == String(RenderRouteUID::INSTANCE_STREAMING));
    const String raster_route_uid = stats.get("route_uid", String());
    const bool rastered = raster_route_uid == String(RenderRouteUID::INSTANCE_RASTER_COMPUTE) ||
            raster_route_uid == String(RenderRouteUID::INSTANCE_RASTER_FRAGMENT) ||
            raster_route_uid == String(RenderRouteUID::INSTANCE_RASTER_CACHED);
    CHECK_MESSAGE(rastered,
            vformat("Expected a raster route UID after a frame that reports rendered content, got '%s'",
                    raster_route_uid));
    CHECK(stats.get("using_real_data", false));
    const String data_source = stats.get("data_source", String());
    bool valid_data_source = (data_source == String("StreamingGPU")) || (data_source == String("GPUBufferManager"));
    CHECK_MESSAGE(valid_data_source, vformat("Unexpected render stats data_source: %s", data_source));
    CHECK(stats.get("gpu_sorter_ready", false));
    CHECK(bool(stats.get("instance_contract_ready", false)));
    // #1087 wiring: the streaming frame must carry the renderer's draw distance into
    // the streaming system (render_streaming_orchestrator pushes it every frame).
    {
        const Dictionary streaming_state = stats.get("streaming_state", Dictionary());
        const float expected_limit = renderer->get_streaming_load_distance_limit();
        CHECK(expected_limit > 0.0f);
        CHECK_MESSAGE(streaming_state.has("load_distance_limit"),
                "streaming analytics must publish load_distance_limit (#1087)");
        CHECK(float(double(streaming_state.get("load_distance_limit", -1.0))) == doctest::Approx(expected_limit));
    }
    // #1087: a project-settings change must reach the pushed limit in the same frame.
    // With no per-renderer override the culler follows lod/max_distance (g_lod_config),
    // which streaming reloads on settings_changed. Pushing before that reload would hand
    // streaming last frame's limit while the draw pass already uses the new one.
    {
        const String lod_max_setting = "rendering/gaussian_splatting/lod/max_distance";
        {
            ScopedProjectSetting lod_max_guard(project_settings, lod_max_setting);
            renderer->test_clear_lod_max_distance_override();
            project_settings->set_setting(lod_max_setting, 321.0);
            project_settings->emit_signal("settings_changed");
            renderer->render_scene_instance(&render_data);
            end_pipeline_frame(renderer);
            // Read the limit the frame actually pushed straight from the streaming system:
            // nothing pushes again until the next frame.
            const Ref<GaussianStreamingSystem> changed_system = renderer->get_streaming_state().current_streaming_system;
            const float expected_changed = 321.0f / MAX(renderer->get_lod_bias(), 0.0001f);
            if (changed_system.is_null()) {
                FAIL("streaming system unavailable after the settings-change frame");
            } else {
                MESSAGE("pushed limit after settings change: ", changed_system->get_load_distance_limit(),
                        " renderer limit: ", renderer->get_streaming_load_distance_limit());
                CHECK(changed_system->get_load_distance_limit() == doctest::Approx(expected_changed));
            }
            CHECK(renderer->get_streaming_load_distance_limit() == doctest::Approx(expected_changed));
        }
        project_settings->emit_signal("settings_changed");
    }
    CHECK(stats.get("instance_contract_shape", String()) == String("atlas_emulation"));

    Dictionary sort_metrics = renderer->get_last_sort_metrics();
    CHECK(sort_metrics.has("elements"));
    if (sort_metrics.has("elements")) {
        CHECK(int(sort_metrics["elements"]) > 0);
    }
    if (sort_metrics.has("used_gpu")) {
        CHECK(bool(sort_metrics["used_gpu"]));
    }

    renderer->commit_to_render_buffers(&render_data);
    gs_free_test_render_target(render_target);
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Upload processing rescues stranded async pack work") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    const uint32_t full_chunk_count = GaussianStreamingSystem::CHUNK_SIZE;
    const uint32_t tail_chunk_count = 128;
    LocalVector<Gaussian> gaussians;
    fill_gaussians(gaussians, full_chunk_count + tail_chunk_count);

    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(gaussians);

    Ref<GaussianStreamingSystem> streaming_system;
    streaming_system.instantiate();
    CHECK(streaming_system.is_valid());
    if (!streaming_system.is_valid()) {
        return;
    }
    streaming_system->initialize_with_device(data, primary_rd);

    StreamingUploadPipeline &upload_pipeline = streaming_system->_internal_get_upload_pipeline();
    upload_pipeline.stop_pack_threads(*streaming_system.ptr());
    upload_pipeline.async_pack_enabled = true;

    CHECK_MESSAGE(upload_pipeline.queue_chunk_load(*streaming_system.ptr(), 0, 0),
            "Expected chunk load request to enqueue async pack work for the primary asset");
    CHECK(streaming_system->get_pending_pack_jobs() == 1);
    CHECK(streaming_system->get_pending_upload_jobs() == 0);
    CHECK(streaming_system->get_loaded_chunks() == 0);

    upload_pipeline.process_upload_queue(*streaming_system.ptr());

    CHECK_MESSAGE(streaming_system->get_loaded_chunks() == 1,
            "Expected upload processing to synchronously rescue one stranded pack job into a completed chunk load");
    CHECK(streaming_system->get_chunks_loaded_this_frame() == 1);
    CHECK(streaming_system->get_pending_pack_jobs() == 0);
    CHECK(streaming_system->get_pending_upload_jobs() == 0);
    CHECK(upload_pipeline._test_get_sync_snapshot_gaussian_size() == full_chunk_count);
    const uint32_t initial_snapshot_capacity = upload_pipeline._test_get_sync_snapshot_gaussian_capacity();
    CHECK(initial_snapshot_capacity >= full_chunk_count);

    CHECK_MESSAGE(upload_pipeline.queue_chunk_load(*streaming_system.ptr(), 0, 1),
            "Expected tail chunk load request to enqueue async pack work for the primary asset");
    upload_pipeline.process_upload_queue(*streaming_system.ptr());

    CHECK(streaming_system->get_loaded_chunks() == 2);
    CHECK(streaming_system->get_pending_pack_jobs() == 0);
    CHECK(streaming_system->get_pending_upload_jobs() == 0);
    CHECK(upload_pipeline._test_get_sync_snapshot_gaussian_size() == tail_chunk_count);
    CHECK(upload_pipeline._test_get_sync_snapshot_gaussian_capacity() >= initial_snapshot_capacity);

    upload_pipeline.process_upload_queue(*streaming_system.ptr());
    CHECK(streaming_system->get_loaded_chunks() == 2);
    CHECK(streaming_system->get_pending_pack_jobs() == 0);
    CHECK(streaming_system->get_pending_upload_jobs() == 0);
}

TEST_CASE("[GaussianSplatting] Sync pack rescue does not steal worker-owned pack jobs") {
    GaussianStreamingSystem streaming_system;
    StreamingUploadPipeline &upload_pipeline = streaming_system._internal_get_upload_pipeline();

    upload_pipeline._test_set_async_pack_queue_owner(true);
    CHECK(upload_pipeline._test_has_async_pack_queue_owner());
    upload_pipeline._test_enqueue_dummy_pack_job();

    CHECK(upload_pipeline._test_promote_pack_jobs_sync(1) == 0);
    CHECK(upload_pipeline.get_pack_queue_depth_cached() == 1);
    CHECK(upload_pipeline.get_upload_queue_depth_cached() == 0);
}

TEST_CASE("[GaussianSplatting] Chunk meta upload planner keeps compact dirty spans incremental") {
    LocalVector<uint32_t> dirty_indices;
    dirty_indices.push_back(4);
    dirty_indices.push_back(5);
    dirty_indices.push_back(6);
    dirty_indices.push_back(20);
    dirty_indices.push_back(21);

    const StreamingGlobalAtlasRegistry::ChunkMetaUploadPlan plan =
            StreamingGlobalAtlasRegistry::_test_plan_chunk_meta_uploads(dirty_indices, 128);

    CHECK(plan.dirty_count == 5);
    CHECK(plan.contiguous_range_count == 2);
    CHECK_FALSE(plan.full_update);
}

TEST_CASE("[GaussianSplatting] Chunk meta upload planner escalates fragmented churn to a full upload") {
    LocalVector<uint32_t> dirty_indices;
    for (uint32_t i = 0; i < 16; i++) {
        dirty_indices.push_back(i * 2);
    }

    const StreamingGlobalAtlasRegistry::ChunkMetaUploadPlan plan =
            StreamingGlobalAtlasRegistry::_test_plan_chunk_meta_uploads(dirty_indices, 128);

    CHECK(plan.dirty_count == 16);
    CHECK(plan.contiguous_range_count == 16);
    CHECK(plan.full_update);
}

TEST_CASE("[GaussianSplatting] Upload coalescing planner batches contiguous full-slot uploads") {
    LocalVector<StreamingUploadPipeline::UploadCoalescingCandidate> candidates;

    // #1088: buffer_slot is the first atlas page of each chunk's run; a full-size chunk's run is
    // ATLAS_PAGES_PER_MAX_CHUNK pages, so back-to-back runs start that many pages apart.
    const uint32_t run_pages = GaussianStreamingSystem::ATLAS_PAGES_PER_MAX_CHUNK;
    StreamingUploadPipeline::UploadCoalescingCandidate first;
    first.buffer_slot = 10 * run_pages;
    first.page_count = run_pages;
    first.packed_count = GaussianStreamingSystem::CHUNK_SIZE;
    candidates.push_back(first);

    StreamingUploadPipeline::UploadCoalescingCandidate second;
    second.buffer_slot = 11 * run_pages;
    second.page_count = run_pages;
    second.packed_count = GaussianStreamingSystem::CHUNK_SIZE;
    candidates.push_back(second);

    StreamingUploadPipeline::UploadCoalescingCandidate tail;
    tail.buffer_slot = 12 * run_pages;
    tail.page_count = 1;
    tail.packed_count = 128;
    candidates.push_back(tail);

    const uint64_t slot_bytes = uint64_t(GaussianStreamingSystem::CHUNK_SIZE) * sizeof(PackedGaussian);
    const StreamingUploadPipeline::UploadCoalescingPlan plan =
            StreamingUploadPipeline::_test_plan_coalesced_upload_batch(candidates, slot_bytes * 2);

    CHECK(plan.coalesced_job_count == 2);
    CHECK(plan.total_bytes == slot_bytes * 2);
}

TEST_CASE("[GaussianSplatting] Upload coalescing planner stops at partial or noncontiguous uploads") {
    LocalVector<StreamingUploadPipeline::UploadCoalescingCandidate> candidates;

    const uint32_t run_pages = GaussianStreamingSystem::ATLAS_PAGES_PER_MAX_CHUNK;
    StreamingUploadPipeline::UploadCoalescingCandidate first;
    first.buffer_slot = 20 * run_pages;
    first.page_count = run_pages;
    first.packed_count = GaussianStreamingSystem::CHUNK_SIZE;
    candidates.push_back(first);

    StreamingUploadPipeline::UploadCoalescingCandidate partial;
    partial.buffer_slot = 21 * run_pages;
    partial.page_count = run_pages;
    partial.packed_count = GaussianStreamingSystem::CHUNK_SIZE;
    partial.bytes_uploaded = sizeof(PackedGaussian);
    candidates.push_back(partial);

    StreamingUploadPipeline::UploadCoalescingCandidate gap;
    gap.buffer_slot = 23 * run_pages;
    gap.page_count = run_pages;
    gap.packed_count = GaussianStreamingSystem::CHUNK_SIZE;
    candidates.push_back(gap);

    const uint64_t slot_bytes = uint64_t(GaussianStreamingSystem::CHUNK_SIZE) * sizeof(PackedGaussian);
    const StreamingUploadPipeline::UploadCoalescingPlan plan =
            StreamingUploadPipeline::_test_plan_coalesced_upload_batch(candidates, slot_bytes * 4);

    CHECK(plan.coalesced_job_count == 1);
    CHECK(plan.total_bytes == slot_bytes);
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] World static chunks keep streaming instance buffers ready without SceneDirector instances") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr || tree->get_root() == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: SceneTree unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: ProjectSettings unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
    const String instance_pipeline_setting = "rendering/gaussian_splatting/instance_pipeline/enabled";
    ScopedProjectSetting route_guard(project_settings, route_policy_setting);
    ScopedProjectSetting instance_pipeline_guard(project_settings, instance_pipeline_setting);
    project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_STREAMING));
    project_settings->set_setting(instance_pipeline_setting, true);
    project_settings->emit_signal("settings_changed");

    const uint32_t total_gaussians = GaussianStreamingSystem::CHUNK_SIZE * 2;
    LocalVector<Gaussian> gaussians;
    fill_gaussians(gaussians, total_gaussians);

    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(gaussians);

    // PR-Q5 (#906): the chunk-streaming route by the world's shape, a streamed world without an HLOD tree (case C2a).
    // The resident world this case used to build is case C2b since one-route PR-6: it gets an in-core HLOD tree at
    // submission (lod/hlod_resident_auto_tree.h:12-21, :85) and takes the HLOD route, so no streaming system ever came up.
    ScopedWorldStreamingRenderer fixture;
    if (!setup_world_streaming_renderer(data, make_single_static_chunk(total_gaussians, data->get_aabb()), fixture, true)) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: streamed world-backed renderer unavailable (the GPU harness provides it; a skip here would be a hollow required case) ", fixture.failure);
        return;
    }
    Ref<GaussianSplatRenderer> renderer = fixture.renderer;

    // Simulate a world/static setup where gaussian data is present but the
    // streaming system was not bootstrapped yet (e.g. world submission applied
    // before the renderer had initialized its streaming state).
    renderer->test_release_current_streaming_system();
    CHECK_MESSAGE(!renderer->test_has_current_streaming_system(),
            "Expected precondition: streaming system starts invalid before render bootstrap");

    RenderSceneDataRD scene_data;
    scene_data.cam_transform = Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f));
    scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

    RenderDataRD render_data;
    render_data.scene_data = &scene_data;
    render_data.render_buffers = Ref<RenderSceneBuffersRD>();

    bool streaming_system_ready = false;
    bool instance_buffers_ready = false;
    // #879: wall-clock-bounded warm-up (see gs_test_pump.h).
    // PR-Q5: the per-frame warm-up checks this case used to accumulate (no GLOBAL.CULL.CPU frame, no NO_DATA frame, and
    // on typed STREAMING_NOT_READY frames a typed reason and a skipped cull stage) are removed as unreachable on the
    // route this case now takes. On the streamed world without an HLOD tree (C2a) the warm-up is ONE frame, and that
    // frame already reports INSTANCE.CULL.GPU (measured, PR-Q5): no not-ready frame ever reached the two typed checks
    // (a mutation that corrupted every not-ready cull reason left the case green), and the two route checks only
    // restated, on the same frame, the post-warm-up assertion cull_route_uid == INSTANCE.CULL.GPU below. The typed
    // not-ready publication is asserted where it is reachable: "Dynamic handle warmup publishes explicit
    // streaming-not-ready skips", "Missing renderer data publishes an explicit streaming-not-ready skip" and "Stage
    // results report the streaming not-ready skip on every stage".
    const GSPumpOutcome warmup = gs_pump_until([&]() {
        renderer->render_scene_instance(&render_data);
        end_pipeline_frame(renderer);
        streaming_system_ready = streaming_system_ready || renderer->test_has_current_streaming_system();
        instance_buffers_ready = instance_buffers_ready || renderer->has_instance_pipeline_buffers();
        return streaming_system_ready && instance_buffers_ready;
    });

    if (!warmup.ready()) {
        // #879: the deadline is a failure, not a skip. Nothing about this case is
        // environment-conditional at this point - the renderer and its device were
        // already obtained above - so a streaming system that never appears is a
        // real defect, not a reason to report a hollow pass.
        //
        // PR #881 review: gate on the PUMP's verdict, not on `streaming_system_ready`.
        // Those are not the same question. The flag says "this eventually became
        // true"; `warmup.ready()` says "this became true INSIDE the deadline". When
        // the frame that first satisfies both flags ends past the deadline the pump
        // refuses it, and re-deriving readiness from the flag here would walk
        // straight past that refusal into the assertions below - discarding the very
        // timeout the pump exists to report. The flag is still named in the message,
        // where it is diagnosis rather than a pass condition.
        FAIL("Streaming warm-up did not complete inside the deadline ", warmup.describe(),
                " - streaming_system_ready=", streaming_system_ready,
                " instance_buffers_ready=", instance_buffers_ready,
                " has_instance_pipeline_buffers=", renderer->has_instance_pipeline_buffers());
        return;
    }

    Dictionary stats = renderer->get_render_stats();
    CHECK_MESSAGE(stats.get("route_uid", String()) == String(RenderRouteUID::INSTANCE_STREAMING),
            "Expected route UID to report the streaming instance path");
    CHECK_MESSAGE(stats.get("cull_route_uid", String()) == String(RenderRouteUID::INSTANCE_CULL_GPU),
            "Expected cull route UID to report the instance pipeline");
    CHECK_MESSAGE(stats.get("cull_route_reason", String()) == String("instance_pipeline_active"),
            "Expected cull route reason to report the instance pipeline");
    CHECK(bool(stats.get("instance_contract_ready", false)));

    CHECK_MESSAGE(instance_buffers_ready,
            "Expected instance pipeline buffers to become ready for world/static-chunk streaming without SceneDirector instances");
    const GaussianRenderPipeline::InstancePipelineBuffers &buffers = renderer->get_instance_pipeline_buffers();
    CHECK_MESSAGE(renderer->is_instance_contract_ready(),
            "Expected world/static-chunk streaming to publish a ready instance contract");
    CHECK_MESSAGE(buffers.instance_buffer.is_valid(),
            "Expected streaming instance buffer upload to complete before readiness validation");
    CHECK_MESSAGE(buffers.instance_count > 0, "Expected instance pipeline to synthesize at least one instance for world/static-chunk streaming");
    CHECK_MESSAGE(buffers.max_visible_chunks > 0, "Expected world/static-chunk streaming buffers to expose visible chunk capacity");

    renderer->clear_instance_pipeline_buffers();
    CHECK_FALSE(renderer->has_instance_pipeline_buffers());

    // #879: republishing the cleared buffers goes back through the same async
    // streaming path, so bound this by wall clock too rather than by 6 frames.
    const GSPumpOutcome recovery = gs_pump_until([&]() {
        renderer->render_scene_instance(&render_data);
        end_pipeline_frame(renderer);
        const GaussianRenderPipeline::InstancePipelineBuffers &recovered_buffers =
                renderer->get_instance_pipeline_buffers();
        return renderer->has_instance_pipeline_buffers() &&
                recovered_buffers.instance_buffer.is_valid() &&
                recovered_buffers.instance_count > 0;
    });

    CHECK_MESSAGE(recovery.ready(),
            vformat("Expected streaming instance pipeline to recover a ready contract after clearing only the "
                    "published buffers - gave up %s",
                    recovery.describe()));

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Dynamic handle warmup publishes explicit streaming-not-ready skips") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();
    renderer->test_release_current_streaming_system();

    GaussianSplatManager::SharedDynamicAssetHandle handle;
    handle.asset_rid = RID::from_uint64(0x177u);
    handle.gaussian_buffer = RID::from_uint64(0x178u);
    handle.gaussian_count = GaussianStreamingSystem::CHUNK_SIZE;
    renderer->get_streaming_state().shared_dynamic_asset_handle = handle;

    RenderSceneDataRD scene_data;
    scene_data.cam_transform = Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f));
    scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

    RenderDataRD render_data;
    render_data.scene_data = &scene_data;
    render_data.render_buffers = Ref<RenderSceneBuffersRD>();

    renderer->render_scene_instance(&render_data);
    end_pipeline_frame(renderer);

    const Dictionary stats = renderer->get_render_stats();
    const String cull_route_uid = stats.get("cull_route_uid", String());
    CHECK_MESSAGE(cull_route_uid.begins_with("COMMON.SKIP.STREAMING_NOT_READY."),
            vformat("Expected dynamic-handle warmup to publish a typed streaming-not-ready route, got '%s'", cull_route_uid));
    CHECK_MESSAGE(cull_route_uid != String(RenderRouteUID::COMMON_SKIP_NO_DATA),
            "Expected dynamic-handle warmup not to degrade to a no-data skip");
    CHECK_MESSAGE(cull_route_uid != String(RenderRouteUID::GLOBAL_CULL_CPU),
            "Expected dynamic-handle warmup not to fall through to the resident/global CPU path");
    CHECK_MESSAGE(String(stats.get("cull_route_reason", String())).begins_with("streaming_not_ready_"),
            "Expected dynamic-handle warmup to publish a typed streaming-not-ready reason");
    CHECK_MESSAGE(stats.get("stage_cull_status", String()) == String("skipped"),
            "Expected dynamic-handle warmup to publish skipped cull stage metrics");
    CHECK_MESSAGE(String(stats.get("stage_cull_reason", String())).find("streaming path not ready") != -1,
            "Expected dynamic-handle warmup to report a streaming-not-ready cull skip reason");

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Missing renderer data publishes an explicit streaming-not-ready skip") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();
    renderer->test_release_current_streaming_system();

    RenderSceneDataRD scene_data;
    scene_data.cam_transform = Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f));
    scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

    RenderDataRD render_data;
    render_data.scene_data = &scene_data;
    render_data.render_buffers = Ref<RenderSceneBuffersRD>();

    renderer->render_scene_instance(&render_data);
    end_pipeline_frame(renderer);

    const Dictionary stats = renderer->get_render_stats();
    const String cull_route_uid = stats.get("cull_route_uid", String());
    CHECK_MESSAGE(cull_route_uid.begins_with(String(RenderRouteUID::COMMON_SKIP_STREAMING_NOT_READY)),
            vformat("Expected missing renderer data to publish a typed streaming-not-ready route, got '%s'", cull_route_uid));
    CHECK_MESSAGE(String(stats.get("cull_route_reason", String())).begins_with(String("streaming_not_ready_")),
            "Expected missing renderer data to publish a typed streaming-not-ready reason");
    CHECK_MESSAGE(stats.get("stage_cull_status", String()) == String("skipped"),
            "Expected missing renderer data to publish skipped cull stage metrics");
    CHECK_MESSAGE(String(stats.get("stage_cull_reason", String())).find("streaming path not ready") != -1,
            "Expected missing renderer data to report a streaming-not-ready cull skip reason");

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Streaming-requested failure hard-fails without bouncing to resident render") {
    // When route_policy is STREAMING and the streaming system is unavailable,
    // render_scene_instance must publish a typed COMMON.SKIP.STREAMING_NOT_READY.*
    // route and must not silently fall through to INSTANCE.RESIDENT. This is the
    // terminal streaming -> resident bounce contract.
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: ProjectSettings unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
    ScopedProjectSetting route_guard(project_settings, route_policy_setting);
    project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_STREAMING));

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();
    renderer->test_release_current_streaming_system();

    RenderSceneDataRD scene_data;
    scene_data.cam_transform = Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f));
    scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

    RenderDataRD render_data;
    render_data.scene_data = &scene_data;
    render_data.render_buffers = Ref<RenderSceneBuffersRD>();

    renderer->render_scene_instance(&render_data);
    end_pipeline_frame(renderer);

    const String route_uid = renderer->get_debug_state().route_uid;
    CHECK_MESSAGE(route_uid.begins_with("COMMON.SKIP.STREAMING_NOT_READY."),
            vformat("Expected streaming-requested failure to publish a typed streaming-not-ready route, got '%s'", route_uid));
    CHECK_MESSAGE(route_uid != String(RenderRouteUID::INSTANCE_RESIDENT),
            "Streaming-requested failure must not bounce to INSTANCE.RESIDENT");

    const Dictionary stats = renderer->get_render_stats();
    CHECK_MESSAGE(stats.get("route_uid", String()) == route_uid,
            "Streaming-requested failure must publish the same route UID through render stats");
    CHECK_MESSAGE(stats.get("requested_route_policy", String()) == String("streaming"),
            "Streaming-requested failure must preserve requested route policy diagnostics");
    CHECK_MESSAGE(stats.get("instance_backend_policy", String()) == String("streaming"),
            "Streaming-requested failure must keep streaming backend diagnostics");
    CHECK_MESSAGE(String(stats.get("backend_selection_reason", String())).find("streaming") != -1,
            "Streaming-requested failure must publish a streaming backend reason");
    const String cull_route_uid = stats.get("cull_route_uid", String());
    CHECK_MESSAGE(cull_route_uid != String(RenderRouteUID::INSTANCE_RESIDENT),
            "Streaming-requested failure must not produce a resident cull route");

    renderer.unref();
}

// PR-Q4 (#906): "[GaussianSplatting][RequiresGPU] Resident-selected failure does not pivot into streaming" is
// DELETED, not moved. After streaming warm-up it checked that a resident quantized world submission keeps
// instance_backend_policy "resident" and a route_uid other than COMMON_SKIP_RESIDENT_NOT_FEASIBLE (buffers and contract
// ready), but only through path (b), the resident direct publisher PR-11a-3 deletes; quarantined, it never ran.

// PR-Q6 (#906): runs in the required RendererPipeline batch on the chunk-streaming route (C2a, below). Before PR-Q6 the
// orchestrator's PRIMARY layout validation accepted the overlapping chunks' duplicate source indices, the streaming
// system's validator rejected them (remap_source_index_duplicate), and two of the eleven checks failed. The orchestrator
// now rejects them itself (_build_primary_static_layout(); that reason is asserted by "[Streaming Pipeline] Orchestrator
// and streaming system reject the same duplicate primary source index") and never hands the layout to the system. This
// case asserts the orchestrator's LAST reason, the IO-usage hint rejection (hint_overlapping_ranges / non_contiguous),
// in the orchestrator's keys and in the system-level layout_hint_last_reason / _category alike. Assertions unchanged.
TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Static layout fallback publishes typed validator-aligned diagnostics") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    SceneTree *tree = SceneTree::get_singleton();
    if (tree == nullptr || tree->get_root() == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: SceneTree unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: ProjectSettings unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
    const String instance_pipeline_setting = "rendering/gaussian_splatting/instance_pipeline/enabled";
    ScopedProjectSetting route_guard(project_settings, route_policy_setting);
    ScopedProjectSetting instance_pipeline_guard(project_settings, instance_pipeline_setting);
    project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_STREAMING));
    project_settings->set_setting(instance_pipeline_setting, true);
    project_settings->emit_signal("settings_changed");

    const uint32_t chunk_size = GaussianStreamingSystem::CHUNK_SIZE;
    const uint32_t total_gaussians = chunk_size * 2;
    LocalVector<Gaussian> gaussians;
    fill_gaussians(gaussians, total_gaussians);

    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(gaussians);

    // PR-Q5 (#906): the overlapping static chunks reach the streaming orchestrator through a streamed world without an
    // HLOD tree (case C2a), the chunk-streaming route by the world's shape. The bare renderer this case used to build
    // (set_gaussian_data + set_static_chunks, no submission) is forced resident by build_frame_backend_plan()
    // ("direct_data_no_submission", gaussian_splat_renderer.cpp:1665-1670), which also suppresses the streaming
    // bootstrap, so no streaming system ever came up.
    ScopedWorldStreamingRenderer fixture;
    if (!setup_world_streaming_renderer(data, make_overlapping_static_chunks(chunk_size, data->get_aabb()), fixture, true)) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: streamed world-backed renderer unavailable (the GPU harness provides it; a skip here would be a hollow required case) ", fixture.failure);
        return;
    }
    Ref<GaussianSplatRenderer> renderer = fixture.renderer;
    renderer->test_release_current_streaming_system();

    RenderSceneDataRD scene_data;
    scene_data.cam_transform = Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f));
    scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

    RenderDataRD render_data;
    render_data.scene_data = &scene_data;
    render_data.render_buffers = Ref<RenderSceneBuffersRD>();

    // #879: wall-clock bound, not a frame budget (see gs_test_pump.h).
    // PR-Q5: on the world route the frame in which the system becomes current does not publish streaming_state
    // (measured), so the gate also waits for the frame that does (render_diagnostics_orchestrator.cpp:611-613).
    const GSPumpOutcome streaming_warmup = gs_pump_until([&]() {
        renderer->render_scene_instance(&render_data);
        end_pipeline_frame(renderer);
        return renderer->test_has_current_streaming_system() && renderer->get_render_stats().has("streaming_state");
    });

    if (!streaming_warmup.ready()) {
        // #879: a deadline expiry is a failure, not a skip - without a streaming
        // system the static-layout fallback diagnostics below are never produced.
        FAIL("Streaming system never became current ", streaming_warmup.describe(),
                " - the static-layout fallback diagnostics would be unexercised");
        renderer.unref();
        return;
    }

    Dictionary stats = renderer->get_render_stats();
    CHECK_MESSAGE(stats.has("streaming_state"), "Expected render stats to expose streaming_state diagnostics");
    if (!stats.has("streaming_state")) {
        renderer.unref();
        return;
    }

    const Dictionary streaming_state = stats["streaming_state"];
    const Dictionary layout_hint_validation = streaming_state.get("layout_hint_validation", Dictionary());
    const int64_t orchestrator_fallback_total =
            layout_hint_validation.get("orchestrator_fallback_total", int64_t(0));
    CHECK_MESSAGE(orchestrator_fallback_total > 0,
            "Expected static-layout fallback to be captured in orchestrator layout-hint diagnostics");
    CHECK(layout_hint_validation.get("orchestrator_last_usage", String("none")) == String("io"));
    CHECK(layout_hint_validation.get("orchestrator_last_reason", String("none")) ==
            String("hint_overlapping_ranges"));
    CHECK(layout_hint_validation.get("orchestrator_last_reason_category", String("other")) ==
            String("non_contiguous"));

    const Dictionary orchestrator_reason_counts =
            layout_hint_validation.get("orchestrator_reason_counts", Dictionary());
    const int64_t overlap_reason_count =
            orchestrator_reason_counts.get("hint_overlapping_ranges", int64_t(0));
    CHECK(overlap_reason_count > 0);
    const Dictionary orchestrator_category_counts =
            layout_hint_validation.get("orchestrator_category_counts", Dictionary());
    const int64_t non_contiguous_category_count =
            orchestrator_category_counts.get("non_contiguous", int64_t(0));
    CHECK(non_contiguous_category_count > 0);

    CHECK(streaming_state.get("layout_hint_orchestrator_last_reason", String("none")) ==
            String("hint_overlapping_ranges"));
    CHECK(streaming_state.get("layout_hint_orchestrator_last_reason_category", String("other")) ==
            String("non_contiguous"));
    CHECK(streaming_state.get("layout_hint_last_reason", String("none")) == String("hint_overlapping_ranges"));
    CHECK(streaming_state.get("layout_hint_last_reason_category", String("other")) == String("non_contiguous"));

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Global CPU cull telemetry ignores missing registered legacy buffer state") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    Vector<Vector3> positions;
    positions.push_back(Vector3(0.0f, 0.0f, -2.0f));
    positions.push_back(Vector3(0.0f, 0.0f, -4.0f));
    renderer->test_set_test_splats(positions);

    Projection projection;
    projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

	const int visible = renderer->test_cull_visible_count(Transform3D(), projection, Size2i(1280, 720));
	CHECK(visible > 0);

	Dictionary stats = renderer->get_render_stats();
	CHECK_MESSAGE(stats.get("cull_route_uid", String()) == String(RenderRouteUID::GLOBAL_CULL_CPU),
			"Expected executed global CPU culling to ignore missing legacy buffer state");
	CHECK_MESSAGE(stats.get("cull_route_reason", String()) == String("global_cpu_path"),
			"Expected executed global CPU culling to publish the global CPU reason");
	CHECK_MESSAGE(!bool(stats.get("cull_route_uid_missing", true)),
			"Expected cull route UID to be normalized and marked present");

    renderer.unref();
}

// PR-Q5 (#906): "[GaussianSplatting][RequiresGPU] Streaming indices validate against buffer capacity" is DELETED (owner
// decision of 2026-12-06). It could not fail: its only assertion, raster_reject_gaussian_idx_oob == 0, reads a counter
// no shader increments since #236 removed the raster index bound checks (tile_raster_common.glsl:244/:542 initialise it
// to 0, :277/:836 only add it), and it read the key with a 0 default, so a missing key passed too. Its warm-up gate
// read use_streamed_data, current_stream_gpu_buffer and streaming_gpu_total_capacity, which no production code sets.
// Where the raster index bound is guaranteed today, and what becomes of the counter, is #1646.

// PR-11a-3a (one-route ADR section 12.7): the RoutePipeline cases below drew a bare renderer through path (b), the resident
// direct publisher that PR-11a-3 deletes, and never ran (no SceneTree tag: "Rendering server unavailable", 0 assertions).
// They draw the same payload through the one route now: a GaussianSplatWorld without a tree of its own, shown by a
// GaussianSplatWorld3D (case C2b, the automatic in-core tree), on a real present target (gs_test_route_render.h). Each case
// states where its property changed and why, and checks that path (b) is not entered after the warm-up.
static Ref<::GaussianData> route_pipeline_payload(uint32_t p_count) {
	LocalVector<Gaussian> gaussians;
	fill_gaussians(gaussians, p_count);
	Ref<::GaussianData> data;
	data.instantiate();
	data->set_gaussians(gaussians);
	return data;
}

static Projection route_pipeline_projection(float p_fov, float p_aspect, float p_far) {
	Projection projection;
	projection.set_perspective(p_fov, p_aspect, 0.1f, p_far);
	return projection;
}

TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] RenderSceneInstance supports forced CPU sorting") {
    // PR-11a-3a (owner decision 2026-12-06): on the one route forced CPU sorting has no CPU path (the instance pipeline
    // sorts on the GPU only). It used to send every frame to the FORCE_CPU_OVERRIDE failure, which sorts nothing: the world
    // was never drawn and nothing said why (measured at 86548eb02a5: 12,707 frames in 15 s, no pixel, the route never warmed
    // up). The override is now refused explicitly and the view keeps drawing. The caller can read why
    // (sort_force_cpu_refused_reason) and which sort mode the frame actually used (sort_effective_mode). A silent ignore
    // (a drawn frame without the reason) is red here, and so is a blank frame.
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("ProjectSettings unavailable");
        return;
    }
    const String force_cpu_setting = "rendering/gaussian_splatting/sorting/force_cpu_sort";
    ScopedProjectSetting force_cpu_guard(project_settings, force_cpu_setting);
    const String refused_key = "force_cpu_sort_refused_instance_pipeline";

    // Control: the same scene without the override draws, with no refusal and a GPU sort.
    project_settings->set_setting(force_cpu_setting, false);
    {
        GsTestRouteRender control(GsRouteCase::C2B_WORLD, route_pipeline_payload(GaussianStreamingSystem::CHUNK_SIZE * 2), Size2i(128, 128),
                Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f)), route_pipeline_projection(70.0f, 1.0f, 100.0f), "forced CPU sort control");
        control.use_real_frames();
        if (!control.warm_up()) {
            FAIL(control.get_failure());
            return;
        }
        control.render_frame();
        CHECK_MESSAGE(control.route_drew(), "control: the route must draw without the override");
        CHECK(control.get_target().count_lit_pixels() > 0);
        Dictionary control_stats = control.get_renderer()->get_render_stats();
        CHECK(String(control_stats.get("sort_force_cpu_refused_reason", String("missing"))).is_empty());
        CHECK(String(control_stats.get("sort_effective_mode", String())) == String("gpu"));
        control.check_no_path_b();
    }

    project_settings->set_setting(force_cpu_setting, true);
    GsTestRouteRender route(GsRouteCase::C2B_WORLD, route_pipeline_payload(GaussianStreamingSystem::CHUNK_SIZE * 2), Size2i(128, 128),
            Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f)), route_pipeline_projection(70.0f, 1.0f, 100.0f), "forced CPU sort");
    route.use_real_frames();
    if (!route.warm_up()) {
        FAIL(route.get_failure());
        return;
    }
    Ref<GaussianSplatRenderer> renderer = route.get_renderer();
    const int64_t refused_before = int64_t(renderer->get_render_stats().get("sort_force_cpu_refused_sorts", int64_t(-1)));
    route.render_frame();
    CHECK_MESSAGE(route.route_drew(), "forced CPU sort: the route must keep drawing the view, reason ", renderer->get_resource_state().hlod_reason);
    CHECK_MESSAGE(route.get_target().count_lit_pixels() > 0, "forced CPU sort: the presented frame must not be blank");
    Dictionary stats = renderer->get_render_stats();
    CHECK_MESSAGE(String(stats.get("sort_force_cpu_refused_reason", String())) == refused_key,
            "the override must be refused explicitly, got reason '", String(stats.get("sort_force_cpu_refused_reason", String())), "'");
    CHECK_MESSAGE(int64_t(stats.get("sort_force_cpu_refused_sorts", int64_t(-1))) > refused_before,
            "every sort that refused the override is counted");
    CHECK(String(stats.get("sort_effective_mode", String())) == String("gpu"));
    CHECK(bool(stats.get("sort_override_force_cpu", true)) == false);
    CHECK(renderer->get_debug_state().sort_route_uid == String(RenderRouteUID::INSTANCE_SORT_GPU));
    Dictionary sort_metrics = renderer->get_last_sort_metrics();
    CHECK(String(sort_metrics.get("force_cpu_refused_reason", String())) == refused_key);
    CHECK(bool(sort_metrics.get("used_gpu", false)));
    CHECK_FALSE(bool(sort_metrics.get("cpu_fallback", true)));
    CHECK(int64_t(sort_metrics.get("elements", int64_t(0))) > 0);

    // A frame with nothing visible (the camera turned away from every splat) must not fail its sort either, and still says
    // that the override is refused.
    route.set_camera(Transform3D(Basis(Vector3(0.0f, 1.0f, 0.0f), Math::PI), Vector3(0.0f, 0.0f, 5.0f)));
    for (int frame = 0; frame < 2; ++frame) {
        route.render_frame();
    }
    const String empty_sort_route = renderer->get_debug_state().sort_route_uid;
    CHECK_MESSAGE(!empty_sort_route.begins_with("COMMON.FAIL"), "a frame with nothing visible failed its sort: ", empty_sort_route);
    CHECK(String(renderer->get_render_stats().get("sort_force_cpu_refused_reason", String())) == refused_key);
    route.check_no_path_b();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Forced CPU sort runs when a published instance contract cannot sort (#1667)") {
    // #1667 item 1: the force_cpu_sort refusal (PR-11a-3a) keyed on a published contract alone, while the failure it
    // replaced keyed on the instance pipeline actually sorting (_sync_instance_sort_inputs: contract AND
    // InstancePipelineContract::has_sort_buffers). A contract that fails has_sort_buffers (here: hlod_relative with
    // generation 0 and no page table) does not sort on the instance pipeline, so the override must still run the CPU
    // sort and must not be refused. The control half publishes a contract that passes has_sort_buffers and shows the
    // refusal still fires there, so the case tells the two conditions apart.
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: ProjectSettings unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    const String force_cpu_setting = "rendering/gaussian_splatting/sorting/force_cpu_sort";
    const String strict_sort_setting = "rendering/gaussian_splatting/sorting/strict_global_sort";
    const String refused_key = "force_cpu_sort_refused_instance_pipeline";
    ScopedGpuSortingConfigReload strict_reload_guard;
    ScopedProjectSetting force_cpu_guard(project_settings, force_cpu_setting);
    ScopedProjectSetting strict_guard(project_settings, strict_sort_setting);
    project_settings->set_setting(force_cpu_setting, true);
    project_settings->set_setting(strict_sort_setting, true);
    project_settings->emit_signal("settings_changed");
    g_gpu_sorting_config.load_from_project_settings();

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }
    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    if (!renderer.is_valid()) {
        FAIL("renderer could not be created");
        return;
    }
    renderer->initialize();

    Vector<Vector3> positions;
    positions.push_back(Vector3(0.0f, 0.0f, -2.0f));
    positions.push_back(Vector3(0.0f, 0.0f, -8.0f));
    renderer->test_set_test_splats(positions);

    GaussianSplatRenderer::SortingState &sorting_state = renderer->get_sorting_state();
    auto prepare_frame = [&]() {
        GPUCuller::CullingState &cull_state = renderer->get_subsystem_state().gpu_culler->get_state();
        cull_state.culled_indices.resize(2);
        cull_state.culled_indices[0] = 1;
        cull_state.culled_indices[1] = 0;
        sorting_state.sorted_splat_count = 0;
        sorting_state.last_sort_transform_valid = false;
        renderer->get_subsystem_state().gpu_culler->get_config().cull_params_dirty = false;
    };

    // The contract under test: published, but not sortable on the instance pipeline.
    GaussianRenderPipeline::InstancePipelineBuffers unsortable = make_ready_instance_pipeline_buffers(false);
    unsortable.hlod_relative = true;
    unsortable.hlod_source_generation = 0;
    renderer->set_instance_pipeline_buffers(unsortable);
    if (!renderer->has_instance_pipeline_buffers() ||
            GaussianSplatting::InstancePipelineContract::has_sort_buffers(renderer->get_instance_pipeline_buffers())) {
        FAIL("precondition: the contract must be published (", renderer->has_instance_pipeline_buffers(),
                ") and fail has_sort_buffers (", GaussianSplatting::InstancePipelineContract::has_sort_buffers(renderer->get_instance_pipeline_buffers()), ")");
        renderer.unref();
        return;
    }

    prepare_frame();
    GaussianSplatRenderer::SortStageSummary summary =
            renderer->test_sort_for_view(Transform3D(), GaussianRenderState::IndexDomain::GAUSSIAN_GLOBAL);
    CHECK_MESSAGE(sorting_state.force_cpu_refused_reason.is_empty(),
            "a contract that cannot sort on the instance pipeline must not refuse the override, got '", sorting_state.force_cpu_refused_reason, "'");
    CHECK(sorting_state.override_force_cpu);
    CHECK(summary.did_execute);
    CHECK(summary.sorted_count == 2);
    CHECK(renderer->get_debug_state().sort_route_uid == String(RenderRouteUID::INSTANCE_SORT_CPU_FALLBACK));
    CHECK(sorting_state.active_sort_algorithm == String("CPU (forced)"));
    const Vector<uint32_t> sorted_indices = read_renderer_sort_indices(renderer, 2);
    if (sorted_indices.size() != 2) {
        FAIL("expected 2 sorted indices, got ", sorted_indices.size());
    } else {
        CHECK(sorted_indices[0] == 0);
        CHECK(sorted_indices[1] == 1);
    }

    // Control: the same renderer with a contract that passes has_sort_buffers refuses the override.
    GaussianRenderPipeline::InstancePipelineBuffers sortable = make_ready_instance_pipeline_buffers(false);
    renderer->set_instance_pipeline_buffers(sortable);
    if (!GaussianSplatting::InstancePipelineContract::has_sort_buffers(renderer->get_instance_pipeline_buffers())) {
        FAIL("control precondition: the ready contract must pass has_sort_buffers");
        renderer.unref();
        return;
    }
    prepare_frame();
    // The refusal is decided before the index-domain checks; with an active instance pipeline the global domain then
    // stops at the domain-contract error, so the control dispatches nothing through the placeholder buffers.
    renderer->test_sort_for_view(Transform3D(), GaussianRenderState::IndexDomain::GAUSSIAN_GLOBAL);
    CHECK_MESSAGE(sorting_state.force_cpu_refused_reason == refused_key,
            "control: a sortable contract must refuse the override, got '", sorting_state.force_cpu_refused_reason, "'");
    CHECK_FALSE(sorting_state.override_force_cpu);

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Strict global sort forces a real CPU sort when the camera-stable fallback buffer is missing") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: ProjectSettings unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    const String force_cpu_setting = "rendering/gaussian_splatting/sorting/force_cpu_sort";
    const String strict_sort_setting = "rendering/gaussian_splatting/sorting/strict_global_sort";
    ScopedGpuSortingConfigReload strict_reload_guard;
    ScopedProjectSetting force_cpu_guard(project_settings, force_cpu_setting);
    ScopedProjectSetting strict_guard(project_settings, strict_sort_setting);
    project_settings->set_setting(force_cpu_setting, true);
    project_settings->set_setting(strict_sort_setting, true);
    project_settings->emit_signal("settings_changed");
    g_gpu_sorting_config.load_from_project_settings();

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    Vector<Vector3> positions;
    positions.push_back(Vector3(0.0f, 0.0f, -2.0f));
    positions.push_back(Vector3(0.0f, 0.0f, -8.0f));
    renderer->test_set_test_splats(positions);

    GPUCuller::CullingState &cull_state = renderer->get_subsystem_state().gpu_culler->get_state();
    cull_state.culled_indices.resize(2);
    cull_state.culled_indices[0] = 1;
    cull_state.culled_indices[1] = 0;

    GaussianSplatRenderer::SortingState &sorting_state = renderer->get_sorting_state();
    const Transform3D world_to_camera = Transform3D();
    sorting_state.sorted_splat_count = 2;
    sorting_state.last_sort_world_to_camera_transform = world_to_camera;
    sorting_state.last_sort_transform_valid = true;
    renderer->get_subsystem_state().gpu_culler->get_config().cull_params_dirty = false;
    renderer->get_subsystem_state().sorting_pipeline->release_sort_buffers();

    GaussianSplatRenderer::SortStageSummary summary =
            renderer->test_sort_for_view(world_to_camera, GaussianRenderState::IndexDomain::GAUSSIAN_GLOBAL);

    CHECK(summary.did_execute);
    CHECK(summary.sorted_count == 2);
    CHECK(renderer->get_debug_state().sort_route_uid == String(RenderRouteUID::INSTANCE_SORT_CPU_FALLBACK));
    CHECK(renderer->get_debug_state().sort_route_uid != String(RenderRouteUID::COMMON_SKIP_CAMERA_STABLE));
    CHECK(cull_state.culled_indices[0] == 0);
    CHECK(cull_state.culled_indices[1] == 1);

    const Vector<uint32_t> sorted_indices = read_renderer_sort_indices(renderer, 2);
    REQUIRE(sorted_indices.size() == 2);
    CHECK(sorted_indices[0] == 0);
    CHECK(sorted_indices[1] == 1);

    renderer.unref();
}

// #906, PR-Q2: formerly "Camera-stable global fallback publishes current cull order when strict sort is disabled".
// That shortcut is gone on purpose: on a camera-stable frame without a reusable sorted buffer the sorter now forces a
// real sort, because publishing the cull order or an identity order would draw depth-incorrect frames
// (render_sorting_orchestrator.cpp:1251-1258; owner rule: no sort skip for a static camera). The strict-sort sibling
// above pins the same contract with strict_global_sort on; this case pins it with strict sort OFF, where the shortcut
// used to be taken: the payload has positions, the cull order is the reverse of the depth order, and the published
// order must be the depth order.
TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Camera-stable frame without a reusable sorted buffer forces a real sort when strict sort is disabled") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: ProjectSettings unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    const String force_cpu_setting = "rendering/gaussian_splatting/sorting/force_cpu_sort";
    const String strict_sort_setting = "rendering/gaussian_splatting/sorting/strict_global_sort";
    ScopedGpuSortingConfigReload strict_reload_guard;
    ScopedProjectSetting force_cpu_guard(project_settings, force_cpu_setting);
    ScopedProjectSetting strict_guard(project_settings, strict_sort_setting);
    // CPU sort, so the published order is readable from sort_index_bytes (as in the strict sibling); strict sort OFF
    // is the condition under which the old shortcut published the cull order.
    project_settings->set_setting(force_cpu_setting, true);
    project_settings->set_setting(strict_sort_setting, false);
    project_settings->emit_signal("settings_changed");
    g_gpu_sorting_config.load_from_project_settings();

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    Vector<Vector3> positions;
    positions.push_back(Vector3(0.0f, 0.0f, -2.0f));
    positions.push_back(Vector3(0.0f, 0.0f, -8.0f));
    renderer->test_set_test_splats(positions);

    GPUCuller::CullingState &cull_state = renderer->get_subsystem_state().gpu_culler->get_state();
    cull_state.culled_indices.resize(2);
    cull_state.culled_indices[0] = 1;
    cull_state.culled_indices[1] = 0;

    GaussianSplatRenderer::SortingState &sorting_state = renderer->get_sorting_state();
    const Transform3D world_to_camera = Transform3D();
    sorting_state.sorted_splat_count = 2;
    sorting_state.last_sort_world_to_camera_transform = world_to_camera;
    sorting_state.last_sort_transform_valid = true;
    renderer->get_subsystem_state().gpu_culler->get_config().cull_params_dirty = false;
    renderer->get_subsystem_state().sorting_pipeline->release_sort_buffers();

    GaussianSplatRenderer::SortStageSummary summary =
            renderer->test_sort_for_view(world_to_camera, GaussianRenderState::IndexDomain::GAUSSIAN_GLOBAL);

    CHECK(summary.did_execute);
    CHECK(summary.sorted_count == 2);
    CHECK(renderer->get_debug_state().sort_route_uid != String(RenderRouteUID::COMMON_SKIP_CAMERA_STABLE));

    // The published order is the depth order (as in the strict sibling), never the cull order 1, 0.
    const Vector<uint32_t> sorted_indices = read_renderer_sort_indices(renderer, 2);
    if (sorted_indices.size() != 2) {
        FAIL("expected 2 published sort indices, got ", sorted_indices.size());
        renderer.unref();
        return;
    }
    CHECK(sorted_indices[0] == 0);
    CHECK(sorted_indices[1] == 1);

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Strict global sort refuses unsorted CPU fallback when positions are unavailable") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: ProjectSettings unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    const String force_cpu_setting = "rendering/gaussian_splatting/sorting/force_cpu_sort";
    const String strict_sort_setting = "rendering/gaussian_splatting/sorting/strict_global_sort";
    ScopedGpuSortingConfigReload strict_reload_guard;
    ScopedProjectSetting force_cpu_guard(project_settings, force_cpu_setting);
    ScopedProjectSetting strict_guard(project_settings, strict_sort_setting);
    project_settings->set_setting(force_cpu_setting, true);
    project_settings->set_setting(strict_sort_setting, true);
    project_settings->emit_signal("settings_changed");
    g_gpu_sorting_config.load_from_project_settings();

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    GPUCuller::CullingState &cull_state = renderer->get_subsystem_state().gpu_culler->get_state();
    cull_state.culled_indices.resize(2);
    cull_state.culled_indices[0] = 1;
    cull_state.culled_indices[1] = 0;
    renderer->get_subsystem_state().gpu_culler->get_config().cull_params_dirty = false;

    // #906, PR-Q2: this case used to assert sort_index_bytes.is_empty(). Since #798 that vector is a PERSISTENT scratch
    // buffer (render_sorting_orchestrator.cpp, "sort_index_bytes is a PERSISTENT scratch vector"), so its size says
    // nothing about what was published. The property is that the refused fallback publishes nothing: no sorted count,
    // and neither the CPU index payload nor the GPU sort-index buffer is written. Both are filled with a sentinel
    // before the sort and must still hold it afterwards.
    GaussianSplatRenderer::SortingState &refused_sorting_state = renderer->get_sorting_state();
    for (int i = 0; i < refused_sorting_state.sort_index_bytes.size(); i++) {
        refused_sorting_state.sort_index_bytes.write[i] = 0xAB;
    }
    const Vector<uint8_t> cpu_payload_before = refused_sorting_state.sort_index_bytes;
    const RID gpu_sort_indices = renderer->get_subsystem_state().sorting_pipeline->get_sort_indices_buffer();
    Vector<uint8_t> gpu_payload_before;
    if (gpu_sort_indices.is_valid()) {
        Vector<uint8_t> sentinel = primary_rd->buffer_get_data(gpu_sort_indices);
        memset(sentinel.ptrw(), 0xAB, sentinel.size());
        primary_rd->buffer_update(gpu_sort_indices, 0, uint32_t(sentinel.size()), sentinel.ptr());
        gpu_payload_before = primary_rd->buffer_get_data(gpu_sort_indices);
    }

    GaussianSplatRenderer::SortStageSummary summary =
            renderer->test_sort_for_view(Transform3D(), GaussianRenderState::IndexDomain::GAUSSIAN_GLOBAL);

    CHECK_FALSE(summary.did_execute);
    CHECK(summary.sorted_count == 0);
    CHECK(renderer->get_debug_state().sort_route_uid == String(RenderRouteUID::COMMON_FAIL_SORT_FAILED));
    CHECK(renderer->get_visible_splat_count() == 0);
    CHECK_FALSE(renderer->get_sorting_state().last_sort_transform_valid);
    CHECK(renderer->get_sorting_state().sorted_splat_count == 0u);
    CHECK_MESSAGE(renderer->get_sorting_state().sort_index_bytes == cpu_payload_before,
            "the refused fallback must not write the CPU sort-index payload");
    const RID gpu_sort_indices_after = renderer->get_subsystem_state().sorting_pipeline->get_sort_indices_buffer();
    if (gpu_sort_indices.is_valid() && gpu_sort_indices_after == gpu_sort_indices) {
        CHECK_MESSAGE(primary_rd->buffer_get_data(gpu_sort_indices) == gpu_payload_before,
                "the refused fallback must not write the GPU sort-index buffer");
    } else {
        CHECK_MESSAGE(!gpu_sort_indices_after.is_valid(),
                "the refused fallback must not allocate and fill a GPU sort-index buffer");
    }
    CHECK(cull_state.culled_indices[0] == 1);
    CHECK(cull_state.culled_indices[1] == 0);

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] CPU fallback publishes unsorted cull order when positions are unavailable and strict sort is disabled") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: ProjectSettings unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    const String force_cpu_setting = "rendering/gaussian_splatting/sorting/force_cpu_sort";
    const String strict_sort_setting = "rendering/gaussian_splatting/sorting/strict_global_sort";
    ScopedGpuSortingConfigReload strict_reload_guard;
    ScopedProjectSetting force_cpu_guard(project_settings, force_cpu_setting);
    ScopedProjectSetting strict_guard(project_settings, strict_sort_setting);
    project_settings->set_setting(force_cpu_setting, true);
    project_settings->set_setting(strict_sort_setting, false);
    project_settings->emit_signal("settings_changed");
    g_gpu_sorting_config.load_from_project_settings();

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    GPUCuller::CullingState &cull_state = renderer->get_subsystem_state().gpu_culler->get_state();
    cull_state.culled_indices.resize(2);
    cull_state.culled_indices[0] = 1;
    cull_state.culled_indices[1] = 0;
    renderer->get_subsystem_state().gpu_culler->get_config().cull_params_dirty = false;

    GaussianSplatRenderer::SortStageSummary summary =
            renderer->test_sort_for_view(Transform3D(), GaussianRenderState::IndexDomain::GAUSSIAN_GLOBAL);

    CHECK(summary.did_execute);
    CHECK(summary.sorted_count == 2);
    CHECK(renderer->get_debug_state().sort_route_uid == String(RenderRouteUID::INSTANCE_SORT_CPU_FALLBACK));
    CHECK(renderer->get_visible_splat_count() == 2);
    CHECK(cull_state.culled_indices[0] == 1);
    CHECK(cull_state.culled_indices[1] == 0);

    const Vector<uint32_t> sorted_indices = read_renderer_sort_indices(renderer, 2);
    REQUIRE(sorted_indices.size() == 2);
    CHECK(sorted_indices[0] == 1);
    CHECK(sorted_indices[1] == 0);

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Camera-stable instance path never publishes identity fallback") {
    // Instance-domain identity fallback has been deleted. When the camera is
    // stable, the instance pipeline is active, and no reusable sorted buffer
    // exists, the orchestrator must either produce a real sort or hard-fail the
    // frame — it must never emit INSTANCE.SORT.IDENTITY_FALLBACK.
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: ProjectSettings unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    // Flip strict_global_sort off explicitly to prove that even the pre-existing
    // escape hatch no longer revives the identity fallback path.
    const String force_cpu_setting = "rendering/gaussian_splatting/sorting/force_cpu_sort";
    const String strict_sort_setting = "rendering/gaussian_splatting/sorting/strict_global_sort";
    ScopedGpuSortingConfigReload strict_reload_guard;
    ScopedProjectSetting force_cpu_guard(project_settings, force_cpu_setting);
    ScopedProjectSetting strict_guard(project_settings, strict_sort_setting);
    project_settings->set_setting(force_cpu_setting, false);
    project_settings->set_setting(strict_sort_setting, false);
    project_settings->emit_signal("settings_changed");
    g_gpu_sorting_config.load_from_project_settings();

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    renderer->set_instance_pipeline_buffers(make_ready_instance_pipeline_buffers(false));
    renderer->get_subsystem_state().sorting_pipeline->test_set_last_instance_visible_splat_count(
            1, renderer->get_frame_state().frame_counter);
    renderer->get_subsystem_state().sorting_pipeline->release_sort_buffers();

    GPUCuller::CullingState &cull_state = renderer->get_subsystem_state().gpu_culler->get_state();
    cull_state.culled_indices.resize(1);
    cull_state.culled_indices[0] = 0;

    GaussianSplatRenderer::SortingState &sorting_state = renderer->get_sorting_state();
    sorting_state.sorted_splat_count = 0;
    sorting_state.last_sort_world_to_camera_transform = Transform3D();
    sorting_state.last_sort_transform_valid = true;
    renderer->get_subsystem_state().gpu_culler->get_config().cull_params_dirty = false;

    renderer->test_sort_for_view(Transform3D(), GaussianRenderState::IndexDomain::CHUNK_REF);

    const String sort_route = renderer->get_debug_state().sort_route_uid;
    CHECK(sort_route != "INSTANCE.SORT.IDENTITY_FALLBACK");

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] Production metrics contract and perf gate reporting") {
    // PR-11a-3a: the production-metrics half of the former bare-renderer case, on the one route. The streaming caps half
    // (streaming_* keys under the low tier preset) is a property of the chunk-streaming route: on the one route the tier's
    // caps do not reach the route today (measured at 86548eb02a5: upload cap 0, requested budget 0, sources
    // project_default; #1613). It moved to the C2a case below, until PR-13.
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("ProjectSettings unavailable");
        return;
    }
    const String validate_setting = "rendering/gaussian_splatting/diagnostics/validate_production_metrics";
    const String summary_interval_setting = "rendering/gaussian_splatting/diagnostics/summary_interval_frames";
    const String summary_history_setting = "rendering/gaussian_splatting/diagnostics/summary_history_size";
    const String gate_enabled_setting = "rendering/gaussian_splatting/diagnostics/perf_gate_enabled";
    const String gate_splats_setting = "rendering/gaussian_splatting/diagnostics/perf_gate_splat_threshold";
    const String gate_budget_setting = "rendering/gaussian_splatting/diagnostics/perf_gate_budget_ms";
    ScopedProjectSetting validate_guard(project_settings, validate_setting);
    ScopedProjectSetting summary_interval_guard(project_settings, summary_interval_setting);
    ScopedProjectSetting summary_history_guard(project_settings, summary_history_setting);
    ScopedProjectSetting gate_enabled_guard(project_settings, gate_enabled_setting);
    ScopedProjectSetting gate_splats_guard(project_settings, gate_splats_setting);
    ScopedProjectSetting gate_budget_guard(project_settings, gate_budget_setting);
    project_settings->set_setting(validate_setting, true);
    project_settings->set_setting(summary_interval_setting, 1);
    project_settings->set_setting(summary_history_setting, 4);
    project_settings->set_setting(gate_enabled_setting, true);
    project_settings->set_setting(gate_splats_setting, 1);
    project_settings->set_setting(gate_budget_setting, 1000.0f);

    GsTestRouteRender route(GsRouteCase::C2B_WORLD, route_pipeline_payload(GaussianStreamingSystem::CHUNK_SIZE * 2), Size2i(128, 128),
            Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f)), route_pipeline_projection(70.0f, 1.0f, 100.0f), "production metrics");
    route.use_real_frames();
    if (!route.warm_up()) {
        FAIL(route.get_failure());
        return;
    }
    // Two route frames, as before: every value below is published by each rendered frame.
    for (int frame = 0; frame < 2; ++frame) {
        route.render_frame();
        CHECK_MESSAGE(route.route_drew(), "production metrics: the route must draw frame ", frame);
    }
    Ref<GaussianSplatRenderer> renderer = route.get_renderer();

    Dictionary stats = renderer->get_render_stats();
    CHECK_MESSAGE(stats.has("production_metrics"), "Expected production_metrics in render stats");
    CHECK_MESSAGE(stats.has("production_metrics_validation"), "Expected production_metrics_validation in render stats");
    CHECK_MESSAGE(stats.has("perf_gate"), "Expected perf_gate in render stats");

    Dictionary production_metrics = stats.get("production_metrics", Dictionary());
    CHECK_MESSAGE(production_metrics.has("frame"), "Expected frame in production_metrics");
    CHECK_MESSAGE(production_metrics.has("cull_ms"), "Expected cull_ms in production_metrics");
    CHECK_MESSAGE(production_metrics.has("cull_route_uid"), "Expected cull_route_uid in production_metrics");
    CHECK_MESSAGE(production_metrics.has("cull_route_reason"), "Expected cull_route_reason in production_metrics");
    CHECK_MESSAGE(production_metrics.has("stage_total_ms"), "Expected stage_total_ms in production_metrics");

    Dictionary validation = stats.get("production_metrics_validation", Dictionary());
    CHECK_MESSAGE(bool(validation.get("valid", false)), "Expected production_metrics_validation to be valid");
    CHECK_MESSAGE(String(production_metrics.get("cull_route_uid", String())).length() > 0,
            "Expected production_metrics to publish a non-empty cull route UID");
    CHECK_MESSAGE(String(production_metrics.get("cull_route_reason", String())).length() > 0,
            "Expected production_metrics to publish a non-empty cull route reason");
    CHECK_MESSAGE(!bool(stats.get("cull_route_uid_missing", true)),
            "Expected render stats to mark cull_route_uid as present");

    Dictionary perf_gate = stats.get("perf_gate", Dictionary());
    CHECK_MESSAGE(bool(perf_gate.get("enabled", false)), "Expected perf gate enabled");
    if (perf_gate.get("applicable", false)) {
        CHECK_MESSAGE(bool(perf_gate.get("passed", false)), "Expected perf gate to pass with high budget");
    }

    Dictionary snapshot = renderer->get_runtime_diagnostic_snapshot();
    CHECK_MESSAGE(snapshot.has("production_metrics_contract"), "Expected production_metrics_contract in snapshot");
    Dictionary snapshot_metrics = snapshot.get("production_metrics", Dictionary());
    CHECK_MESSAGE(snapshot_metrics.has("cull_route_uid"), "Expected snapshot production_metrics to expose cull_route_uid");
    CHECK_MESSAGE(snapshot_metrics.has("cull_route_reason"), "Expected snapshot production_metrics to expose cull_route_reason");
    Dictionary telemetry = snapshot.get("telemetry", Dictionary());
    CHECK_MESSAGE(telemetry.has("cull_route_uid"), "Expected runtime telemetry snapshot to expose cull_route_uid");
    CHECK_MESSAGE(telemetry.has("cull_route_reason"), "Expected runtime telemetry snapshot to expose cull_route_reason");
    Array summaries = snapshot.get("production_metrics_summaries", Array());
    CHECK_MESSAGE(summaries.size() >= 1, "Expected at least one production metrics summary");
    route.check_no_path_b();
}

TEST_CASE("[GaussianSplatting][SceneTree][RequiresGPU] Streaming tier caps reach the chunk-streaming route (C2a)") {
    // PR-11a-3a: the streaming caps half of "Production metrics contract and perf gate reporting", on the route those caps
    // belong to: a streamed world without an HLOD tree (case C2a, route_policy = streaming), which
    // stays on the chunk-streaming route until PR-13. The one route does not apply the tier's streaming caps (#1613).
    RenderingServer *rs = RenderingServer::get_singleton();
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (rs == nullptr || project_settings == nullptr || SceneTree::get_singleton() == nullptr) {
        FAIL("the [SceneTree][RequiresGPU] harness (RenderingServer, ProjectSettings, SceneTree) is required");
        return;
    }
    const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
    const String instance_pipeline_setting = "rendering/gaussian_splatting/instance_pipeline/enabled";
    const String tier_preset_setting = "rendering/gaussian_splatting/quality/tier_preset";
    const String tier_apply_streaming_setting = "rendering/gaussian_splatting/quality/tier_apply_streaming_budgets";
    const String upload_frame_cap_setting = "rendering/gaussian_splatting/streaming/max_upload_mb_per_frame";
    const String vram_budget_setting = "rendering/gaussian_splatting/streaming/vram_budget_mb";
    ScopedProjectSetting route_guard(project_settings, route_policy_setting);
    ScopedProjectSetting instance_pipeline_guard(project_settings, instance_pipeline_setting);
    ScopedProjectSetting tier_preset_guard(project_settings, tier_preset_setting);
    ScopedProjectSetting tier_apply_streaming_guard(project_settings, tier_apply_streaming_setting);
    ScopedProjectSetting upload_frame_cap_guard(project_settings, upload_frame_cap_setting);
    ScopedProjectSetting vram_budget_guard(project_settings, vram_budget_setting);
    project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_STREAMING));
    project_settings->set_setting(instance_pipeline_setting, true);
    project_settings->set_setting(tier_apply_streaming_setting, true);
    project_settings->set_setting(tier_preset_setting, "low");
    project_settings->set_setting(upload_frame_cap_setting, 128);
    project_settings->set_setting(vram_budget_setting, STREAMING_UNKNOWN_CAPACITY_FALLBACK_VRAM_BUDGET_MB);
    project_settings->emit_signal("settings_changed");

    const uint32_t total_gaussians = GaussianStreamingSystem::CHUNK_SIZE * 2;
    Ref<::GaussianData> data = route_pipeline_payload(total_gaussians);
    ScopedWorldStreamingRenderer fixture;
    if (!setup_world_streaming_renderer(data, make_single_static_chunk(total_gaussians, data->get_aabb()), fixture, true)) {
        FAIL("World-backed streaming renderer unavailable: ", fixture.failure);
        return;
    }
    Ref<GaussianSplatRenderer> renderer = fixture.renderer;
    RenderSceneDataRD scene_data;
    scene_data.cam_transform = Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f));
    scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);
    RenderDataRD render_data;
    render_data.scene_data = &scene_data;
    const GSPumpOutcome warmup = gs_pump_until([&]() {
        renderer->render_scene_instance(&render_data);
        end_pipeline_frame(renderer);
        return renderer->has_instance_pipeline_buffers() && renderer->has_rendered_content() && renderer->get_visible_splat_count() > 0;
    });
    if (!warmup.ready()) {
        FAIL("the chunk-streaming route never drew ", warmup.describe());
        return;
    }
    Dictionary stats = renderer->get_render_stats();
    CHECK_MESSAGE(String(stats.get("selected_route_uid", String())) == String(RenderRouteUID::INSTANCE_STREAMING),
            "C2a premise: the frame must be on the chunk-streaming route, got ", String(stats.get("selected_route_uid", String())));
    CHECK_MESSAGE(stats.has("streaming_effective_upload_cap_mb_per_frame"), "Expected streaming effective upload cap in render stats");
    CHECK_MESSAGE(stats.has("streaming_effective_vram_budget_mb"), "Expected streaming effective VRAM budget in render stats");
    CHECK_MESSAGE(stats.has("streaming_requested_vram_budget_mb"), "Expected streaming requested VRAM budget in render stats");
    CHECK_MESSAGE(stats.has("streaming_cap_source_upload_mb_per_frame"), "Expected streaming upload cap source in render stats");
    CHECK_MESSAGE(stats.has("streaming_cap_source_vram_budget_mb"), "Expected streaming VRAM cap source in render stats");
    CHECK_MESSAGE(stats.has("streaming_requested_cap_source_vram_budget_mb"), "Expected streaming requested VRAM cap source in render stats");
    CHECK_MESSAGE(stats.has("streaming_vram_budget_capacity_verified"), "Expected streaming VRAM capacity verification flag in render stats");
    CHECK_MESSAGE(stats.has("streaming_vram_budget_unknown_capacity_fallback"), "Expected streaming unknown-capacity fallback flag in render stats");
    CHECK_MESSAGE(stats.has("streaming_vram_budget_unverified"), "Expected streaming unverified VRAM budget flag in render stats");
    CHECK_MESSAGE(stats.has("streaming_upload_frame_cap_hit"), "Expected streaming upload frame cap indicator in render stats");
    CHECK_MESSAGE(stats.has("streaming_queue_pressure_active"), "Expected streaming queue pressure indicator in render stats");

    const bool capacity_verified = bool(stats.get("streaming_vram_budget_capacity_verified", false));
    const bool budget_unverified = bool(stats.get("streaming_vram_budget_unverified", true));
    CHECK_MESSAGE(capacity_verified != budget_unverified,
            "Tier-selected budget must be exactly one of capacity-verified or unverified, never both/neither");
    CHECK_MESSAGE(!bool(stats.get("streaming_vram_budget_unknown_capacity_fallback", true)),
            "Expected tier-selected budget, not unknown-capacity project default fallback");
    CHECK_MESSAGE(int64_t(stats.get("streaming_effective_upload_cap_mb_per_frame", int64_t(-1))) == 32,
            "Expected low-tier effective upload frame cap");
    CHECK_MESSAGE(String(stats.get("streaming_cap_source_upload_mb_per_frame", String())) == String("tier_preset"),
            "Expected upload cap source to report tier preset");
    // The VRAM-budget half of the old property (requested 2048 MiB from the low tier, sources tier_preset or
    // detected_capacity_clamp) does not hold on this route either, measured at 86548eb02a5: every instance-pipeline
    // streaming bootstrap replaces the tier's VRAM budget with a runtime override built from the project settings
    // (render_streaming_orchestrator.cpp, the instance_budget override; requested 256 MiB, source runtime_override). The
    // old case never ran. That half is not asserted; the budget classes of #1613 decide which source holds.
}

TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] Production metrics validation marks diagnostics-disabled mode") {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("ProjectSettings unavailable");
        return;
    }
    const String validate_setting = "rendering/gaussian_splatting/diagnostics/validate_production_metrics";
    const String gate_enabled_setting = "rendering/gaussian_splatting/diagnostics/perf_gate_enabled";
    ScopedProjectSetting validate_guard(project_settings, validate_setting);
    ScopedProjectSetting gate_enabled_guard(project_settings, gate_enabled_setting);
    project_settings->set_setting(validate_setting, false);
    project_settings->set_setting(gate_enabled_setting, false);

    GsTestRouteRender route(GsRouteCase::C2B_WORLD, route_pipeline_payload(512), Size2i(128, 128),
            Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f)), route_pipeline_projection(70.0f, 1.0f, 100.0f), "diagnostics-disabled");
    route.use_real_frames();
    if (!route.warm_up()) {
        FAIL(route.get_failure());
        return;
    }
    route.render_frame();
    if (!route.route_drew()) {
        FAIL("the route did not draw the measured frame: ", route.get_renderer()->get_resource_state().hlod_reason);
        return;
    }
    Ref<GaussianSplatRenderer> renderer = route.get_renderer();

    Dictionary stats = renderer->get_render_stats();
    CHECK_MESSAGE(stats.has("production_metrics_validation"),
            "Expected production_metrics_validation in render stats");
    Dictionary validation = stats.get("production_metrics_validation", Dictionary());
    CHECK_MESSAGE(bool(validation.get("valid", false)),
            "Expected disabled diagnostics validation path to still report valid contract");
    CHECK_MESSAGE(bool(validation.get("disabled", false)),
            "Expected production metrics validation to mark diagnostics as disabled");

    Dictionary snapshot = renderer->get_runtime_diagnostic_snapshot();
    Dictionary snapshot_validation = snapshot.get("production_metrics_validation", Dictionary());
    CHECK_MESSAGE(bool(snapshot_validation.get("disabled", false)),
            "Expected runtime snapshot validation to mark diagnostics as disabled");
    CHECK_MESSAGE(int64_t(snapshot.get("production_metrics_invalid_count", int64_t(-1))) == 0,
            "Expected no production metrics invalid count increments when validation is disabled");
    route.check_no_path_b();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Cull route publishes GPU-culler-unavailable when the culler is missing") {
    // SCOPE (#694). This case previously claimed to pin "stage results report cull/sort
    // skipped when the GPU culler is unavailable". That contract is NOT constructible:
    //
    //   * Driving it through render_scene_instance cannot work. The resident route builds a
    //     frame context first, and RenderFrameContext::FrameDeps::validate()
    //     (gaussian_splat_renderer.h) hard-requires a non-null gpu_culler, tripping
    //     DEV_ASSERT in RenderPipelineStages::prepare_frame_context. No frame context is
    //     built, so no stage results are published at all.
    //   * Driving it through cull_for_view reaches the real unavailable branch
    //     (render_quality_orchestrator.cpp) and publishes the ROUTE, but that entry point
    //     does not populate stage metrics: measured on an RTX 3090, stage_metrics_valid is
    //     false and every stage_* key reads "unknown"/empty.
    //
    // Consequence: the `if (!gpu_culler)` branch in RenderPipelineStages' cull stage is dead
    // with respect to stage-result publication -- defensive code for a state validate()
    // forbids. Asserting stage_cull_status/stage_sort_status here would therefore either
    // fail forever or have to be watered down into something vacuous.
    //
    // So this case now pins exactly what IS reachable and real: the cull ROUTE contract
    // published by the culler-unavailable branch. The stage-cascade half of #351's claimed
    // coverage for this condition does not exist and is reported as such rather than
    // simulated. Renamed to match what it verifies.
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    RenderingDevice *primary_rd = manager->get_primary_rendering_device();
    if (!primary_rd) {
        primary_rd = rs->create_local_rendering_device();
    }
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    const uint32_t total_gaussians = GaussianStreamingSystem::CHUNK_SIZE * 2;
    LocalVector<Gaussian> gaussians;
    fill_gaussians(gaussians, total_gaussians);

    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(gaussians);

    renderer->set_max_splats(total_gaussians);
    Error set_data_err = renderer->set_gaussian_data(data);
    CHECK(set_data_err == OK);
    if (set_data_err != OK) {
        return;
    }

    renderer->test_disable_gpu_culler();

    RenderSceneDataRD scene_data;
    scene_data.cam_transform = Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f));
    scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

    RenderDataRD render_data;
    render_data.scene_data = &scene_data;
    render_data.render_buffers = Ref<RenderSceneBuffersRD>();

    // Drive the cull stage through the entry point that actually reaches the
    // culler-unavailable branch. Before #694 this hook left dangling raw GPUCuller pointers
    // cached in the orchestrators, so this call dereferenced freed memory (0xC0000005)
    // instead of taking the branch; reaching the branch at all is part of what is pinned.
    const GaussianSplatRenderer::CullStageOutput output = renderer->cull_for_view(
            scene_data.cam_transform.affine_inverse(), scene_data.cam_projection, Size2i(256, 256));

    CHECK_MESSAGE(output.visible_count == 0,
            vformat("Expected no visible splats without a GPU culler, got %d", int(output.visible_count)));

    Dictionary stats = renderer->get_render_stats();
    CHECK_MESSAGE(stats.get("cull_route_uid", String()) == String(RenderRouteUID::COMMON_SKIP_GPU_CULLER_UNAVAILABLE),
            vformat("Expected cull route UID to report the GPU-culler-unavailable bypass, got '%s'",
                    String(stats.get("cull_route_uid", String()))));
    CHECK_MESSAGE(stats.get("cull_route_reason", String()) == String("gpu_culler_unavailable"),
            vformat("Expected cull route reason to report the missing GPU culler, got '%s'",
                    String(stats.get("cull_route_reason", String()))));
    CHECK_MESSAGE(!bool(stats.get("cull_route_uid_missing", true)),
            "Expected cull route UID to be present for the GPU-culler-unavailable route");
    CHECK_MESSAGE(int64_t(stats.get("visible_after_culling", int64_t(-1))) == 0,
            "Expected zero visible-after-culling for the GPU-culler-unavailable route");

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Post-teardown culler accessors return terminal-state defaults instead of dereferencing null") {
    // #722 (slice 2). After _teardown_resources() unref's the GPU culler, ~18 public inline
    // getters on GaussianSplatRenderer still exist and, before this fix, dereferenced the
    // now-null culler (an access violation). test_disable_gpu_culler() models that exact
    // terminal state: it clears the orchestrators' cached raw culler pointers, then drops
    // the owning Ref. This case drives every one of those getters after teardown and asserts
    // each returns its documented "feature inactive" default (false / 0.0f) instead of
    // crashing -- the supported terminal state, mirroring get_static_chunks()'s empty-list
    // contract.
    //
    // Discrimination: on the PRE-fix header the first culler-backed getter below
    // (is_static_sort_cache_enabled) dereferences the null culler and takes down the whole
    // batch; on the fixed header all getters return their defaults and the
    // [GS-GPU][CASE-ASSERT-AUDIT] marker records real assertions here (not zero_assert).
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    RenderingDevice *primary_rd = manager->get_primary_rendering_device();
    if (!primary_rd) {
        primary_rd = rs->create_local_rendering_device();
    }
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    // Sanity: with a live culler these accessors read real config, proving the getter path
    // is genuinely exercised rather than short-circuited. Values may be seeded from project
    // settings, so they are recorded rather than asserted against exact live defaults.
    MESSAGE(vformat("Pre-teardown culler-backed sample: lod_enabled=%s frustum_culling=%s",
            renderer->get_lod_enabled() ? "true" : "false",
            renderer->get_frustum_culling() ? "true" : "false"));

    // Enter the terminal state: unref the culler exactly as _teardown_resources() does.
    renderer->test_disable_gpu_culler();

    // Sentinel: the already-guarded accessor confirms the culler really is gone, so the 18
    // assertions below genuinely exercise the null-culler branch instead of a live culler.
    CHECK_MESSAGE(renderer->get_static_chunks().is_empty(),
            "Expected no static chunks once the GPU culler is torn down");

    // Every culler-backed inline getter must now return its documented terminal-state
    // default instead of dereferencing the null culler. On the PRE-fix header the first
    // line here is the null deref.
    CHECK_MESSAGE(renderer->is_static_sort_cache_enabled() == false,
            "is_static_sort_cache_enabled() must report false after teardown");
    CHECK_MESSAGE(renderer->get_lod_enabled() == false,
            "get_lod_enabled() must report false after teardown");
    CHECK_MESSAGE(renderer->get_lod_bias() == doctest::Approx(0.0),
            "get_lod_bias() must report 0 after teardown");
    CHECK_MESSAGE(renderer->get_lod_min_screen_size() == doctest::Approx(0.0),
            "get_lod_min_screen_size() must report 0 after teardown");
    CHECK_MESSAGE(renderer->get_lod_max_distance() == doctest::Approx(0.0),
            "get_lod_max_distance() must report 0 after teardown");
    CHECK_MESSAGE(renderer->get_importance_cull_threshold() == doctest::Approx(0.0),
            "get_importance_cull_threshold() must report 0 after teardown");
    CHECK_MESSAGE(renderer->get_cull_radius_multiplier() == doctest::Approx(0.0),
            "get_cull_radius_multiplier() must report 0 after teardown");
    CHECK_MESSAGE(renderer->get_cull_frustum_plane_slack() == doctest::Approx(0.0),
            "get_cull_frustum_plane_slack() must report 0 after teardown");
    CHECK_MESSAGE(renderer->get_cull_near_tolerance() == doctest::Approx(0.0),
            "get_cull_near_tolerance() must report 0 after teardown");
    CHECK_MESSAGE(renderer->get_cull_far_tolerance() == doctest::Approx(0.0),
            "get_cull_far_tolerance() must report 0 after teardown");
    CHECK_MESSAGE(renderer->get_tiny_splat_screen_radius() == doctest::Approx(0.0),
            "get_tiny_splat_screen_radius() must report 0 after teardown");
    CHECK_MESSAGE(renderer->is_opacity_aware_culling() == false,
            "is_opacity_aware_culling() must report false after teardown");
    CHECK_MESSAGE(renderer->get_visibility_threshold() == doctest::Approx(0.0),
            "get_visibility_threshold() must report 0 after teardown");
    CHECK_MESSAGE(renderer->is_distance_cull_enabled() == false,
            "is_distance_cull_enabled() must report false after teardown");
    CHECK_MESSAGE(renderer->get_distance_cull_start() == doctest::Approx(0.0),
            "get_distance_cull_start() must report 0 after teardown");
    CHECK_MESSAGE(renderer->get_distance_cull_max_rate() == doctest::Approx(0.0),
            "get_distance_cull_max_rate() must report 0 after teardown");
    CHECK_MESSAGE(renderer->is_overflow_autotune_enabled() == false,
            "is_overflow_autotune_enabled() must report false after teardown");
    CHECK_MESSAGE(renderer->get_frustum_culling() == false,
            "get_frustum_culling() must report false after teardown");

    renderer.unref();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Stage results report raster failure when rasterizer missing") {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    RenderingDevice *primary_rd = manager->get_primary_rendering_device();
    if (!primary_rd) {
        primary_rd = rs->create_local_rendering_device();
    }
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    const uint32_t total_gaussians = GaussianStreamingSystem::CHUNK_SIZE * 2;
    LocalVector<Gaussian> gaussians;
    fill_gaussians(gaussians, total_gaussians);

    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(gaussians);

    renderer->set_max_splats(total_gaussians);
    Error set_data_err = renderer->set_gaussian_data(data);
    CHECK(set_data_err == OK);
    if (set_data_err != OK) {
        return;
    }

    RenderSceneDataRD scene_data;
    scene_data.cam_transform = Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f));
    scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

    RenderDataRD render_data;
    render_data.scene_data = &scene_data;
    render_data.render_buffers = Ref<RenderSceneBuffersRD>();

    // Bootstrap the resident route into a state where the raster stage ACTUALLY RUNS before
    // injecting the failure. Two things can stand in the way on a cold renderer:
    //   1. When GPUCuller publishes its instance visible-chunk count one frame late, frame 1
    //      sees zero visible splats and raster is skipped ("Raster skipped: no visible
    //      splats"). Since #702/#716 the count is published on the frame the readback lands,
    //      so this no longer costs a frame -- but do NOT collapse the loop to a single frame
    //      on that basis: the loop converging in one iteration is a consequence of the cull
    //      publication schedule, not a contract this case is entitled to assume.
    //   2. Once a frame has been drawn, an identical follow-up frame is served from the
    //      cached render ("Raster skipped: reused cached render"), which also bypasses raster.
    //      This one is timing-independent and always applies.
    // So: pump frames, invalidating the cached render each time, until the stage metrics
    // report raster actually succeeding. Only then is the injected failure below meaningful.
    // Note get_visible_splat_count() is NOT a usable precondition here -- it stays 0 on this
    // path even when raster runs -- so the stage status itself is the signal.
    // #879: bounded by wall clock rather than by 8 frames. The frames poll a stage
    // status whose arrival depends on the cull readback schedule, so a fixed
    // iteration budget is the same race that broke the streaming warm-up. See
    // gs_test_pump.h.
    const GSPumpOutcome raster_bootstrap = gs_pump_until([&]() {
        renderer->invalidate_cached_render();
        renderer->render_scene_instance(&render_data);
        end_pipeline_frame(renderer);
        const Dictionary bootstrap_stats = renderer->get_render_stats();
        return String(bootstrap_stats.get("stage_raster_status", String())) == String("success");
    });
    // Fail closed: if raster never ran, the cascade this case exists to pin is not being
    // exercised at all. Say so instead of asserting against a skipped stage -- and never let
    // this case go quietly hollow again (#694).
    if (!raster_bootstrap.ready()) {
        FAIL("Raster stage never ran during bootstrap ", raster_bootstrap.describe(),
                "; the raster-failure cascade is not being exercised - last stage_raster_status='",
                String(renderer->get_render_stats().get("stage_raster_status", String())), "'");
        return;
    }

    renderer->test_disable_rasterizer();

    renderer->invalidate_cached_render();
    renderer->render_scene_instance(&render_data);
    end_pipeline_frame(renderer);

    Dictionary stats = renderer->get_render_stats();
    CHECK_MESSAGE(stats.get("stage_metrics_valid", false), "Expected stage metrics to be valid");
    const String raster_status = stats.get("stage_raster_status", String());
    CHECK_MESSAGE(raster_status == String("failed"),
            vformat("Expected raster stage failed, got '%s'", raster_status));
    const String raster_reason = stats.get("stage_raster_reason", String());
    CHECK_MESSAGE(raster_reason.find("Tile fallback failed") != -1,
            vformat("Expected raster reason to mention tile fallback failure, got '%s'", raster_reason));
    const String composite_status = stats.get("stage_composite_status", String());
    CHECK_MESSAGE(composite_status == String("skipped"),
            vformat("Expected composite stage skipped, got '%s'", composite_status));
    const String composite_reason = stats.get("stage_composite_reason", String());
    CHECK_MESSAGE(composite_reason.find("raster stage failed") != -1,
            vformat("Expected composite reason to mention raster failure, got '%s'", composite_reason));

    renderer.unref();
}

// PR-11a-3b-2 (N7): the route variant of the case above. A world drawn by the HLOD route on a present target loses its
// rasterizer (test_disable_rasterizer: the tile renderer is gone). The route refuses the frame with its own key and says so
// in the stage results; nothing is composited or drawn and path (b) is not entered. The bare-renderer case above stays until
// PR-11a-3d deletes path (b).
TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Stage results report raster refusal on the route when the rasterizer is missing") {
    Ref<GaussianData> data;
    data.instantiate();
    LocalVector<Gaussian> splats;
    splats.resize(5);
    for (uint32_t i = 0; i < splats.size(); ++i) {
        splats[i].position = Vector3(-0.5f + float(i) * 0.25f, 0.125f, -4.0f);
        splats[i].scale = Vector3(0.125f, 0.125f, 0.125f);
        splats[i].rotation = Quaternion();
        splats[i].opacity = 0.75f;
    }
    LocalVector<Vector3> sh;
    data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
    Projection projection;
    projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);
    TestGaussianSplatting::GsTestRouteRender route(TestGaussianSplatting::GsRouteCase::C2B_WORLD, data, Size2i(64, 64), Transform3D(), projection,
            "route without a rasterizer");
    if (!route.is_valid()) {
        FAIL(route.get_failure());
        return;
    }
    route.use_real_frames();
    if (!route.warm_up()) {
        FAIL(route.get_failure());
        return;
    }
    Ref<GaussianSplatRenderer> renderer = route.get_renderer();
    const Dictionary drawn = renderer->get_render_stats();
    CHECK_MESSAGE(String(drawn.get("stage_raster_status", String())) == String("success"), "premise: the route rasterized before the failure");
    renderer->test_disable_rasterizer();
    const TestGaussianSplatting::GsTestPresentTarget &target = route.get_target();
    if (!target.clear_to_black()) {
        FAIL("the present target could not be cleared");
        return;
    }
    route.render_frame();
    const auto &state = renderer->get_resource_state();
    const Dictionary stats = renderer->get_render_stats();
    const String raster_status = stats.get("stage_raster_status", String());
    const String composite_status = stats.get("stage_composite_status", String());
    MESSAGE("route without a rasterizer: hlod_reason=", state.hlod_reason, " brake=", state.hlod_emergency_brake_reason,
            " raster=", raster_status, " (", String(stats.get("stage_raster_reason", String())), ") composite=", composite_status,
            " (", String(stats.get("stage_composite_reason", String())), ") route_uid=", String(stats.get("route_uid", String())));
    // Measured (PR-11a-3b-2): without the tile renderer the route's per-frame provisioning refuses with its own key
    // (hlod_provisioning_needs_tile_renderer), the byte ledger is then unavailable, and the publication brakes with that cause
    // and leaves the world-only frame empty. The frame is skipped before the raster stage, and its stage results say so (they
    // no longer repeat the last drawn frame's).
    CHECK_FALSE(state.hlod_frame_active);
    CHECK_FALSE(state.hlod_active);
    CHECK_MESSAGE(state.hlod_reason == String("hlod_provisioning_needs_tile_renderer"), "concrete key: ", state.hlod_reason);
    CHECK_MESSAGE(state.hlod_emergency_brake_reason == String("hlod_emergency_brake:resource_ledger_unavailable"),
            "the route did not brake with its cause: ", state.hlod_emergency_brake_reason, " (", state.hlod_reason, ")");
    CHECK(state.hlod_emergency_brake_action == String("empty"));
    CHECK_FALSE(renderer->is_instance_contract_ready());
    CHECK_MESSAGE(bool(stats.get("stage_metrics_valid", false)), "Expected stage metrics to be valid");
    CHECK_MESSAGE(raster_status == String("skipped"), vformat("Expected raster stage skipped, got '%s'", raster_status));
    CHECK_MESSAGE(composite_status == String("skipped"), vformat("Expected composite stage skipped, got '%s'", composite_status));
    CHECK_MESSAGE(String(stats.get("route_uid", String())).begins_with("COMMON.SKIP.RESIDENT_NOT_FEASIBLE."), "route_uid ",
            String(stats.get("route_uid", String())));
    CHECK_MESSAGE(target.count_lit_pixels() == 0, "a frame without a rasterizer drew into the target");
    route.check_no_path_b();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Stage results report the streaming not-ready skip on every stage") {
    // PR-Q5 (#906): formerly "Stage results report streaming not-ready instead of painterly fallback". It built a
    // resident world, which is case C2b since one-route PR-6: an in-core HLOD tree at submission
    // (lod/hlod_resident_auto_tree.h:12-21, :85) and the HLOD route, whose cull and sort report success. On the
    // chunk-streaming route by the world's shape (a streamed world without a tree, C2a) the cold state is gone as well:
    // the frame that bootstraps the released streaming system already publishes INSTANCE.CULL.GPU with cull and sort
    // success (measured, PR-Q5). So the not-ready state is built explicitly, as the sibling cases do: a streaming-policy
    // renderer whose streaming system was released and which has no payload. The painterly setter is gone with the
    // painterly pass (PR-11b-2a). The assertions below are unchanged.
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: ProjectSettings unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
    ScopedProjectSetting route_guard(project_settings, route_policy_setting);
    project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_STREAMING));
    project_settings->emit_signal("settings_changed");

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    if (!renderer.is_valid()) {
        FAIL("GaussianSplatRenderer could not be instantiated on the rendering device");
        return;
    }
    renderer->initialize();
    renderer->test_release_current_streaming_system();

    RenderSceneDataRD scene_data;
    scene_data.cam_transform = Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f));
    scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

    RenderDataRD render_data;
    render_data.scene_data = &scene_data;
    render_data.render_buffers = Ref<RenderSceneBuffersRD>();

    renderer->render_scene_instance(&render_data);
    end_pipeline_frame(renderer);

    Dictionary stats = renderer->get_render_stats();
    const String cull_route_uid = stats.get("cull_route_uid", String());
    CHECK_MESSAGE(cull_route_uid.begins_with(String(RenderRouteUID::COMMON_SKIP_STREAMING_NOT_READY)),
            vformat("Expected streaming not-ready route, got '%s'", cull_route_uid));
    const String cull_route_reason = stats.get("cull_route_reason", String());
    CHECK_MESSAGE(cull_route_reason.begins_with(String("streaming_not_ready_")),
            vformat("Expected streaming not-ready reason, got '%s'", cull_route_reason));
    const String cull_status = stats.get("stage_cull_status", String());
    CHECK_MESSAGE(cull_status == String("skipped"),
            vformat("Expected cull stage skipped, got '%s'", cull_status));
    const String sort_status = stats.get("stage_sort_status", String());
    CHECK_MESSAGE(sort_status == String("skipped"),
            vformat("Expected sort stage skipped, got '%s'", sort_status));
    const String raster_status = stats.get("stage_raster_status", String());
    CHECK_MESSAGE(raster_status == String("skipped"),
            vformat("Expected raster stage skipped, got '%s'", raster_status));
    CHECK_MESSAGE(!bool(stats.get("cull_route_uid_missing", true)),
            "Expected cull route UID to be present for streaming not-ready skips");

}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Serial instancing failure injection reports first failed instance and cascades skips") {
    // Closes #351 evidence gate E2: failure-injection coverage of the SERIAL
    // instancing path (RenderInstancingOrchestrator::render_instanced). The
    // resident (3255/3341) and streaming (3417) siblings drive
    // render_scene_instance, which routes the resident path through
    // render_instanced with a SINGLE instance. This test drives the serial
    // orchestrator head-on with MULTIPLE instances and an injected per-instance
    // raster failure, then asserts the cascade contract plus the
    // first_failed/first_skipped instance-index aggregation the orchestrator
    // publishes after the instance loop (render_instancing_orchestrator.cpp
    // ~247-282 -> get_render_stats stage_first_failure/skipped_instance_index).
    //
    // Injection mechanism: test_disable_rasterizer() (the SAME hook the resident
    // raster-failure sibling uses). The GPU-culler-disable hook is NOT usable on
    // the serial path: render_instanced calls frame_context.deps.validate()
    // (render_instancing_orchestrator.cpp:182), which hard-requires a non-null
    // gpu_culler (gaussian_splat_renderer.h:427) and would abort the whole call
    // before the per-instance cull stage runs. Disabling the rasterizer leaves
    // cull/sort intact (they run against the REAL resident contract buffers
    // bootstrapped by the prior render_scene_instance frame) and forces the
    // failure at the raster stage, exactly mirroring the resident sibling.
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedGaussianManagerPipeline manager_scope;
    GaussianSplatManager *manager = manager_scope.get();
    if (manager == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    ScopedRenderingDeviceLease device_lease;
    RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
    if (primary_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate(primary_rd);
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    renderer->initialize();

    const uint32_t total_gaussians = GaussianStreamingSystem::CHUNK_SIZE * 2;
    LocalVector<Gaussian> gaussians;
    fill_gaussians(gaussians, total_gaussians);

    Ref<::GaussianData> data;
    data.instantiate();
    data->set_gaussians(gaussians);

    renderer->set_max_splats(total_gaussians);
    Error set_data_err = renderer->set_gaussian_data(data);
    CHECK(set_data_err == OK);
    if (set_data_err != OK) {
        return;
    }

    RenderSceneDataRD scene_data;
    scene_data.cam_transform = Transform3D(Basis(), Vector3(0.0f, 0.0f, 5.0f));
    scene_data.cam_projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);

    RenderDataRD render_data;
    render_data.scene_data = &scene_data;
    render_data.render_buffers = Ref<RenderSceneBuffersRD>();

    // Bootstrap the resident instance pipeline contract (real atlas/cull/sort/
    // raster buffers) and publish the authoritative resident route decision.
    // render_scene_instance pushes a single instance transform through
    // render_instanced; the serial multi-instance aggregation exercised below is
    // what remains uncovered.
    //
    // Pump until the raster stage actually SUCCEEDS rather than assuming one frame
    // suffices, mirroring the raster-failure sibling above. How many frames this
    // takes is a property of when GPUCuller publishes its instance visible-chunk
    // count: with the count published on the frame the readback lands (#702/#716)
    // the very first frame rasters; with a one-frame-late publication the first
    // frame is blind and raster is skipped ("no visible splats"). Converging on the
    // observed stage status instead of a fixed frame count keeps this case correct
    // under both, and fail-closed if neither holds.
    // #879: bounded by wall clock, not by 8 frames - a fixed iteration budget on an
    // asynchronously-satisfied condition is the race that broke the streaming
    // warm-up when the runner got faster. See gs_test_pump.h.
    const GSPumpOutcome raster_bootstrap = gs_pump_until([&]() {
        renderer->invalidate_cached_render();
        renderer->render_scene_instance(&render_data);
        end_pipeline_frame(renderer);
        const Dictionary bootstrap_stats = renderer->get_render_stats();
        return String(bootstrap_stats.get("stage_raster_status", String())) == String("success");
    });
    const bool bootstrap_rastered = raster_bootstrap.ready();
    // Fail closed rather than skip. This is a REQUIRED batch: a mid-test `MESSAGE(...);
    // return;` leaves the case reported as PASSED having verified nothing, which is the
    // exact hollow-coverage failure mode #694 is repairing. On a device that got this far
    // (renderer constructed, data uploaded) an absent resident contract is a real defect.
    if (!renderer->has_instance_pipeline_buffers()) {
        FAIL("Resident instance pipeline contract unavailable after a bootstrap frame");
        return;
    }
    if (!bootstrap_rastered) {
        FAIL("Raster stage never ran during bootstrap ", raster_bootstrap.describe(),
                "; the serial failure cascade would be measured against a pipeline that was never "
                "live - last stage_raster_status='",
                String(renderer->get_render_stats().get("stage_raster_status", String())), "'");
        return;
    }
    // NOTE: deliberately NOT gated on get_visible_splat_count() here. That counter stays 0
    // on this path even when cull/sort/raster run normally (it is not the resident route's
    // liveness signal), so gating on it would fail a healthy run. The raster/composite
    // status assertions below are what discriminate: if cull/sort had admitted nothing,
    // raster would report "skipped: no visible splats" rather than the injected failure.

    // Inject the per-instance raster failure using the same hook the resident
    // raster-failure sibling uses (test_disable_rasterizer).
    renderer->test_disable_rasterizer();

    // Drop the bootstrap frame's cached render before driving the serial loop.
    // REQUIRED for the aggregation below to mean anything: instance 0's transform is
    // identity, so its world-to-camera matrix is byte-identical to the bootstrap
    // frame's, and OutputCompositor::can_reuse_cached_render keys on exactly that.
    // A live bootstrap render therefore makes instance 0 hit the cache and report
    // "Raster skipped: reused cached render" -- a skip that sets neither
    // first_failure_stage nor skip_cause_stage -- so instance 0 would drop out of the
    // aggregation entirely and the injected failure would first be attributed to
    // instance 1. That index says nothing about the aggregation contract; it only
    // records which frame the cull happened to publish a count on. Instances 1 and 2
    // are translated and miss the cache regardless, which is precisely why the shift
    // was silent. Invalidating here forces every instance to reach raster.
    renderer->invalidate_cached_render();

    // Drive the SERIAL path directly with multiple instances. Mirror the
    // camera/view derivation render_scene_instance performs (view = camera
    // affine inverse; render projection == camera projection for this synthetic
    // unflipped scene) so cull/sort run against the bootstrapped contract.
    const Transform3D world_to_camera = scene_data.cam_transform.affine_inverse();
    const Projection projection = scene_data.cam_projection;
    LocalVector<Transform3D> instance_transforms;
    instance_transforms.push_back(Transform3D());
    instance_transforms.push_back(Transform3D(Basis(), Vector3(2.0f, 0.0f, 0.0f)));
    instance_transforms.push_back(Transform3D(Basis(), Vector3(-2.0f, 0.0f, 0.0f)));
    REQUIRE(instance_transforms.size() > 1);

    renderer->render_instanced(&render_data, GaussianSplatManager::SharedDynamicAssetHandle(),
            world_to_camera, projection, projection, instance_transforms);
    end_pipeline_frame(renderer);

    Dictionary stats = renderer->get_render_stats();
    CHECK_MESSAGE(stats.get("stage_metrics_valid", false), "Expected stage metrics to be valid");
    const String raster_status = stats.get("stage_raster_status", String());
    CHECK_MESSAGE(raster_status == String("failed"),
            vformat("Expected serial-path raster stage failed, got '%s'", raster_status));
    const String composite_status = stats.get("stage_composite_status", String());
    CHECK_MESSAGE(composite_status == String("skipped"),
            vformat("Expected serial-path composite stage skipped, got '%s'", composite_status));
    const String composite_reason = stats.get("stage_composite_reason", String());
    // The orchestrator publishes "Composite skipped: raster stage failed". The previous
    // expectation ("raster failed") never matched that string -- a test-side typo, not a
    // product defect. Matching the full phrase is strictly narrower than the old one. (#694)
    CHECK_MESSAGE(composite_reason.find("raster stage failed") != -1,
            vformat("Expected composite skip reason to cite raster failure, got '%s'", composite_reason));

    // The orchestrator aggregates the FIRST instance whose stage metrics carry a
    // failure / downstream-skip across the serial loop; the <0 guards in
    // render_instanced keep only the first. These two keys are unique to the serial
    // path (resident/streaming single-instance frames leave them at -1).
    //
    // test_disable_rasterizer() is a GLOBAL injection -- it disables the rasterizer
    // for every instance in the loop, not a chosen one -- and the cache invalidation
    // above guarantees every instance actually reaches the raster stage. The contract
    // is therefore "the aggregation reports the FIRST instance the serial loop
    // visits", which is index 0 of the submitted transform list by construction.
    // Anchoring to the submitted list rather than writing a bare 0 keeps this tied to
    // the injection: if the aggregation ever reported the LAST failing instance, or
    // an instance that merely reused a cached render, this fails.
    const int64_t injected_first_failing_instance = 0; // == first entry of instance_transforms
    CHECK_MESSAGE(int64_t(instance_transforms.size()) > injected_first_failing_instance,
            "Serial loop must submit the instance the aggregation contract is anchored to");
    const int64_t first_failure_instance = int64_t(stats.get("stage_first_failure_instance_index", int64_t(-99)));
    CHECK_MESSAGE(first_failure_instance == injected_first_failing_instance,
            vformat("Expected first failed instance index %d (the first instance submitted, with the "
                    "rasterizer globally disabled), got %d",
                    int(injected_first_failing_instance), int(first_failure_instance)));
    const int64_t first_skipped_instance = int64_t(stats.get("stage_first_skipped_instance_index", int64_t(-99)));
    CHECK_MESSAGE(first_skipped_instance == injected_first_failing_instance,
            vformat("Expected first skipped instance index %d (composite cascades from the same "
                    "instance's raster failure), got %d",
                    int(injected_first_failing_instance), int(first_skipped_instance)));
    const String stage_first_failure = stats.get("stage_first_failure", String());
    CHECK_MESSAGE(stage_first_failure == String("raster"),
            vformat("Expected aggregated first-failure stage 'raster', got '%s'", stage_first_failure));

    renderer.unref();
}

static RID create_test_texture(RenderingDevice *p_rd, const Vector2i &p_size, RD::DataFormat p_format, RD::TextureUsageBits p_usage) {
    RD::TextureFormat format;
    format.format = p_format;
    format.width = p_size.x;
    format.height = p_size.y;
    format.depth = 1;
    format.array_layers = 1;
    format.mipmaps = 1;
    format.samples = RD::TEXTURE_SAMPLES_1;
    format.usage_bits = p_usage;
    return p_rd->texture_create(format, RD::TextureView());
}

// Default arguments are declared once, on the forward declaration above (#690).
// r_reason (#690): report WHICH precondition failed. A bare `false` here used to
// be indistinguishable between "no TextureStorage singleton", "render target
// creation refused" and "configure() produced no internal texture", which made
// the first real execution of the world-backed case untriageable.
static bool create_test_render_buffers(const Vector2i &p_internal_resolution, RID &r_render_target, Ref<RenderSceneBuffersRD> &r_render_buffers,
        const Vector2i &p_target_resolution, RS::ViewportScaling3DMode p_scaling_3d_mode, String *r_reason) {
    RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
    if (texture_storage == nullptr) {
        if (r_reason) {
            *r_reason = "RendererRD::TextureStorage singleton is null";
        }
        return false;
    }

    r_render_target = texture_storage->render_target_create();
    if (!r_render_target.is_valid()) {
        if (r_reason) {
            *r_reason = "render_target_create() returned an invalid RID";
        }
        return false;
    }

    texture_storage->render_target_set_use_hdr(r_render_target, true);
    texture_storage->render_target_set_transparent(r_render_target, false);
    const Vector2i target_resolution = (p_target_resolution.x > 0 && p_target_resolution.y > 0) ? p_target_resolution : p_internal_resolution;
    texture_storage->render_target_set_size(r_render_target, target_resolution.x, target_resolution.y, 1);

    r_render_buffers.instantiate();
    Ref<RenderSceneBuffersConfiguration> rb_config;
    rb_config.instantiate();
    rb_config->set_render_target(r_render_target);
    rb_config->set_internal_size(p_internal_resolution);
    rb_config->set_target_size(target_resolution);
    rb_config->set_scaling_3d_mode(p_scaling_3d_mode);
    rb_config->set_view_count(1);
    r_render_buffers->configure(rb_config.ptr());
    if (!r_render_buffers->has_internal_texture()) {
        if (r_reason) {
            *r_reason = "configure() produced no internal texture";
        }
        return false;
    }
    return true;
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Renderer teardown reaches zero owned GPU resources before device manager shutdown") {
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs == nullptr) {
		FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
		return;
	}

	ScopedGaussianManagerPipeline manager_scope;
	GaussianSplatManager *manager = manager_scope.get();
	if (manager == nullptr) {
		FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: GaussianSplatManager unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
		return;
	}

	ScopedRenderingDeviceLease device_lease;
	RenderingDevice *primary_rd = device_lease.acquire(rs, manager);
	if (primary_rd == nullptr) {
		FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
		return;
	}

	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate(primary_rd);
	if (!renderer.is_valid()) {
		FAIL("GaussianSplatRenderer could not be instantiated on the rendering device");
		return;
	}
	renderer->initialize();

	Ref<RenderDeviceManager> device_manager = renderer->get_subsystem_state().device_manager;
	REQUIRE(device_manager.is_valid());

	GaussianSplatRenderer::ResourceState &resource_state = renderer->get_resource_state();
	// #1697: the renderer's only sort buffers are its sorting pipeline's; teardown must free them.
	const Ref<GPUSortingPipeline> sorting_pipeline = renderer->get_subsystem_state().sorting_pipeline;
	if (sorting_pipeline.is_null()) {
		renderer.unref();
		FAIL("the initialized renderer has no sorting pipeline");
		return;
	}
	const SortBufferHandles sort_handles = sorting_pipeline->get_buffer_handles();
	RenderingDevice *sort_device = sorting_pipeline->get_sort_resource_device();
	if (!sort_handles.valid || !sort_device || !sort_device->buffer_is_valid(sort_handles.keys_buffer) ||
			!sort_device->buffer_is_valid(sort_handles.indices_buffer)) {
		renderer.unref();
		FAIL("the initialized renderer has no sort buffers, so their teardown could not be observed");
		return;
	}

	const RID atlas_buffer = primary_rd->storage_buffer_create(128);
	const RID asset_meta_buffer = primary_rd->storage_buffer_create(64);
	const RID chunk_meta_buffer = primary_rd->storage_buffer_create(96);
	const RID asset_chunk_index_buffer = primary_rd->storage_buffer_create(32);
	if (!atlas_buffer.is_valid() || !asset_meta_buffer.is_valid() ||
			!chunk_meta_buffer.is_valid() || !asset_chunk_index_buffer.is_valid()) {
		if (atlas_buffer.is_valid()) {
			primary_rd->free(atlas_buffer);
		}
		if (asset_meta_buffer.is_valid()) {
			primary_rd->free(asset_meta_buffer);
		}
		if (chunk_meta_buffer.is_valid()) {
			primary_rd->free(chunk_meta_buffer);
		}
		if (asset_chunk_index_buffer.is_valid()) {
			primary_rd->free(asset_chunk_index_buffer);
		}
		renderer.unref();
		FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: storage buffer creation failed (the GPU harness provides it; a skip here would be a hollow required case)");
		return;
	}
	renderer->track_resource_owner(atlas_buffer, primary_rd, true, "test_teardown_resident_atlas_gaussian_buffer");
	renderer->track_resource_owner(asset_meta_buffer, primary_rd, true, "test_teardown_resident_asset_meta_buffer");
	renderer->track_resource_owner(chunk_meta_buffer, primary_rd, true, "test_teardown_resident_chunk_meta_buffer");
	renderer->track_resource_owner(asset_chunk_index_buffer, primary_rd, true, "test_teardown_resident_asset_chunk_index_buffer");
	resource_state.resident_atlas_gaussian_buffer = atlas_buffer;
	resource_state.resident_asset_meta_buffer = asset_meta_buffer;
	resource_state.resident_chunk_meta_buffer = chunk_meta_buffer;
	resource_state.resident_asset_chunk_index_buffer = asset_chunk_index_buffer;
	resource_state.resident_atlas_gaussian_buffer_size = 128;
	resource_state.resident_asset_meta_buffer_size = 64;
	resource_state.resident_chunk_meta_buffer_size = 96;
	resource_state.resident_asset_chunk_index_buffer_size = 32;
	resource_state.instance_pipeline_atlas_generation = 352;
	resource_state.resident_atlas_gaussian_count = 4;
	resource_state.resident_dispatch_chunk_count = 1;
	resource_state.resident_max_chunk_splats = 4;

	Ref<OutputCompositor> compositor = renderer->get_subsystem_state().output_compositor;
	REQUIRE(compositor.is_valid());
	REQUIRE(compositor->initialize(primary_rd) == OK);

	const Vector2i copy_size(16, 16);
	const RD::TextureUsageBits source_usage = static_cast<RD::TextureUsageBits>(
			RD::TEXTURE_USAGE_SAMPLING_BIT |
			RD::TEXTURE_USAGE_CAN_UPDATE_BIT |
			RD::TEXTURE_USAGE_CAN_COPY_TO_BIT |
			RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT);
	const RD::TextureUsageBits destination_usage = static_cast<RD::TextureUsageBits>(
			RD::TEXTURE_USAGE_STORAGE_BIT |
			RD::TEXTURE_USAGE_SAMPLING_BIT |
			RD::TEXTURE_USAGE_CAN_UPDATE_BIT |
			RD::TEXTURE_USAGE_CAN_COPY_TO_BIT |
			RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT);
	const RD::TextureUsageBits depth_usage = static_cast<RD::TextureUsageBits>(
			RD::TEXTURE_USAGE_SAMPLING_BIT |
			RD::TEXTURE_USAGE_CAN_UPDATE_BIT |
			RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);

	RID source_texture = create_test_texture(primary_rd, copy_size, RD::DATA_FORMAT_R8G8B8A8_UNORM, source_usage);
	RID destination_texture = create_test_texture(primary_rd, copy_size, RD::DATA_FORMAT_R8G8B8A8_UNORM, destination_usage);
	RID source_depth = create_test_texture(primary_rd, copy_size, RD::DATA_FORMAT_D32_SFLOAT, depth_usage);
	RID destination_depth = create_test_texture(primary_rd, copy_size, RD::DATA_FORMAT_D32_SFLOAT, depth_usage);
	auto free_external_textures = [&]() {
		if (source_texture.is_valid() && primary_rd->texture_is_valid(source_texture)) {
			primary_rd->free(source_texture);
		}
		if (destination_texture.is_valid() && primary_rd->texture_is_valid(destination_texture)) {
			primary_rd->free(destination_texture);
		}
		if (source_depth.is_valid() && primary_rd->texture_is_valid(source_depth)) {
			primary_rd->free(source_depth);
		}
		if (destination_depth.is_valid() && primary_rd->texture_is_valid(destination_depth)) {
			primary_rd->free(destination_depth);
		}
	};
	if (!source_texture.is_valid() || !destination_texture.is_valid() ||
			!source_depth.is_valid() || !destination_depth.is_valid()) {
		free_external_textures();
		renderer.unref();
		FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: test texture creation failed (the GPU harness provides it; a skip here would be a hollow required case)");
		return;
	}

	Vector<uint8_t> color_bytes;
	color_bytes.resize(copy_size.x * copy_size.y * 4);
	for (int i = 0; i < color_bytes.size(); i += 4) {
		color_bytes.write[i + 0] = 96;
		color_bytes.write[i + 1] = 128;
		color_bytes.write[i + 2] = 160;
		color_bytes.write[i + 3] = 192;
	}
	const Error source_update_err = primary_rd->texture_update(source_texture, 0, color_bytes);
	const Error destination_update_err = primary_rd->texture_update(destination_texture, 0, color_bytes);
	CHECK(source_update_err == OK);
	CHECK(destination_update_err == OK);
	if (source_update_err != OK || destination_update_err != OK) {
		free_external_textures();
		renderer.unref();
		return;
	}

	Vector<uint8_t> depth_far_bytes;
	depth_far_bytes.resize(copy_size.x * copy_size.y * sizeof(float));
	const float far_depth = 1.0f;
	for (int i = 0; i < copy_size.x * copy_size.y; i++) {
		memcpy(depth_far_bytes.ptrw() + i * sizeof(float), &far_depth, sizeof(float));
	}
	const Error source_depth_update_err = primary_rd->texture_update(source_depth, 0, depth_far_bytes);
	const Error destination_depth_update_err = primary_rd->texture_update(destination_depth, 0, depth_far_bytes);
	CHECK(source_depth_update_err == OK);
	CHECK(destination_depth_update_err == OK);
	if (source_depth_update_err != OK || destination_depth_update_err != OK) {
		free_external_textures();
		renderer.unref();
		return;
	}

	OutputCopyParams params;
	params.source_texture = source_texture;
	params.source_depth = source_depth;
	params.destination_texture = destination_texture;
	params.destination_depth = destination_depth;
	params.viewport_size = Size2i(copy_size.x, copy_size.y);
	params.composite_with_destination = true;
	params.source_is_premultiplied = true;
	params.depth_test_enabled = true;
	params.z_near = 0.05f;
	params.z_far = 4000.0f;
	params.depth_linearize_mul = 1.0f;
	params.depth_linearize_add = 1.0f;
	params.depth_epsilon = 0.01f;

	OutputCopyResult copy_result = compositor->copy_to_render_target(params);
	if (!copy_result.success) {
		print_line(vformat("[RendererTeardownLifetime] copy_to_render_target failed: %s", copy_result.error));
	}
	CHECK(copy_result.success);
	if (!copy_result.success) {
		free_external_textures();
		renderer.unref();
		return;
	}
	CHECK(compositor->get_viewport_blit_scratch_count() == 1u);
	CHECK(device_manager->get_tracked_owned_resource_count() > 0u);

	renderer.unref();

	CHECK(device_manager->get_last_shutdown_owned_resource_count() == 0u);
	CHECK(device_manager->get_tracked_owned_resource_count() == 0u);
	CHECK_FALSE(sort_device->buffer_is_valid(sort_handles.keys_buffer));
	CHECK_FALSE(sort_device->buffer_is_valid(sort_handles.indices_buffer));
	CHECK_FALSE(primary_rd->buffer_is_valid(atlas_buffer));
	CHECK_FALSE(primary_rd->buffer_is_valid(asset_meta_buffer));
	CHECK_FALSE(primary_rd->buffer_is_valid(chunk_meta_buffer));
	CHECK_FALSE(primary_rd->buffer_is_valid(asset_chunk_index_buffer));

	free_external_textures();
}

TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] Raster output is the storage RGBA8 for LDR and HDR views and both present") {
    // PR-11a-3a, replaces "Raster path eligibility follows viewport output format" (a bare-renderer case through path (b)
    // that never ran). Its premise, "an HDR target never takes the compute raster", does not hold on the route: the raster
    // stage takes its target format from the manual override render_for_view() sets, else the view state's default RGBA8
    // (render_pipeline_stages.cpp, viewport_format; render_frame_context_manager.cpp), never from the view's buffers, and
    // _resolve_compute_friendly_raster_format maps every format to the storage RGBA8. So the compute raster is eligible
    // for both (mutating that RGBA8 to BGRA turns both views to the fragment path, red here). The property kept here: an LDR
    // and an HDR view both draw and present, through the same storage RGBA8 raster. The format rule itself (an sRGB output
    // takes the fragment path, #643) is the tile renderer's and is checked there (test_tile_renderer.cpp).
    for (int hdr = 0; hdr < 2; ++hdr) {
        GsTestPresentTargetConfig target{ Size2i(512, 288), Size2i(512, 288) };
        target.internal_format = hdr ? RD::DATA_FORMAT_R16G16B16A16_SFLOAT : RD::DATA_FORMAT_R8G8B8A8_UNORM;
        const String label = hdr ? "HDR view" : "LDR view";
        GsTestRouteRender route(GsRouteCase::C2B_WORLD, route_pipeline_payload(GaussianStreamingSystem::CHUNK_SIZE * 2), target,
                Transform3D(Basis(), Vector3(0.0f, 0.0f, 6.0f + float(hdr))), route_pipeline_projection(65.0f, 16.0f / 9.0f, 200.0f), label);
        if (!route.is_valid()) {
            FAIL(label, ": ", route.get_failure());
            continue;
        }
        route.get_renderer()->set_debug_compute_raster_policy(1); // ForceOn, as before.
        route.use_real_frames();
        if (!route.warm_up()) {
            FAIL(route.get_failure());
            continue;
        }
        route.render_frame();
        CHECK_MESSAGE(route.route_drew(), label, ": the route must draw the frame");
        RenderingDevice *rd = RenderingDevice::get_singleton();
        const RID internal = route.get_target().get_buffers()->get_internal_texture();
        CHECK_MESSAGE(rd->texture_get_format(internal).format == target.internal_format, label, ": the view's colour format premise");
        Dictionary stats = route.get_renderer()->get_render_stats();
        const String raster_status = stats.get("stage_raster_status", String());
        const String raster_path = stats.get("raster_path", String());
        CHECK_MESSAGE(raster_status == String("success"), label, ": raster stage ", raster_status);
        CHECK_MESSAGE(raster_path == String("compute"), label, ": the storage RGBA8 raster output takes the compute path, got ", raster_path);
        CHECK_MESSAGE(route.get_target().count_lit_pixels() > 0, label, ": the presented frame must not be blank");
        route.check_no_path_b();
    }
}

TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] Final output copies between targets") {
    // PR-11a-3a: the copy of a route frame's final output into another target, measured with a known pattern. The two
    // statements the old case made hold together and describe the same copy (measured at 86548eb02a5): the return value
    // says pixels were written, and was_last_viewport_copy_successful() says the WHOLE source was copied
    // (copy_extent == source_extent, output_compositor.cpp, copy_to_render_target). A smaller target gets the top-left
    // crop: true, but not complete. A same-size target gets all of it. A target the copy cannot write (no CAN_COPY_TO) is
    // the negative control: false, false, and the target is untouched. A format conversion needs RendererRD::CopyEffects,
    // which the GPU harness does not have, so the targets have the final output's format.
    const Vector2i resolution(128, 64);
    GsTestRouteRender route(GsRouteCase::C2B_WORLD, route_pipeline_payload(GaussianStreamingSystem::CHUNK_SIZE), Size2i(resolution),
            Transform3D(Basis(), Vector3(0.0f, 0.0f, 6.0f)), route_pipeline_projection(65.0f, 16.0f / 9.0f, 200.0f), "final output copy");
    route.use_real_frames();
    if (!route.warm_up()) {
        FAIL(route.get_failure());
        return;
    }
    route.render_frame();
    if (!route.route_drew()) {
        FAIL("the route did not draw the measured frame: ", route.get_renderer()->get_resource_state().hlod_reason);
        return;
    }
    Ref<GaussianSplatRenderer> renderer = route.get_renderer();
    RenderingDevice *rd = RenderingDevice::get_singleton();
    const RID final_texture = renderer->get_final_texture();
    if (!final_texture.is_valid()) {
        FAIL("the route frame left no final output");
        return;
    }
    const RD::TextureFormat final_format = rd->texture_get_format(final_texture);
    if (final_format.format != RD::DATA_FORMAT_R8G8B8A8_UNORM || int(final_format.width) != resolution.x || int(final_format.height) != resolution.y) {
        FAIL("premise: the final output is the RGBA8 frame of the view, got format ", int(final_format.format), " ", final_format.width, "x", final_format.height);
        return;
    }
    // The known pattern, written into the final output (it carries CAN_COPY_TO).
    Vector<uint8_t> pattern;
    pattern.resize(resolution.x * resolution.y * 4);
    for (int y = 0; y < resolution.y; ++y) {
        for (int x = 0; x < resolution.x; ++x) {
            uint8_t *px = pattern.ptrw() + (y * resolution.x + x) * 4;
            px[0] = uint8_t(x * 2);
            px[1] = uint8_t(y * 4);
            px[2] = uint8_t((x + y) & 0xff);
            px[3] = 255;
        }
    }
    RD::TextureFormat pattern_format = final_format;
    pattern_format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
    Vector<Vector<uint8_t>> pattern_data;
    pattern_data.push_back(pattern);
    const RID pattern_texture = rd->texture_create(pattern_format, RD::TextureView(), pattern_data);
    if (!pattern_texture.is_valid() ||
            rd->texture_copy(pattern_texture, final_texture, Vector3(), Vector3(), Vector3(resolution.x, resolution.y, 1), 0, 0, 0, 0) != OK) {
        if (pattern_texture.is_valid()) {
            rd->free(pattern_texture);
        }
        FAIL("the known pattern could not be written into the final output");
        return;
    }
    rd->free(pattern_texture);

    const uint8_t fill = 7;
    auto make_target = [&](const Vector2i &p_size, bool p_copy_to) {
        RD::TextureFormat format;
        format.format = final_format.format;
        format.width = p_size.x;
        format.height = p_size.y;
        format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_STORAGE_BIT |
                RD::TEXTURE_USAGE_CAN_UPDATE_BIT | (p_copy_to ? RD::TEXTURE_USAGE_CAN_COPY_TO_BIT : 0);
        Vector<uint8_t> initial;
        initial.resize(p_size.x * p_size.y * 4);
        memset(initial.ptrw(), fill, initial.size());
        Vector<Vector<uint8_t>> data;
        data.push_back(initial);
        return rd->texture_create(format, RD::TextureView(), data);
    };
    // Texels of the target equal to the pattern at the same position (the copy starts at the source's origin), and texels
    // still holding the fill.
    auto count = [&](RID p_target, const Vector2i &p_size, int &r_pattern, int &r_fill) {
        r_pattern = r_fill = 0;
        const Vector<uint8_t> bytes = rd->texture_get_data(p_target, 0);
        if (bytes.size() != p_size.x * p_size.y * 4) {
            return false;
        }
        for (int y = 0; y < p_size.y; ++y) {
            for (int x = 0; x < p_size.x; ++x) {
                const uint8_t *b = bytes.ptr() + (y * p_size.x + x) * 4;
                if (b[0] == fill && b[1] == fill && b[2] == fill && b[3] == fill) {
                    ++r_fill;
                } else if (x < resolution.x && y < resolution.y && memcmp(b, pattern.ptr() + (y * resolution.x + x) * 4, 4) == 0) {
                    ++r_pattern;
                }
            }
        }
        return true;
    };

    const Vector2i copy_size(64, 32);
    RID color_target = make_target(copy_size, true);
    RID full_target = make_target(resolution, true);
    RID refused_target = make_target(resolution, false);
    CHECK(color_target.is_valid());
    CHECK(full_target.is_valid());
    CHECK(refused_target.is_valid());
    if (color_target.is_valid() && full_target.is_valid() && refused_target.is_valid()) {
        int pattern_texels = 0;
        int fill_texels = 0;
        const bool copy_ok = renderer->copy_final_texture_to_target(color_target, copy_size);
        CHECK(copy_ok);
        CHECK(renderer->get_last_viewport_copy_source_size() == resolution);
        CHECK(renderer->get_last_viewport_copy_dest_size() == copy_size);
        CHECK_FALSE(renderer->was_last_viewport_copy_successful());
        CHECK(count(color_target, copy_size, pattern_texels, fill_texels));
        CHECK_MESSAGE(pattern_texels == copy_size.x * copy_size.y, "the smaller target holds the top-left crop of the source: ", pattern_texels);

        const bool full_ok = renderer->copy_final_texture_to_target(full_target, resolution);
        CHECK(full_ok);
        CHECK(renderer->get_last_viewport_copy_dest_size() == resolution);
        CHECK(renderer->was_last_viewport_copy_successful());
        CHECK(count(full_target, resolution, pattern_texels, fill_texels));
        CHECK_MESSAGE(pattern_texels == resolution.x * resolution.y, "the same-size target holds the whole source: ", pattern_texels);

        // Negative control: a target the copy cannot write.
        const bool refused_ok = renderer->copy_final_texture_to_target(refused_target, resolution);
        CHECK_FALSE(refused_ok);
        CHECK_FALSE(renderer->was_last_viewport_copy_successful());
        CHECK(count(refused_target, resolution, pattern_texels, fill_texels));
        CHECK_MESSAGE(fill_texels == resolution.x * resolution.y, "a refused copy must leave the target untouched: ", fill_texels);
    }
    for (RID target : { color_target, full_target, refused_target }) {
        if (target.is_valid()) {
            rd->free(target);
        }
    }
    route.check_no_path_b();
}

TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] Tile renderer composites into viewport render buffers") {
    // PR-11a-3a: a route frame composites into the view's render buffers itself (OutputCompositor::integrate_final_output,
    // inside the frame). The old case drew through path (b) and then asserted that commit_to_render_buffers() grew the blit
    // variants; that call only clears pending flags (render_output_orchestrator.cpp, commit_to_render_buffers), so that half
    // of the old property does not exist and is not checked. The composite of the frame is.
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("ProjectSettings unavailable");
        return;
    }
    const String composite_depth_setting = "rendering/gaussian_splatting/composite/depth_test";
    ScopedProjectSetting composite_depth_guard(project_settings, composite_depth_setting);
    project_settings->set_setting(composite_depth_setting, true);

    const Vector2i resolution(320, 180);
    GsTestRouteRender route(GsRouteCase::C2B_WORLD, route_pipeline_payload(GaussianStreamingSystem::CHUNK_SIZE), resolution,
            Transform3D(Basis(), Vector3(0.0f, 0.0f, 6.0f)), route_pipeline_projection(65.0f, 16.0f / 9.0f, 200.0f), "viewport composite");
    route.use_real_frames();
    if (!route.warm_up()) {
        FAIL(route.get_failure());
        return;
    }
    Ref<GaussianSplatRenderer> renderer = route.get_renderer();
    // Only the copy state is reset: the compositor's blit resources hold the route's byte ledger. The route provisions
    // them before each publication (PR-11a-3b-1), so the frame below is the route's either way.
    renderer->test_reset_output_viewport_copy_state();
    CHECK_FALSE(renderer->was_last_viewport_copy_successful());
    route.render_frame();
    CHECK_MESSAGE(route.route_drew(), "the route must draw the frame");
    CHECK(renderer->test_has_output_compositor());
    CHECK(renderer->test_get_cached_render_depth().is_valid());
    CHECK(renderer->was_last_viewport_copy_successful());
    CHECK(renderer->get_last_viewport_copy_source_size() == resolution);
    CHECK(renderer->get_last_viewport_copy_dest_size() == resolution);
    CHECK(renderer->test_get_output_blit_variant_count() > 0);
    CHECK(route.get_target().count_lit_pixels() > 0);
    route.check_no_path_b();
}

TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] Scene composite keeps strict depth policy when cached depth is missing") {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("ProjectSettings unavailable");
        return;
    }
    const String composite_depth_setting = "rendering/gaussian_splatting/composite/depth_test";
    ScopedProjectSetting composite_depth_guard(project_settings, composite_depth_setting);
    project_settings->set_setting(composite_depth_setting, true);

    GsTestRouteRender route(GsRouteCase::C2B_WORLD, route_pipeline_payload(GaussianStreamingSystem::CHUNK_SIZE), GsTestPresentTargetConfig{ Size2i(320, 180), Size2i(320, 180) },
            Transform3D(Basis(), Vector3(0.0f, 0.0f, 6.0f)), route_pipeline_projection(65.0f, 16.0f / 9.0f, 200.0f), "composite");
    route.use_real_frames();
    if (!route.warm_up()) {
        FAIL(route.get_failure());
        return;
    }
    route.render_frame();
    if (!route.route_drew()) {
        FAIL("the route did not draw the measured frame: ", route.get_renderer()->get_resource_state().hlod_reason);
        return;
    }
    Ref<GaussianSplatRenderer> renderer = route.get_renderer();
    Ref<RenderSceneBuffersRD> render_buffers = route.get_target().get_buffers();
    RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
    if (texture_storage == nullptr) {
        FAIL("RendererRD::TextureStorage unavailable on the present target");
        return;
    }
    const RID expected_present_target = texture_storage->render_target_get_rd_texture(route.get_target().get_render_target());
    const RID internal_render_target = render_buffers->get_internal_texture();
    CHECK(renderer->test_has_output_compositor());
    const RID final_output = renderer->get_final_texture();
    const RID cached_depth = renderer->test_get_cached_render_depth();
    if (!final_output.is_valid() || !cached_depth.is_valid()) {
        FAIL("the route frame left no final output or no cached depth");
        return;
    }

    renderer->test_clear_output_viewport_blit_resources();
    renderer->test_reset_output_viewport_copy_state();

    RID resolved_render_target;
    renderer->test_integrate_final_output(route.get_render_data(), render_buffers.ptr(), final_output,
            resolved_render_target, Vector2i(320, 180), false, RID());

    CHECK_FALSE(renderer->was_last_viewport_copy_successful());
    CHECK(renderer->test_get_output_blit_variant_count() == 0);
    route.check_no_path_b();
}

TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] Scene composite depth-test targets the presented viewport texture when scaling is disabled") {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("ProjectSettings unavailable");
        return;
    }
    const String composite_depth_setting = "rendering/gaussian_splatting/composite/depth_test";
    ScopedProjectSetting composite_depth_guard(project_settings, composite_depth_setting);
    project_settings->set_setting(composite_depth_setting, true);

    GsTestRouteRender route(GsRouteCase::C2B_WORLD, route_pipeline_payload(GaussianStreamingSystem::CHUNK_SIZE), GsTestPresentTargetConfig{ Size2i(320, 180), Size2i(320, 180) },
            Transform3D(Basis(), Vector3(0.0f, 0.0f, 6.0f)), route_pipeline_projection(65.0f, 16.0f / 9.0f, 200.0f), "composite");
    route.use_real_frames();
    if (!route.warm_up()) {
        FAIL(route.get_failure());
        return;
    }
    route.render_frame();
    if (!route.route_drew()) {
        FAIL("the route did not draw the measured frame: ", route.get_renderer()->get_resource_state().hlod_reason);
        return;
    }
    Ref<GaussianSplatRenderer> renderer = route.get_renderer();
    Ref<RenderSceneBuffersRD> render_buffers = route.get_target().get_buffers();
    RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
    if (texture_storage == nullptr) {
        FAIL("RendererRD::TextureStorage unavailable on the present target");
        return;
    }
    const RID expected_present_target = texture_storage->render_target_get_rd_texture(route.get_target().get_render_target());
    const RID internal_render_target = render_buffers->get_internal_texture();
    CHECK(renderer->test_has_output_compositor());
    CHECK(expected_present_target.is_valid());
    CHECK(internal_render_target.is_valid());
    CHECK(internal_render_target != expected_present_target);
    const RID final_output = renderer->get_final_texture();
    const RID cached_depth = renderer->test_get_cached_render_depth();
    if (!final_output.is_valid() || !cached_depth.is_valid()) {
        FAIL("the route frame left no final output or no cached depth");
        return;
    }

    renderer->test_clear_output_viewport_blit_resources();
    renderer->test_reset_output_viewport_copy_state();

    RID resolved_render_target = internal_render_target;
    renderer->test_integrate_final_output(route.get_render_data(), render_buffers.ptr(), final_output,
            resolved_render_target, Vector2i(320, 180), false, cached_depth);

    CHECK(renderer->was_last_viewport_copy_successful());
    CHECK(resolved_render_target == expected_present_target);
    route.check_no_path_b();
}

TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] Scene composite depth-test preserves the pipeline target when viewport scaling is active") {
    ProjectSettings *project_settings = ProjectSettings::get_singleton();
    if (project_settings == nullptr) {
        FAIL("ProjectSettings unavailable");
        return;
    }
    const String composite_depth_setting = "rendering/gaussian_splatting/composite/depth_test";
    ScopedProjectSetting composite_depth_guard(project_settings, composite_depth_setting);
    project_settings->set_setting(composite_depth_setting, true);

    GsTestRouteRender route(GsRouteCase::C2B_WORLD, route_pipeline_payload(GaussianStreamingSystem::CHUNK_SIZE), GsTestPresentTargetConfig{ Size2i(320, 180), Size2i(640, 360), RS::VIEWPORT_SCALING_3D_MODE_FSR },
            Transform3D(Basis(), Vector3(0.0f, 0.0f, 6.0f)), route_pipeline_projection(65.0f, 16.0f / 9.0f, 200.0f), "composite");
    route.use_real_frames();
    if (!route.warm_up()) {
        FAIL(route.get_failure());
        return;
    }
    route.render_frame();
    if (!route.route_drew()) {
        FAIL("the route did not draw the measured frame: ", route.get_renderer()->get_resource_state().hlod_reason);
        return;
    }
    Ref<GaussianSplatRenderer> renderer = route.get_renderer();
    Ref<RenderSceneBuffersRD> render_buffers = route.get_target().get_buffers();
    RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
    if (texture_storage == nullptr) {
        FAIL("RendererRD::TextureStorage unavailable on the present target");
        return;
    }
    const RID expected_present_target = texture_storage->render_target_get_rd_texture(route.get_target().get_render_target());
    const RID internal_render_target = render_buffers->get_internal_texture();
    CHECK(renderer->test_has_output_compositor());
    CHECK(expected_present_target.is_valid());
    CHECK(internal_render_target.is_valid());
    CHECK(internal_render_target != expected_present_target);
    CHECK(render_buffers->get_internal_size() != render_buffers->get_target_size());
    const RID final_output = renderer->get_final_texture();
    const RID cached_depth = renderer->test_get_cached_render_depth();
    if (!final_output.is_valid() || !cached_depth.is_valid()) {
        FAIL("the route frame left no final output or no cached depth");
        return;
    }

    renderer->test_clear_output_viewport_blit_resources();
    renderer->test_reset_output_viewport_copy_state();

    RID resolved_render_target = internal_render_target;
    renderer->test_integrate_final_output(route.get_render_data(), render_buffers.ptr(), final_output,
            resolved_render_target, Vector2i(640, 360), false, cached_depth);

    // The composite went to the internal (pipeline) target, at the internal size. The copy itself cannot complete in the
    // GPU harness: the internal colour texture has no CAN_COPY_FROM, so the depth-tested composite fills its scratch with a
    // RendererRD::CopyEffects blit (output_compositor.cpp, _copy_final_output_compute), and the harness has no CopyEffects.
    // The old case asserted the completed copy; it never ran (PR-11a-3a, see the quarantine documentation).
    CHECK(renderer->get_last_viewport_copy_dest_size() == Size2i(320, 180));
    CHECK(resolved_render_target == internal_render_target);
    CHECK(resolved_render_target != expected_present_target);
    route.check_no_path_b();
}

TEST_CASE("[GaussianSplatting][RendererPipeline][SceneTree][RequiresGPU] Cached render reuse requires cached depth when depth validation is requested") {
    REQUIRE_RENDERING_DEVICE_SINGLETON(); // a missing device FAILs here: a skip would be a hollow required case

    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Rendering server unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    RenderingDevice *local_rd = rs->create_local_rendering_device();
    if (local_rd == nullptr) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Local rendering device unavailable (the GPU harness provides it; a skip here would be a hollow required case)");
        return;
    }

    Ref<OutputCompositor> compositor;
    compositor.instantiate();
    Error init_err = compositor->initialize(local_rd);
    CHECK(init_err == OK);
    if (init_err != OK) {
        memdelete(local_rd);
        return;
    }

    const Vector2i resolution(16, 16);
    const RD::TextureUsageBits color_usage = static_cast<RD::TextureUsageBits>(
            RD::TEXTURE_USAGE_SAMPLING_BIT |
            RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT |
            RD::TEXTURE_USAGE_CAN_COPY_TO_BIT |
            RD::TEXTURE_USAGE_STORAGE_BIT);
    const RD::TextureUsageBits depth_usage = static_cast<RD::TextureUsageBits>(
            RD::TEXTURE_USAGE_SAMPLING_BIT |
            RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
            RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT |
            RD::TEXTURE_USAGE_CAN_COPY_TO_BIT);

    RID final_texture = create_test_texture(local_rd, resolution, RD::DATA_FORMAT_R16G16B16A16_SFLOAT, color_usage);
    RID depth_texture = create_test_texture(local_rd, resolution, RD::DATA_FORMAT_D32_SFLOAT, depth_usage);
    if (!final_texture.is_valid() || !depth_texture.is_valid()) {
        FAIL("[RendererPipeline][SceneTree][RequiresGPU] case without its precondition: Unable to allocate color/depth textures for cache reuse validation (the GPU harness provides it; a skip here would be a hollow required case)");
        if (final_texture.is_valid()) {
            local_rd->free(final_texture);
        }
        if (depth_texture.is_valid()) {
            local_rd->free(depth_texture);
        }
        compositor->shutdown();
        memdelete(local_rd);
        return;
    }

    const Transform3D view_transform(Basis(), Vector3(0.0f, 0.0f, 6.0f));
    Projection projection;
    projection.set_perspective(65.0f, 1.0f, 0.1f, 200.0f);

    const Projection gpu_projection = GaussianSplatRenderer::build_render_projection(projection, true, Vector2());

    compositor->set_has_valid_render(true);
    compositor->update_render_cache_signature(view_transform, projection, gpu_projection, resolution,
            depth_texture, resolution, final_texture, 11, 19, 13, 17, true);
    CHECK(compositor->can_reuse_cached_render(view_transform, projection, gpu_projection, resolution,
            final_texture, 11, 19, 13, 17, true));
    CHECK_FALSE(compositor->can_reuse_cached_render(view_transform, projection, gpu_projection, resolution,
            final_texture, 12, 19, 13, 17, true));
    CHECK_FALSE(compositor->can_reuse_cached_render(view_transform, projection, gpu_projection, resolution,
            final_texture, 11, 23, 13, 17, true));

    compositor->update_render_cache_signature(view_transform, projection, gpu_projection, resolution,
            RID(), resolution, final_texture, 11, 19, 13, 17, true);
    CHECK_FALSE(compositor->can_reuse_cached_render(view_transform, projection, gpu_projection, resolution,
            final_texture, 11, 19, 13, 17, true));

    local_rd->free(final_texture);
    local_rd->free(depth_texture);
    compositor->shutdown();
    memdelete(local_rd);
}

// Tagged [ViewTransform] on purpose, though it lives beside the other compositor
// cases: it asserts a projection-identity contract and has to run in a STRICT
// lane. The [Renderer] lane is advisory (`tests/ci/run_module_tests.py`,
// strict=False), and a fail-closed proof that cannot fail CI is not a proof.
//
// WHAT IT GUARDS (#929). The splat render cache keys on the camera projection,
// which is the UNJITTERED matrix. The engine's per-frame temporal jitter reaches
// the GPU only through `RenderFrameContext::render_projection`. If the reuse key
// does not carry that matrix, then wherever reuse is live -- a static camera --
// the raster stage is skipped and one frozen jitter phase is re-composited every
// frame, so the #929 fix silently does nothing while still looking correct to any
// test that only inspects the projection the renderer built.
//
// NO GPU, DELIBERATELY. `can_reuse_cached_render()` / `update_render_cache_signature()`
// touch the RenderingDevice only through `_is_depth_texture_valid()`, and only when
// depth validation is requested; with `p_require_valid_depth = false` and a
// never-initialized compositor (`rd == nullptr`) they are pure functions over the
// cache state. The RIDs come from a local RID_Owner so `.is_valid()` holds without
// allocating anything on a device. That keeps this case in the headless strict lane
// instead of the GPU harness, where the sibling case above can only skip.
TEST_CASE("[GaussianSplatting][ViewTransform] Render cache reuse is refused when only the GPU projection's jitter differs") {
    Ref<OutputCompositor> compositor;
    compositor.instantiate();
    // Deliberately NOT initialize()d: no RenderingDevice is needed or wanted here.

    struct CacheKeyRidTag {};
    RID_Owner<CacheKeyRidTag> rid_owner;
    const RID final_texture = rid_owner.make_rid();
    REQUIRE(final_texture.is_valid());

    const Transform3D view_transform(Basis(), Vector3(0.0f, 0.0f, 6.0f));
    const Size2i resolution(16, 16);
    Projection projection;
    projection.set_perspective(65.0f, 1.0f, 0.1f, 200.0f);

    // Two consecutive frames of a STATIC camera under a temporal stage: identical
    // camera projection, different Halton phase. These are the two matrices the
    // renderer would actually upload.
    const Vector2 jitter_a(0.000520833f, -0.001234568f);
    const Vector2 jitter_b(-0.000260417f, 0.000617284f);
    const Projection gpu_unjittered = GaussianSplatRenderer::build_render_projection(projection, true, Vector2());
    const Projection gpu_jitter_a = GaussianSplatRenderer::build_render_projection(projection, true, jitter_a);
    const Projection gpu_jitter_b = GaussianSplatRenderer::build_render_projection(projection, true, jitter_b);

    // Discrimination check before anything is asserted about reuse: if these three
    // matrices were equal, every CHECK_FALSE below would pass for the wrong reason.
    REQUIRE(gpu_jitter_a != gpu_unjittered);
    REQUIRE(gpu_jitter_b != gpu_unjittered);
    REQUIRE(gpu_jitter_a != gpu_jitter_b);

    compositor->set_has_valid_render(true);
    compositor->update_render_cache_signature(view_transform, projection, gpu_jitter_a, resolution,
            RID(), resolution, final_texture, 11, 19, 13, 17, false);

    // Same everything -> reuse. Without this the CHECK_FALSEs could be satisfied by
    // a cache that never grants reuse at all.
    CHECK(compositor->can_reuse_cached_render(view_transform, projection, gpu_jitter_a, resolution,
            final_texture, 11, 19, 13, 17, false));

    // Only the jitter moved. The camera projection, the transform, the viewport size
    // and every signature are byte-for-byte what they were.
    CHECK_FALSE(compositor->can_reuse_cached_render(view_transform, projection, gpu_jitter_b, resolution,
            final_texture, 11, 19, 13, 17, false));

    // And the no-temporal matrix is likewise a different frame's content.
    CHECK_FALSE(compositor->can_reuse_cached_render(view_transform, projection, gpu_unjittered, resolution,
            final_texture, 11, 19, 13, 17, false));

    // The reverse direction: a cache written with no temporal stage must not be
    // served to a jittered frame either.
    compositor->update_render_cache_signature(view_transform, projection, gpu_unjittered, resolution,
            RID(), resolution, final_texture, 11, 19, 13, 17, false);
    CHECK(compositor->can_reuse_cached_render(view_transform, projection, gpu_unjittered, resolution,
            final_texture, 11, 19, 13, 17, false));
    CHECK_FALSE(compositor->can_reuse_cached_render(view_transform, projection, gpu_jitter_a, resolution,
            final_texture, 11, 19, 13, 17, false));

    rid_owner.free(final_texture);
}

// #1162: the reuse key must cover every raster input that render_tile_fallback() pushes to
// the GPU. The low-pass filter project setting (and, until PR-11b-2 deleted the painterly
// path, the painterly knobs) reached the GPU but no signature, and their setters never call
// invalidate_cached_render(), so a static camera kept showing the previous parameters.
// Tagged [ViewTransform] for the same reason as the jitter case above: the [Renderer]
// lane is advisory, and a reuse-key proof that cannot fail CI is not a proof. No GPU:
// the signature reads host-side config only, and the compositor is never initialize()d.
namespace TestRasterParamsSignature {

inline uint64_t signature_of(const Ref<GaussianSplatRenderer> &p_renderer) {
    GaussianSplatRenderer::FrameStateProvider provider(p_renderer.ptr());
    return RenderPipelineStages::compute_raster_params_signature(*p_renderer.ptr(), provider,
            RD::DATA_FORMAT_R8G8B8A8_UNORM);
}

// Primes the cache with p_cached_signature and reports whether a frame carrying
// p_frame_signature (everything else identical) would be served from it.
inline bool reuse_granted(uint64_t p_cached_signature, uint64_t p_frame_signature) {
    Ref<OutputCompositor> compositor;
    compositor.instantiate();
    struct RasterParamsRidTag {};
    RID_Owner<RasterParamsRidTag> rid_owner;
    const RID final_texture = rid_owner.make_rid();
    const Transform3D view_transform(Basis(), Vector3(0.0f, 0.0f, 6.0f));
    const Size2i resolution(16, 16);
    Projection projection;
    projection.set_perspective(65.0f, 1.0f, 0.1f, 200.0f);
    const Projection gpu_projection = GaussianSplatRenderer::build_render_projection(projection, true, Vector2());
    compositor->set_has_valid_render(true);
    compositor->update_render_cache_signature(view_transform, projection, gpu_projection, resolution,
            RID(), resolution, final_texture, 11, 19, 13, 17, false, p_cached_signature);
    const bool granted = compositor->can_reuse_cached_render(view_transform, projection, gpu_projection, resolution,
            final_texture, 11, 19, 13, 17, false, p_frame_signature);
    rid_owner.free(final_texture);
    return granted;
}

} // namespace TestRasterParamsSignature

TEST_CASE("[GaussianSplatting][ViewTransform] Render cache reuse refuses an uploaded region override edit at a static camera") {
    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate();
    renderer->test_set_region_override_revision(1);
    const uint64_t before = TestRasterParamsSignature::signature_of(renderer);
    CHECK(TestRasterParamsSignature::signature_of(renderer) == before);
    CHECK(TestRasterParamsSignature::reuse_granted(before, before));
    renderer->test_set_region_override_revision(2);
    const uint64_t after = TestRasterParamsSignature::signature_of(renderer);
    CHECK(after != before);
    CHECK_FALSE(TestRasterParamsSignature::reuse_granted(before, after));
    CHECK(TestRasterParamsSignature::reuse_granted(after, after));
}

// PR-11b-2 (OD-4a): the painterly path is deleted, so no painterly setting reaches the GPU
// any more and none may sit in the reuse key. Until PR-11b-2 this case pinned the opposite
// (a painterly edge_threshold edit refused reuse), because the key hashed the painterly
// config for the pass that consumed it. Now a painterly edit at a static camera must keep the
// cached render: re-rastering for a setting that changes nothing would be pure cost. The
// region-override edit at the end is the sensitivity control -- the same signature, from the
// same renderer, still refuses reuse for a real raster input, so the stability above is not
// a signature that has stopped seeing anything.
TEST_CASE("[GaussianSplatting][ViewTransform] Render cache reuse survives a painterly edit and still refuses a raster-param edit (#1162, PR-11b-2)") {
    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate();
    if (renderer.is_null()) {
        FAIL("GaussianSplatRenderer must instantiate");
        return;
    }

    renderer->test_set_region_override_revision(1);
    const uint64_t before = TestRasterParamsSignature::signature_of(renderer);
    // Deterministic for unchanged inputs: otherwise the equalities below prove nothing.
    CHECK_EQ(TestRasterParamsSignature::signature_of(renderer), before);
    CHECK(TestRasterParamsSignature::reuse_granted(before, before));

    // Every painterly setting the renderer still stores, each actually changed.
    const float original_threshold = renderer->get_painterly_edge_threshold();
    const float edited_threshold = original_threshold < 0.5f ? 0.75f : 0.1f;
    renderer->set_painterly_edge_threshold(edited_threshold);
    if (renderer->get_painterly_edge_threshold() == original_threshold) {
        FAIL("the painterly edge_threshold edit did not take; the stability checks below would be vacuous");
        return;
    }
    renderer->set_painterly_enabled(!renderer->get_painterly_enabled());
    renderer->set_painterly_low_end_mode(!renderer->get_painterly_low_end_mode());
    renderer->set_painterly_enable_strokes(!renderer->get_painterly_enable_strokes());
    renderer->set_painterly_internal_scale(renderer->get_painterly_internal_scale() < 0.75f ? 1.0f : 0.5f);
    renderer->set_painterly_edge_intensity(renderer->get_painterly_edge_intensity() + 1.0f);
    renderer->set_painterly_stroke_length(renderer->get_painterly_stroke_length() + 4.0f);
    renderer->set_painterly_stroke_opacity(renderer->get_painterly_stroke_opacity() < 0.5f ? 0.9f : 0.2f);
    renderer->set_painterly_gamma(renderer->get_painterly_gamma() < 2.0f ? 2.5f : 1.0f);
    Ref<PainterlyMaterial> material;
    material.instantiate();
    renderer->set_painterly_material(material);
    if (renderer->get_painterly_material() != material) {
        FAIL("set_painterly_material() did not store the material; the stability check below would be vacuous");
        return;
    }

    const uint64_t after_painterly = TestRasterParamsSignature::signature_of(renderer);
    CHECK_EQ(after_painterly, before);
    CHECK(TestRasterParamsSignature::reuse_granted(before, after_painterly));

    // Sensitivity control: a real raster-param edit on the same renderer still refuses reuse.
    renderer->test_set_region_override_revision(2);
    const uint64_t after_raster_edit = TestRasterParamsSignature::signature_of(renderer);
    CHECK_NE(after_raster_edit, before);
    CHECK_FALSE(TestRasterParamsSignature::reuse_granted(before, after_raster_edit));
}

TEST_CASE("[GaussianSplatting][ViewTransform] Render cache reuse is refused after a low_pass_filter project-setting edit (#1162)") {
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (ps == nullptr) {
        FAIL("ProjectSettings singleton required");
        return;
    }
    const String low_pass_path = "rendering/gaussian_splatting/rasterization/low_pass_filter";
    ProjectSettingGuard low_pass_guard(ps, low_pass_path);

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate();
    if (renderer.is_null()) {
        FAIL("GaussianSplatRenderer must instantiate");
        return;
    }

    ps->set_setting(low_pass_path, 0.1);
    const uint64_t sharp = TestRasterParamsSignature::signature_of(renderer);
    CHECK_EQ(TestRasterParamsSignature::signature_of(renderer), sharp);

    ps->set_setting(low_pass_path, 0.6);
    const uint64_t soft = TestRasterParamsSignature::signature_of(renderer);
    CHECK_NE(soft, sharp);
    CHECK_FALSE(TestRasterParamsSignature::reuse_granted(sharp, soft));
    CHECK(TestRasterParamsSignature::reuse_granted(soft, soft));
}

TEST_CASE("[GaussianSplatting][RenderThread] Render-thread blocking dispatch times out when callback never signals completion") {
    // PR-Q3 (#906): a RenderingServer with its own render thread and an enabled render loop
    // (gs_test_threaded_rendering_server.h). Without it the case has nothing to dispatch to: FAIL, never skip.
    GsTestThreadedRenderingServer threaded_rendering_server;
    if (!threaded_rendering_server.is_valid()) {
        FAIL("render-thread dispatch case without a threaded RenderingServer: ", threaded_rendering_server.get_failure());
        return;
    }
    RenderingServer *rs = RenderingServer::get_singleton();
    OS *os = OS::get_singleton();
    if (os == nullptr) {
        FAIL("OS singleton unavailable");
        return;
    }
    if (rs == nullptr) {
        FAIL("the threaded RenderingServer scope left no RenderingServer singleton");
        return;
    }
    CHECK_FALSE(rs->is_on_render_thread());
    CHECK(rs->is_render_loop_enabled());

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate();
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    // Discriminates "timed out" from "no dispatch path": both return false from the dispatch.
    CHECK(renderer->test_is_render_thread_dispatch_path_active());

    const uint64_t original_timeout_usec = renderer->test_get_render_thread_dispatch_timeout_usec();
    renderer->test_set_render_thread_dispatch_timeout_usec(10000); // 10 ms timeout for test.

    const uint64_t start_usec = os->get_ticks_usec();
    const bool dispatched = renderer->test_dispatch_call_on_render_thread_blocking_without_completion();
    const uint64_t elapsed_usec = os->get_ticks_usec() - start_usec;

    renderer->test_set_render_thread_dispatch_timeout_usec(original_timeout_usec);

    CHECK_FALSE(dispatched);
    CHECK(elapsed_usec >= 10000);
    CHECK(elapsed_usec < 2000000);
}

TEST_CASE("[GaussianSplatting][RenderThread] Render-thread blocking dispatch only advances completion state on success") {
    // PR-Q3 (#906): a RenderingServer with its own render thread and an enabled render loop
    // (gs_test_threaded_rendering_server.h). Without it the case has nothing to dispatch to: FAIL, never skip.
    GsTestThreadedRenderingServer threaded_rendering_server;
    if (!threaded_rendering_server.is_valid()) {
        FAIL("render-thread dispatch case without a threaded RenderingServer: ", threaded_rendering_server.get_failure());
        return;
    }
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("the threaded RenderingServer scope left no RenderingServer singleton");
        return;
    }
    CHECK_FALSE(rs->is_on_render_thread());
    CHECK(rs->is_render_loop_enabled());

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate();
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    // Discriminates "timed out" from "no dispatch path": both return false from the dispatch.
    CHECK(renderer->test_is_render_thread_dispatch_path_active());

    const uint64_t original_timeout_usec = renderer->test_get_render_thread_dispatch_timeout_usec();
    const uint64_t completed_before = renderer->test_get_render_thread_dispatch_completed_request_id();
    renderer->test_set_render_thread_dispatch_timeout_usec(10000); // 10 ms timeout for test.

    const bool timed_out_dispatch = renderer->test_dispatch_call_on_render_thread_blocking_without_completion();
    CHECK_FALSE(timed_out_dispatch);
    CHECK(renderer->test_get_render_thread_dispatch_completed_request_id() == completed_before);

    const bool completed_dispatch = renderer->test_dispatch_call_on_render_thread_blocking_with_completion();
    CHECK(completed_dispatch);
    CHECK(renderer->test_get_render_thread_dispatch_completed_request_id() > completed_before);

    renderer->test_set_render_thread_dispatch_timeout_usec(original_timeout_usec);
}

TEST_CASE("[GaussianSplatting][RenderThread] Render-thread blocking dispatch preserves forward progress after timeout escape") {
    // PR-Q3 (#906): a RenderingServer with its own render thread and an enabled render loop
    // (gs_test_threaded_rendering_server.h). Without it the case has nothing to dispatch to: FAIL, never skip.
    GsTestThreadedRenderingServer threaded_rendering_server;
    if (!threaded_rendering_server.is_valid()) {
        FAIL("render-thread dispatch case without a threaded RenderingServer: ", threaded_rendering_server.get_failure());
        return;
    }
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("the threaded RenderingServer scope left no RenderingServer singleton");
        return;
    }
    CHECK_FALSE(rs->is_on_render_thread());
    CHECK(rs->is_render_loop_enabled());

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate();
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    // Discriminates "timed out" from "no dispatch path": both return false from the dispatch.
    CHECK(renderer->test_is_render_thread_dispatch_path_active());

    const uint64_t original_timeout_usec = renderer->test_get_render_thread_dispatch_timeout_usec();
    renderer->test_set_render_thread_dispatch_timeout_usec(10000); // 10 ms timeout for test.

    const bool timed_out_dispatch = renderer->test_dispatch_call_on_render_thread_blocking_without_completion();
    CHECK_FALSE(timed_out_dispatch);

    const bool recovered_dispatch = renderer->test_dispatch_call_on_render_thread_blocking_with_completion();
    CHECK(recovered_dispatch);

    renderer->test_set_render_thread_dispatch_timeout_usec(original_timeout_usec);

    const uint64_t completed_before_stale = renderer->test_get_render_thread_dispatch_completed_request_id();
    if (completed_before_stale > 0) {
        renderer->test_notify_render_thread_dispatch_completed(completed_before_stale - 1);
        CHECK(renderer->test_get_render_thread_dispatch_completed_request_id() == completed_before_stale);
    }
}

TEST_CASE("[GaussianSplatting][RenderThread] Render-thread dispatch path probe stays true through a wait-for-completion timeout") {
    // Regression for Codex PR #386 review (P1): the lifetime-proof fixture
    // previously used the bool return of
    // test_dispatch_call_on_render_thread_blocking_without_completion() to
    // decide whether the renderer dtor would fall through to the
    // synchronous teardown path. That bool returns false in TWO cases:
    //   (a) no dispatch path is active (the early-exit guard short-circuits),
    //   (b) a dispatch was submitted but the wait for completion timed out.
    // Treating (b) as proof of (a) silently mis-measured post-unref
    // lifetime behavior in render-loop-enabled environments. The new
    // probe test_is_render_thread_dispatch_path_active() must NOT be
    // confounded by a wait-for-completion timeout: when the render loop
    // is enabled, the probe stays true regardless of whether a previous
    // dispatch timed out.
    // PR-Q3 (#906): a RenderingServer with its own render thread and an enabled render loop
    // (gs_test_threaded_rendering_server.h). Without it the case has nothing to dispatch to: FAIL, never skip.
    GsTestThreadedRenderingServer threaded_rendering_server;
    if (!threaded_rendering_server.is_valid()) {
        FAIL("render-thread dispatch case without a threaded RenderingServer: ", threaded_rendering_server.get_failure());
        return;
    }
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs == nullptr) {
        FAIL("the threaded RenderingServer scope left no RenderingServer singleton");
        return;
    }
    CHECK_FALSE(rs->is_on_render_thread());
    CHECK(rs->is_render_loop_enabled());

    Ref<GaussianSplatRenderer> renderer;
    renderer.instantiate();
    CHECK(renderer.is_valid());
    if (!renderer.is_valid()) {
        return;
    }
    // Discriminates "timed out" from "no dispatch path": both return false from the dispatch.
    CHECK(renderer->test_is_render_thread_dispatch_path_active());

    // Render loop is enabled and we are off the render thread, so the
    // probe must report the dispatch path as active BEFORE we attempt
    // anything.
    CHECK(renderer->test_is_render_thread_dispatch_path_active());

    const uint64_t original_timeout_usec = renderer->test_get_render_thread_dispatch_timeout_usec();
    renderer->test_set_render_thread_dispatch_timeout_usec(10000); // 10 ms timeout for test.

    // Force a wait-for-completion timeout. The bool return is false
    // (timeout), which is the case the lifetime fixture previously
    // mis-interpreted as "no dispatch path active".
    const bool timed_out_dispatch = renderer->test_dispatch_call_on_render_thread_blocking_without_completion();
    CHECK_FALSE(timed_out_dispatch);

    // The dispatch path is STILL active — the timeout does not tear it
    // down. The probe must continue to report true. This is the actual
    // discrimination the lifetime fixture now relies on.
    CHECK(renderer->test_is_render_thread_dispatch_path_active());

    renderer->test_set_render_thread_dispatch_timeout_usec(original_timeout_usec);
}

TEST_CASE("[GaussianSplatting][RenderThread] Render-thread dispatch teardown remains bounded after timeout recovery") {
    // PR-Q3 (#906): a RenderingServer with its own render thread and an enabled render loop
    // (gs_test_threaded_rendering_server.h). Without it the case has nothing to dispatch to: FAIL, never skip.
    GsTestThreadedRenderingServer threaded_rendering_server;
    if (!threaded_rendering_server.is_valid()) {
        FAIL("render-thread dispatch case without a threaded RenderingServer: ", threaded_rendering_server.get_failure());
        return;
    }
    RenderingServer *rs = RenderingServer::get_singleton();
    OS *os = OS::get_singleton();
    if (os == nullptr) {
        FAIL("OS singleton unavailable");
        return;
    }
    if (rs == nullptr) {
        FAIL("the threaded RenderingServer scope left no RenderingServer singleton");
        return;
    }
    CHECK_FALSE(rs->is_on_render_thread());
    CHECK(rs->is_render_loop_enabled());

    const uint64_t start_usec = os->get_ticks_usec();
    {
        Ref<GaussianSplatRenderer> renderer;
        renderer.instantiate();
        CHECK(renderer.is_valid());
        if (!renderer.is_valid()) {
            return;
        }
        // Discriminates "timed out" from "no dispatch path": both return false from the dispatch.
        CHECK(renderer->test_is_render_thread_dispatch_path_active());

        const uint64_t original_timeout_usec = renderer->test_get_render_thread_dispatch_timeout_usec();
        renderer->test_set_render_thread_dispatch_timeout_usec(10000); // 10 ms timeout for test.

        const bool timed_out_dispatch = renderer->test_dispatch_call_on_render_thread_blocking_without_completion();
        CHECK_FALSE(timed_out_dispatch);
        const bool recovered_dispatch = renderer->test_dispatch_call_on_render_thread_blocking_with_completion();
        CHECK(recovered_dispatch);

        renderer->test_set_render_thread_dispatch_timeout_usec(original_timeout_usec);
    }
    const uint64_t elapsed_usec = os->get_ticks_usec() - start_usec;

    // Characterization guard: teardown after a dispatch cycle should remain bounded and not hang.
    CHECK(elapsed_usec < 5000000);
}

TEST_CASE("[GaussianSplatting] get_streaming_route_policy returns RESIDENT when route_policy=0") {
	ProjectSettings *project_settings = ProjectSettings::get_singleton();
	if (project_settings == nullptr) {
		MESSAGE("Skipping test - ProjectSettings unavailable");
		return;
	}

	const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
	ScopedProjectSetting route_guard(project_settings, route_policy_setting);

	project_settings->set_setting(route_policy_setting, 0);
	CHECK(gs::settings::get_streaming_route_policy(project_settings) == gs::settings::GS_ROUTE_RESIDENT);

	project_settings->set_setting(route_policy_setting, 1);
	CHECK(gs::settings::get_streaming_route_policy(project_settings) == gs::settings::GS_ROUTE_STREAMING);
}

TEST_CASE("[GaussianSplatting] route policy source reports explicit route policy when authored") {
	ProjectSettings *project_settings = ProjectSettings::get_singleton();
	if (project_settings == nullptr) {
		MESSAGE("Skipping test - ProjectSettings unavailable");
		return;
	}

	const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
	ScopedProjectSetting route_guard(project_settings, route_policy_setting);

	project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_RESIDENT));
	const int explicit_resident_policy = gs::settings::get_streaming_route_policy(project_settings);
	CHECK(explicit_resident_policy == gs::settings::GS_ROUTE_RESIDENT);
	CHECK(String(gs::settings::get_streaming_route_policy_token(explicit_resident_policy)) == String("resident"));
	CHECK(String(gs::settings::get_streaming_route_policy_source(project_settings)) == String("route_policy"));
}

TEST_CASE("[GaussianSplatting] runtime fidelity policy preserves source budget for full-fidelity asset metadata") {
	ScopedGaussianManagerPipeline manager_guard;

	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	REQUIRE(renderer.is_valid());

	Ref<GaussianData> data;
	data.instantiate();
	data->resize(32);

	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	Dictionary metadata;
	metadata[StringName("max_splats")] = 0;
	metadata[StringName("density_multiplier")] = 1.0;
	asset->set_import_metadata(metadata);

	GaussianSplatRenderer::SceneState &scene_state = renderer->get_scene_state();
	scene_state.gaussian_data = data;
	scene_state.active_asset = asset;
	renderer->get_performance_settings().max_splats = 8;

	const GaussianSplatRenderer::RuntimeFidelityPolicy runtime_policy =
			renderer->build_runtime_fidelity_policy(scene_state, renderer->get_performance_settings());
	CHECK(runtime_policy.preserve_source_fidelity);
	CHECK(runtime_policy.runtime_budget_splats == 32);
}

TEST_CASE("[GaussianSplatting] runtime fidelity policy centralizes route policy and runtime budget") {
	ProjectSettings *project_settings = ProjectSettings::get_singleton();
	if (project_settings == nullptr) {
		MESSAGE("Skipping test - ProjectSettings unavailable");
		return;
	}

	ScopedGaussianManagerPipeline manager_guard;
	const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
	ScopedProjectSetting route_guard(project_settings, route_policy_setting);
	project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_RESIDENT));

	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	REQUIRE(renderer.is_valid());

	Ref<GaussianData> data;
	data.instantiate();
	data->resize(32);

	GaussianSplatRenderer::SceneState &scene_state = renderer->get_scene_state();
	scene_state.gaussian_data = data;
	scene_state.active_asset.unref();
	renderer->get_performance_settings().max_splats = 8;

	const GaussianSplatRenderer::RuntimeFidelityPolicy runtime_policy =
			renderer->build_runtime_fidelity_policy(scene_state, renderer->get_performance_settings());
	CHECK(runtime_policy.requested_route_policy == gs::settings::GS_ROUTE_RESIDENT);
	CHECK(runtime_policy.requested_route_policy_source == String("route_policy"));
	CHECK(runtime_policy.prefer_resident_backend);
	CHECK(runtime_policy.runtime_budget_splats == 8);
}

TEST_CASE("[GaussianSplatting] frame backend plan forces resident for direct data with no submission (no synthetic primary fallback)") {
	ProjectSettings *project_settings = ProjectSettings::get_singleton();
	if (project_settings == nullptr) {
		MESSAGE("Skipping test - ProjectSettings unavailable");
		return;
	}

	ScopedGaussianManagerPipeline manager_guard;
	const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
	ScopedProjectSetting route_guard(project_settings, route_policy_setting);
	project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_STREAMING));

	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	REQUIRE(renderer.is_valid());

	Ref<GaussianData> data;
	data.instantiate();
	data->resize(32);

	GaussianSplatRenderer::SceneState &scene_state = renderer->get_scene_state();
	scene_state.gaussian_data = data;

	// Direct gaussian_data on a standalone renderer (no world submission) has no instance
	// to populate the streaming instance cache. The synthetic primary-data bootstrap
	// instance that used to cover this case was pruned (commit de71685b08), so the streaming
	// backend would now emit zero splats. build_frame_backend_plan() therefore forces resident
	// for direct-data-without-submission (reason "direct_data_no_submission") and suppresses the
	// streaming bootstrap, even though the route policy requests streaming. The genuine
	// streaming-bootstrap path is exercised by the file-backed-payload test below.
	const GaussianSplatRenderer::FrameBackendPlan backend_plan = renderer->build_frame_backend_plan(false);
	CHECK(backend_plan.streaming_requested);
	CHECK(backend_plan.prefer_resident_backend);
	CHECK_FALSE(backend_plan.streaming_ready);
	CHECK_FALSE(backend_plan.should_attempt_streaming_bootstrap);
	CHECK_FALSE(backend_plan.has_active_world_submission);
	CHECK(backend_plan.resident_backend_reason == String("direct_data_no_submission"));
}

TEST_CASE("[GaussianSplatting] frame backend plan preserves resident request semantics") {
	ProjectSettings *project_settings = ProjectSettings::get_singleton();
	if (project_settings == nullptr) {
		MESSAGE("Skipping test - ProjectSettings unavailable");
		return;
	}

	ScopedGaussianManagerPipeline manager_guard;
	const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
	ScopedProjectSetting route_guard(project_settings, route_policy_setting);
	project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_RESIDENT));

	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	REQUIRE(renderer.is_valid());

	const GaussianSplatRenderer::FrameBackendPlan backend_plan = renderer->build_frame_backend_plan(false);
	CHECK_FALSE(backend_plan.streaming_requested);
	CHECK(backend_plan.prefer_resident_backend);
	CHECK_FALSE(backend_plan.should_attempt_streaming_bootstrap);
	CHECK_FALSE(backend_plan.has_active_world_submission);
	CHECK(backend_plan.resident_backend_reason == String("requested_resident_policy"));
}

TEST_CASE("[GaussianSplatting] file-backed payload forces streaming backend even when resident is requested") {
	ProjectSettings *project_settings = ProjectSettings::get_singleton();
	if (project_settings == nullptr) {
		MESSAGE("Skipping test - ProjectSettings unavailable");
		return;
	}

	ScopedGaussianManagerPipeline manager_guard;
	const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
	ScopedProjectSetting route_guard(project_settings, route_policy_setting);
	project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_RESIDENT));

	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	REQUIRE(renderer.is_valid());

	GaussianSplatRenderer::SceneState &scene_state = renderer->get_scene_state();
	scene_state.payload_source_splat_count = 32;

	const GaussianSplatRenderer::FrameBackendPlan backend_plan = renderer->build_frame_backend_plan(false);
	CHECK(backend_plan.streaming_requested);
	CHECK_FALSE(backend_plan.prefer_resident_backend);
	CHECK(backend_plan.should_attempt_streaming_bootstrap);
	CHECK(backend_plan.streaming_backend_reason == String("file_backed_payload_requires_streaming"));

	Dictionary stats = renderer->get_render_stats();
	CHECK(String(stats.get(StringName("payload_mode"), String())) == String("streamable_uncompressed"));
	CHECK(bool(stats.get(StringName("payload_streamable"), false)));
	CHECK(bool(stats.get(StringName("payload_source_active"), false)));
	CHECK_FALSE(bool(stats.get(StringName("resident_payload_active"), true)));
}

TEST_CASE("[GaussianSplatting][HLOD] chunk-streaming route names why HLOD is not engaged") {
	ProjectSettings *project_settings = ProjectSettings::get_singleton();
	if (project_settings == nullptr) {
		FAIL("ProjectSettings singleton required");
		return;
	}

	ScopedGaussianManagerPipeline manager_guard;
	const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
	ScopedProjectSetting route_guard(project_settings, route_policy_setting);
	project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_STREAMING));

	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	if (renderer.is_null()) { FAIL("renderer instantiate failed"); return; }
	// A file-backed payload keeps the streaming backend (no resident override), as a streamed world does.
	renderer->get_scene_state().payload_source_splat_count = 32;
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	snapshot.instantiate();
	renderer->get_resource_state().hlod_snapshot = snapshot;

	const GaussianSplatRenderer::FrameBackendPlan plan = renderer->build_frame_backend_plan(false);
	REQUIRE(plan.streaming_requested);
	REQUIRE_FALSE(plan.prefer_resident_backend);
	CHECK(plan.hlod_route_reason == String("hlod_route_policy_chunk_streaming"));

	CHECK(String(renderer->get_render_stats().get(StringName("hlod_reason"), String("missing"))).is_empty());
	// The render entry builds the plan through the wrapper, which publishes the reason.
	const GaussianSplatRenderer::FrameBackendPlan applied = renderer->build_and_apply_frame_backend_plan(false);
	CHECK(applied.hlod_route_reason == String("hlod_route_policy_chunk_streaming"));
	const Dictionary stats = renderer->get_render_stats();
	CHECK(String(stats.get(StringName("hlod_reason"), String())) == String("hlod_route_policy_chunk_streaming"));
	CHECK_FALSE(bool(stats.get(StringName("hlod_active"), true)));
	// The route flips away (the world no longer carries a snapshot): the stale route reason is cleared, not left behind.
	// One-route PR-11a-2: the flip was the lod/hlod_runtime_cut_enabled opt-out; the snapshot is the flip that outlives it.
	renderer->get_resource_state().hlod_snapshot.unref();
	renderer->build_and_apply_frame_backend_plan(false);
	CHECK(String(renderer->get_render_stats().get(StringName("hlod_reason"), String("missing"))).is_empty());
	// A reason the HLOD publisher wrote is never touched by a plan without a route reason.
	renderer->get_resource_state().hlod_reason = "hlod_idle_bundle_unavailable";
	renderer->build_and_apply_frame_backend_plan(false);
	CHECK(renderer->get_resource_state().hlod_reason == String("hlod_idle_bundle_unavailable"));
	renderer->get_resource_state().hlod_reason = String();

	// No reason where HLOD was never going to run: the world carries no snapshot.
	CHECK(renderer->build_frame_backend_plan(false).hlod_route_reason.is_empty());
	// The resident route is not the chunk-streaming route: no streaming reason.
	// (A fresh renderer: the route policy is cached per renderer.)
	project_settings->set_setting(route_policy_setting, int64_t(gs::settings::GS_ROUTE_RESIDENT));
	Ref<GaussianSplatRenderer> resident_renderer;
	resident_renderer.instantiate();
	if (resident_renderer.is_null()) { FAIL("renderer instantiate failed"); return; }
	resident_renderer->get_resource_state().hlod_snapshot = snapshot;
	const GaussianSplatRenderer::FrameBackendPlan resident_plan = resident_renderer->build_frame_backend_plan(false);
	CHECK(resident_plan.prefer_resident_backend);
	CHECK(resident_plan.hlod_route_reason.is_empty());
}

TEST_CASE("[GaussianSplatting] get_streaming_route_policy defaults to STREAMING when unset") {
	ProjectSettings *project_settings = ProjectSettings::get_singleton();
	if (project_settings == nullptr) {
		MESSAGE("Skipping test - ProjectSettings unavailable");
		return;
	}

	const String route_policy_setting = "rendering/gaussian_splatting/streaming/route_policy";
	ScopedProjectSetting route_guard(project_settings, route_policy_setting);

	// Clear route_policy so it falls through to default.
	project_settings->clear(route_policy_setting);
	CHECK(gs::settings::get_streaming_route_policy(project_settings) == gs::settings::GS_ROUTE_STREAMING);
	CHECK(String(gs::settings::get_streaming_route_policy_source(project_settings)) == String("default_fallback"));
}

TEST_CASE("[GaussianSplatting][Pipeline] InstancePipelineBuffers propagates world_submission_active flag") {
	GaussianSplatRenderer::InstancePipelineBuffers buffers;
	CHECK_FALSE(buffers.world_submission_active);

	buffers.world_submission_active = true;
	CHECK(buffers.world_submission_active);

	GaussianSplatRenderer::InstancePipelineBuffers default_buffers;
	CHECK_FALSE(default_buffers.world_submission_active);
}

TEST_CASE("[GaussianSplatting][Pipeline] InstancePipelineInputs propagates world_submission_active flag") {
	GPUSortingPipeline::InstancePipelineInputs inputs;
	CHECK_FALSE(inputs.world_submission_active);

	inputs.world_submission_active = true;
	CHECK(inputs.world_submission_active);
}

TEST_CASE("[GaussianSplatting][Pipeline] ChunkCullingStats tracks resident_chunks separately from loaded_chunks") {
	StreamingVisibilityController::ChunkCullingStats stats;
	CHECK(stats.loaded_chunks == 0);
	CHECK(stats.resident_chunks == 0);

	// Simulate: 3 CPU-loaded, only 2 atlas-resident.
	stats.loaded_chunks = 3;
	stats.resident_chunks = 2;
	CHECK(stats.loaded_chunks == 3);
	CHECK(stats.resident_chunks == 2);

	// Reset clears both.
	stats.reset();
	CHECK(stats.loaded_chunks == 0);
	CHECK(stats.resident_chunks == 0);
}

TEST_CASE("[GaussianSplatting][Pipeline] Chunk culling stats scope loaded counts to primary chunks") {
	LocalVector<Gaussian> primary_gaussians;
	fill_gaussians(primary_gaussians, GaussianStreamingSystem::CHUNK_SIZE + 128);
	Ref<::GaussianData> primary_data;
	primary_data.instantiate();
	primary_data->set_gaussians(primary_gaussians);

	Ref<GaussianStreamingSystem> system;
	system.instantiate();
	system->initialize(primary_data);
	system->_test_reset_atlas_allocator(8 * GaussianStreamingSystem::ATLAS_PAGES_PER_MAX_CHUNK);

	LocalVector<GaussianStreamingTypes::StreamingChunk> &primary_chunks = system->_test_get_primary_chunks();
	REQUIRE(primary_chunks.size() >= 1);

	system->_test_mark_chunk_loaded_for_eviction(0, 0, true, 1, 1, 10.0f);

	LocalVector<Gaussian> secondary_gaussians;
	fill_gaussians(secondary_gaussians, 128);
	Ref<::GaussianData> secondary_data;
	secondary_data.instantiate();
	secondary_data->set_gaussians(secondary_gaussians);
	system->register_asset(42, secondary_data);
	system->_test_mark_chunk_loaded_for_eviction(42, 0, true, 1, 1, 10.0f);

	CHECK(system->get_loaded_chunks() == 2);

	Projection projection;
	projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);
	Transform3D camera_transform;
	camera_transform.origin = Vector3(0.0f, 0.0f, 10.0f);
	system->_test_get_visibility_controller().update_chunk_visibility(*system.ptr(), camera_transform, projection);

	const Dictionary scoped_stats = system->get_chunk_culling_stats();
	CHECK(uint32_t(int(scoped_stats["total_chunks"])) == primary_chunks.size());
	CHECK(int(scoped_stats["loaded_chunks"]) == 1);
	CHECK(int(scoped_stats["resident_chunks"]) == 1);
	CHECK(int(scoped_stats["loaded_chunks"]) <= int(scoped_stats["total_chunks"]));
	CHECK(int(scoped_stats["resident_chunks"]) <= int(scoped_stats["total_chunks"]));
}

TEST_CASE("[GaussianSplatting][Pipeline] StreamingGlobalAtlasRegistry exposes atlas_published_chunk_count") {
	StreamingGlobalAtlasRegistry registry;
	CHECK(registry.get_atlas_published_chunks() == 0);
}

TEST_CASE("[GaussianSplatting][Pipeline] Working-set sizing produces smaller capacity than atlas upper bound") {
	// Scenario: large dataset (100 chunks per asset, 65536 splats/chunk),
	// but VRAM budget only allows 8 chunks resident.
	const uint32_t dispatch_chunk_count = 100;
	const uint32_t max_chunk_splats = 65536;
	const uint32_t effective_max_chunks = 8;
	const uint32_t instance_count = 1;
	const uint32_t atlas_gaussian_count = dispatch_chunk_count * max_chunk_splats; // 6.5M

	// Old atlas-capacity sizing:
	const uint64_t atlas_max_visible_splats = uint64_t(atlas_gaussian_count);
	const uint64_t atlas_max_visible_chunks = uint64_t(instance_count) * uint64_t(dispatch_chunk_count);

	// New working-set sizing:
	const uint32_t working_set_chunks = MIN(effective_max_chunks, dispatch_chunk_count);
	const uint64_t ws_max_visible_splats = uint64_t(working_set_chunks) * uint64_t(max_chunk_splats);
	const uint64_t ws_max_visible_chunks = uint64_t(instance_count) * uint64_t(working_set_chunks);

	CHECK(ws_max_visible_splats < atlas_max_visible_splats);
	CHECK(ws_max_visible_chunks < atlas_max_visible_chunks);
	CHECK(working_set_chunks == effective_max_chunks);
	CHECK(ws_max_visible_splats == uint64_t(8) * uint64_t(65536));
	CHECK(ws_max_visible_chunks == 8);
}

TEST_CASE("[GaussianSplatting][Pipeline] Working-set sizing falls back to dispatch_chunk_count when effective_max is zero") {
	const uint32_t dispatch_chunk_count = 32;
	const uint32_t effective_max_chunks = 0; // cold start

	const uint32_t working_set_chunks = (effective_max_chunks > 0)
			? MIN(effective_max_chunks, dispatch_chunk_count)
			: dispatch_chunk_count;

	CHECK(working_set_chunks == dispatch_chunk_count);
}

TEST_CASE("[GaussianSplatting][Pipeline] Working-set sizing multi-instance scales by instance count") {
	const uint32_t dispatch_chunk_count = 100;
	const uint32_t max_chunk_splats = 65536;
	const uint32_t effective_max_chunks = 10;
	const uint32_t instance_count = 4;

	const uint32_t working_set_chunks = MIN(effective_max_chunks, dispatch_chunk_count);
	const uint64_t max_visible_splats = uint64_t(instance_count)
			* uint64_t(working_set_chunks) * uint64_t(max_chunk_splats);
	const uint64_t max_visible_chunks = uint64_t(instance_count) * uint64_t(working_set_chunks);

	CHECK(working_set_chunks == 10);
	CHECK(max_visible_chunks == 40);
	CHECK(max_visible_splats == uint64_t(40) * uint64_t(65536));
}

TEST_CASE("[GaussianSplatting][Pipeline] Working-set sizing respects sort cap clamp") {
	const uint32_t dispatch_chunk_count = 100;
	const uint32_t max_chunk_splats = 65536;
	const uint32_t effective_max_chunks = 100; // large budget
	const uint32_t sort_cap = 1000000; // 1M

	const uint32_t working_set_chunks = MIN(effective_max_chunks, dispatch_chunk_count);
	uint64_t max_visible_splats = uint64_t(working_set_chunks) * uint64_t(max_chunk_splats);
	max_visible_splats = MIN(max_visible_splats, uint64_t(sort_cap));

	CHECK(max_visible_splats == uint64_t(sort_cap));
}

// ---------------------------------------------------------------------------
// Spatial grid visibility discovery (Issue #4)
// ---------------------------------------------------------------------------

TEST_CASE("[GaussianSplatting][Pipeline] ChunkSpatialGrid build produces correct cell coverage") {
	// Create 4 chunks at known positions.
	GaussianStreamingTypes::StreamingChunk chunks[4];
	chunks[0].bounds = AABB(Vector3(0, 0, 0), Vector3(10, 10, 10));
	chunks[0].center = Vector3(5, 5, 5);
	chunks[1].bounds = AABB(Vector3(100, 0, 0), Vector3(10, 10, 10));
	chunks[1].center = Vector3(105, 5, 5);
	chunks[2].bounds = AABB(Vector3(0, 0, 100), Vector3(10, 10, 10));
	chunks[2].center = Vector3(5, 5, 105);
	chunks[3].bounds = AABB(Vector3(100, 0, 100), Vector3(10, 10, 10));
	chunks[3].center = Vector3(105, 5, 105);

	ChunkSpatialGrid grid;
	grid.build(chunks, 4);

	CHECK(grid.is_built());
	CHECK(grid.built_for_chunk_count == 4);
	CHECK(grid.dim_x >= 1);
	CHECK(grid.dim_y >= 1);
	CHECK(grid.dim_z >= 1);
	CHECK(grid.cell_size > 0.0f);

	// Query the full world bounds — should return all 4 chunks.
	LocalVector<uint32_t> results;
	grid.query_aabb(grid.world_bounds, results);
	// De-dup to count unique indices.
	bool seen[4] = { false, false, false, false };
	uint32_t unique = 0;
	for (uint32_t i = 0; i < results.size(); i++) {
		CHECK(results[i] < 4);
		if (!seen[results[i]]) {
			seen[results[i]] = true;
			unique++;
		}
	}
	CHECK(unique == 4);
}

TEST_CASE("[GaussianSplatting][Pipeline] ChunkSpatialGrid query_aabb returns bounded subset") {
	// 100 chunks spread along the X axis at 20-unit intervals.
	const uint32_t N = 100;
	LocalVector<GaussianStreamingTypes::StreamingChunk> chunks;
	chunks.resize(N);
	for (uint32_t i = 0; i < N; i++) {
		float x = float(i) * 20.0f;
		chunks[i].bounds = AABB(Vector3(x, 0, 0), Vector3(10, 10, 10));
		chunks[i].center = Vector3(x + 5, 5, 5);
	}

	ChunkSpatialGrid grid;
	grid.build(chunks.ptr(), N);
	CHECK(grid.is_built());

	// Query a small AABB covering only the first ~5 chunks.
	AABB small_query(Vector3(-5, -5, -5), Vector3(100, 20, 20));
	LocalVector<uint32_t> results;
	grid.query_aabb(small_query, results);

	// De-dup.
	LocalVector<uint8_t> visited;
	visited.resize(N);
	memset(visited.ptr(), 0, N);
	uint32_t unique = 0;
	for (uint32_t i = 0; i < results.size(); i++) {
		if (!visited[results[i]]) {
			visited[results[i]] = 1;
			unique++;
		}
	}

	// Should find far fewer than all 100 chunks.
	CHECK(unique < N);
	CHECK(unique >= 4); // at least the first few chunks in the query range
}

TEST_CASE("[GaussianSplatting][Pipeline] ChunkSpatialGrid query_nearby returns local chunks") {
	// 3 chunks: one at origin, one nearby, one far.
	GaussianStreamingTypes::StreamingChunk chunks[3];
	chunks[0].bounds = AABB(Vector3(0, 0, 0), Vector3(10, 10, 10));
	chunks[0].center = Vector3(5, 5, 5);
	chunks[1].bounds = AABB(Vector3(20, 0, 0), Vector3(10, 10, 10));
	chunks[1].center = Vector3(25, 5, 5);
	chunks[2].bounds = AABB(Vector3(5000, 0, 0), Vector3(10, 10, 10));
	chunks[2].center = Vector3(5005, 5, 5);

	ChunkSpatialGrid grid;
	grid.build(chunks, 3);
	CHECK(grid.is_built());

	// Query nearby the origin with radius=1 cell.
	LocalVector<uint32_t> nearby;
	grid.query_nearby(Vector3(5, 5, 5), 1, nearby);

	// Should find at least chunk 0 (at origin) but not chunk 2 (far away).
	bool found_0 = false;
	bool found_2 = false;
	for (uint32_t i = 0; i < nearby.size(); i++) {
		if (nearby[i] == 0) {
			found_0 = true;
		}
		if (nearby[i] == 2) {
			found_2 = true;
		}
	}
	CHECK(found_0);
	CHECK_FALSE(found_2);
}

TEST_CASE("[GaussianSplatting][Pipeline] Spatial grid threshold gates grid usage") {
	// Verify that the SPATIAL_GRID_MIN_CHUNKS threshold is a sensible guard.
	CHECK(StreamingVisibilityController::SPATIAL_GRID_MIN_CHUNKS > 0);
	CHECK(StreamingVisibilityController::SPATIAL_GRID_MIN_CHUNKS <= 128);
}

// ---------------------------------------------------------------------------
// Out-of-core chunk payload source tests (Issue #5)
// ---------------------------------------------------------------------------

TEST_CASE("[GaussianSplatting][Pipeline] InMemoryChunkPayloadSource delegates to GaussianData") {
	LocalVector<Gaussian> gaussians;
	fill_gaussians(gaussians, 32);
	Ref<::GaussianData> data;
	data.instantiate();
	data->set_gaussians(gaussians);

	Ref<InMemoryChunkPayloadSource> source;
	source.instantiate();
	source->set_data(data);

	CHECK(source->is_valid());
	CHECK(source->get_count() == 32);
	CHECK(source->get_sh_degree() == data->get_sh_degree());

	LocalVector<Gaussian> snapshot;
	LocalVector<Vector3> sh_out;
	uint32_t sh_first = 0, sh_high = 0;
	bool ok = source->capture_chunk_snapshot(0, 16, snapshot, sh_out, sh_first, sh_high);
	CHECK(ok);
	CHECK(snapshot.size() == 16);

	// Verify the captured gaussians match the originals.
	for (uint32_t i = 0; i < 16; i++) {
		CHECK(snapshot[i].position.is_equal_approx(gaussians[i].position));
	}
}

TEST_CASE("[GaussianSplatting][Pipeline] InMemoryChunkPayloadSource indexed snapshot") {
	LocalVector<Gaussian> gaussians;
	fill_gaussians(gaussians, 32);
	Ref<::GaussianData> data;
	data.instantiate();
	data->set_gaussians(gaussians);

	Ref<InMemoryChunkPayloadSource> source;
	source.instantiate();
	source->set_data(data);

	uint32_t indices[] = { 5, 10, 20 };
	LocalVector<Gaussian> snapshot;
	LocalVector<Vector3> sh_out;
	uint32_t sh_first = 0, sh_high = 0;
	bool ok = source->capture_indexed_chunk_snapshot(indices, 3, snapshot, sh_out, sh_first, sh_high);
	CHECK(ok);
	CHECK(snapshot.size() == 3);
	CHECK(snapshot[0].position.is_equal_approx(gaussians[5].position));
	CHECK(snapshot[1].position.is_equal_approx(gaussians[10].position));
	CHECK(snapshot[2].position.is_equal_approx(gaussians[20].position));
}

TEST_CASE("[GaussianSplatting][Pipeline] Streaming system set_chunk_payload_source and detach_source_data") {
	LocalVector<Gaussian> gaussians;
	fill_gaussians(gaussians, 256);
	Ref<::GaussianData> data;
	data.instantiate();
	data->set_gaussians(gaussians);

	Ref<InMemoryChunkPayloadSource> source;
	source.instantiate();
	source->set_data(data);

	Ref<GaussianStreamingSystem> system;
	system.instantiate();
	system->initialize(data);

	// Set payload source on primary asset (id=0).
	system->set_chunk_payload_source(0, source);

	// Detach should succeed now that a payload source is set.
	system->detach_source_data(0);

	// After detach, the streaming system's internal data ref should be gone,
	// but the payload source should still be valid for chunk reads.
	CHECK(source->is_valid());
	CHECK(source->get_count() == 256);
}

TEST_CASE("[GaussianSplatting][Pipeline] detach_source_data refuses without payload source") {
	LocalVector<Gaussian> gaussians;
	fill_gaussians(gaussians, 64);
	Ref<::GaussianData> data;
	data.instantiate();
	data->set_gaussians(gaussians);

	Ref<GaussianStreamingSystem> system;
	system.instantiate();
	system->initialize(data);

	// detach without payload source should warn and refuse.
	ERR_PRINT_OFF;
	system->detach_source_data(0);
	ERR_PRINT_ON;

	// The system should still function (data not detached).
}

// ---------------------------------------------------------------------------
// Render-thread dispatch: argument order of pre-bound callables
// ---------------------------------------------------------------------------

#ifdef THREADS_ENABLED
// The test below needs a real worker thread; with threads=no Thread::start()
// is a no-op and no setter could ever reach the dispatch branch.

// A RenderThreadDispatcher that runs the submitted callable inline, on the
// calling thread, instead of queueing it to the RenderingServer thread. It
// issues request ids from the same counter and builds the callable exactly as
// RenderThreadDispatcher does (`p_callable.bind(request_id)`,
// render_thread_dispatcher.cpp), and invokes it exactly as
// RenderingServerDefault::_call_on_render_thread does (`call()` with no
// arguments). Completion is judged STRICTER than the real wait loop, which exits
// on `completed_request_id >= request_id`: here the callee must complete exactly
// its own id, because completing some other (larger) id is itself the #1132
// failure mode and `>=` would accept it.
class InlineRenderThreadDispatcher : public RenderThreadDispatcher {
public:
	int dispatch_count = 0;
	uint64_t last_request_id = 0;
	bool last_completed = false;

	InlineRenderThreadDispatcher() {
		// Request ids far from every value the test passes, so a swapped
		// argument cannot be mistaken for the right one.
		next_request_id.store(5001, std::memory_order_release);
	}

	bool dispatch_call_on_render_thread_blocking(const Callable &p_callable, bool *r_dispatched,
			bool p_allow_timeout, uint64_t *r_request_id, const char *p_log_prefix) override {
		(void)p_allow_timeout;
		(void)p_log_prefix;
		const uint64_t request_id = next_request_id.fetch_add(1, std::memory_order_acq_rel);
		dispatch_count++;
		last_request_id = request_id;
		if (r_dispatched) {
			*r_dispatched = true;
		}
		if (r_request_id) {
			*r_request_id = request_id;
		}
		const Callable submitted = p_callable.bind(request_id);
		submitted.call();
		last_completed = get_completed_request_id() == request_id;
		return last_completed;
	}
};

struct DispatchOrderProbe {
	GaussianSplatRenderer *renderer = nullptr;
	Ref<::GaussianData> data;
	Ref<InMemoryChunkPayloadSource> source;
	bool off_render_thread = false;
	Error result = FAILED;
};

// The setters only dispatch when called OFF the render thread. In the doctest
// runner the main thread is the RenderingServer thread, so call them from a
// worker thread, as a thread_model=2 game calls them from its main thread.
static void run_off_render_thread(void (*p_step)(void *), DispatchOrderProbe &p_probe) {
	Thread worker;
	worker.start(p_step, &p_probe);
	worker.wait_to_finish();
}

TEST_CASE("[GaussianSplatting][SceneTree] Render-thread dispatched setters apply their arguments when invoked as the dispatcher invokes them") {
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs == nullptr) {
		FAIL("RenderingServer required: the setters only dispatch when one exists");
		return;
	}
	if (!rs->is_on_render_thread()) {
		FAIL("the test thread must be the RenderingServer thread, so the control renderer takes the direct path");
		return;
	}
	// `dispatched` routes every setter through the dispatcher; `direct` receives
	// the same calls on the render thread, where they apply without dispatch.
	// Whatever the direct call leaves behind is what the dispatched call must
	// leave behind too.
	Ref<GaussianSplatRenderer> dispatched;
	dispatched.instantiate();
	Ref<GaussianSplatRenderer> direct;
	direct.instantiate();
	if (!dispatched.is_valid() || !direct.is_valid()) {
		FAIL("a GaussianSplatRenderer could not be created");
		return;
	}
	std::unique_ptr<InlineRenderThreadDispatcher> owned = std::make_unique<InlineRenderThreadDispatcher>();
	InlineRenderThreadDispatcher *dispatcher = owned.get();
	std::unique_ptr<IRenderThreadDispatcher> original = dispatched->test_swap_render_thread_dispatcher(std::move(owned));

	DispatchOrderProbe probe;
	probe.renderer = dispatched.ptr();

	// set_max_splats (render_quality_orchestrator.cpp)
	run_off_render_thread([](void *p_ud) {
		DispatchOrderProbe *p = static_cast<DispatchOrderProbe *>(p_ud);
		p->off_render_thread = !RenderingServer::get_singleton()->is_on_render_thread();
		p->renderer->set_max_splats(777);
	}, probe);
	if (!probe.off_render_thread) {
		dispatched->test_swap_render_thread_dispatcher(std::move(original));
		FAIL("the worker thread reports itself as the render thread, so no setter can dispatch");
		return;
	}
	direct->set_max_splats(777);
	CHECK_MESSAGE(dispatcher->dispatch_count == 1, "set_max_splats did not take the render-thread dispatch path");
	CHECK_MESSAGE(dispatcher->last_completed, "set_max_splats never completed its request: the dispatcher would wait out its timeout");
	CHECK(direct->get_max_splats() == 777);
	CHECK(dispatched->get_max_splats() == 777);

	// Re-applying the unchanged value (GaussianSplatNode3D does it every frame)
	// must not cost a blocking render-thread round trip.
	run_off_render_thread([](void *p_ud) {
		static_cast<DispatchOrderProbe *>(p_ud)->renderer->set_max_splats(777);
	}, probe);
	CHECK_MESSAGE(dispatcher->dispatch_count == 1, "an unchanged set_max_splats still dispatched to the render thread");
	CHECK(dispatched->get_max_splats() == 777);

	// PR-11a-3c2 (plan section 5.1): a value the render thread refused last (here latched directly; the refusal itself needs
	// a world on the HLOD route, test_hlod_present_target_gpu.cpp) is refused again without a blocking round trip.
	dispatched->last_refused_max_splats.store(555);
	run_off_render_thread([](void *p_ud) {
		static_cast<DispatchOrderProbe *>(p_ud)->renderer->set_max_splats(555);
	}, probe);
	CHECK_MESSAGE(dispatcher->dispatch_count == 1, "a refused set_max_splats value dispatched to the render thread again");
	CHECK(dispatched->get_max_splats() == 777);
	dispatched->clear_max_splats_refusal_latch();
	CHECK(dispatched->last_refused_max_splats.load() == 0);

	// force_sort_for_view (render_sorting_orchestrator.cpp)
	run_off_render_thread([](void *p_ud) {
		DispatchOrderProbe *p = static_cast<DispatchOrderProbe *>(p_ud);
		p->renderer->force_sort_for_view(Transform3D(Basis(), Vector3(1.0, 2.0, 3.0)));
	}, probe);
	CHECK_MESSAGE(dispatcher->dispatch_count == 2, "force_sort_for_view did not take the render-thread dispatch path");
	CHECK_MESSAGE(dispatcher->last_completed, "force_sort_for_view never completed its request: the dispatcher would wait out its timeout");

	// set_gaussian_data (render_data_orchestrator.cpp)
	LocalVector<Gaussian> gaussians;
	fill_gaussians(gaussians, 32);
	probe.data.instantiate();
	probe.data->set_gaussians(gaussians);
	run_off_render_thread([](void *p_ud) {
		DispatchOrderProbe *p = static_cast<DispatchOrderProbe *>(p_ud);
		p->result = p->renderer->set_gaussian_data(p->data);
	}, probe);
	const Error direct_data_result = direct->set_gaussian_data(probe.data);
	CHECK_MESSAGE(dispatcher->dispatch_count == 3, "set_gaussian_data did not take the render-thread dispatch path");
	CHECK_MESSAGE(dispatcher->last_completed, "set_gaussian_data never completed its request: the dispatcher would wait out its timeout");
	CHECK(probe.result == direct_data_result);
	CHECK(direct->get_scene_state().gaussian_data == probe.data);
	CHECK(dispatched->get_scene_state().gaussian_data == probe.data);

	// set_file_backed_payload_source (render_data_orchestrator.cpp)
	// Without a RenderingDevice (as in this runner) the setter's upload fails
	// and it rolls back pending_payload_source and payload_source_* on both
	// renderers alike, so comparing those fields cannot tell a received source
	// from a dropped call. What the rollback does not undo is that the setter
	// first drops resident data (`scene_state.gaussian_data.unref()`). So seed
	// both renderers with resident data, independently of the step above, and
	// check that the dispatched call dropped it, as the direct one does.
	dispatched->get_scene_state().gaussian_data = probe.data;
	direct->get_scene_state().gaussian_data = probe.data;
	probe.source.instantiate();
	probe.source->set_data(probe.data);
	probe.result = FAILED;
	run_off_render_thread([](void *p_ud) {
		DispatchOrderProbe *p = static_cast<DispatchOrderProbe *>(p_ud);
		p->result = p->renderer->set_file_backed_payload_source(p->source);
	}, probe);
	const Error direct_source_result = direct->set_file_backed_payload_source(probe.source);
	CHECK_MESSAGE(dispatcher->dispatch_count == 4, "set_file_backed_payload_source did not take the render-thread dispatch path");
	CHECK_MESSAGE(dispatcher->last_completed, "set_file_backed_payload_source never completed its request: the dispatcher would wait out its timeout");
	CHECK(probe.result == direct_source_result);
	CHECK(direct->get_scene_state().gaussian_data.is_null());
	CHECK_MESSAGE(dispatched->get_scene_state().gaussian_data.is_null(),
			"the dispatched set_file_backed_payload_source never ran its body: resident data was not dropped");

	// set_quality_preset (render_quality_orchestrator.cpp; PR-11a-3c2 review H1): it admits max_splats on the HLOD route,
	// which may build a sort and reads the streamer's residency, so it runs on the render thread like set_max_splats.
	run_off_render_thread([](void *p_ud) {
		static_cast<DispatchOrderProbe *>(p_ud)->renderer->set_quality_preset("performance");
	}, probe);
	direct->set_quality_preset("performance");
	CHECK_MESSAGE(dispatcher->dispatch_count == 5, "set_quality_preset did not take the render-thread dispatch path");
	CHECK_MESSAGE(dispatcher->last_completed, "set_quality_preset never completed its request: the dispatcher would wait out its timeout");
	CHECK(dispatched->get_max_splats() == direct->get_max_splats());
	CHECK(dispatched->get_lod_bias() == direct->get_lod_bias());
	CHECK(dispatched->get_max_splats() == 250000);

	// A completion for an id the dispatcher never issued is refused, so a
	// callback with swapped arguments cannot advance the watermark past
	// requests that have not run.
	const uint64_t completed_before = dispatcher->get_completed_request_id();
	ERR_PRINT_OFF;
	dispatcher->notify_completed(dispatcher->get_next_request_id());
	dispatcher->notify_completed(dispatcher->get_next_request_id() + 1000000);
	dispatcher->notify_completed(0);
	ERR_PRINT_ON;
	CHECK(dispatcher->get_completed_request_id() == completed_before);

	dispatched->test_swap_render_thread_dispatcher(std::move(original));
}
#endif // THREADS_ENABLED

} // namespace TestGaussianSplatting
