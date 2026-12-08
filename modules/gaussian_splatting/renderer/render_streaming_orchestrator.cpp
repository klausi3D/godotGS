#include "render_streaming_orchestrator.h"

#include "gaussian_gpu_layout.h"
#include "instance_pipeline_contract.h"
#include "pipeline_io_contracts.h"
#include "render_data_orchestrator.h"
#include "render_device_orchestrator.h"
#include "render_pipeline_stages.h"
#include "resource_owner_mismatch_contract.h"
#include "gpu_sorting_config.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../resources/color_grading_resource.h"
#include "../logger/gs_debug_trace.h"
#include "../logger/gs_logger.h"
#include "../core/gs_vector_alloc.h"

#include "core/error/error_macros.h"
#include "core/math/math_defs.h"
#include "core/math/quaternion.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include <algorithm>
#include <cstdint>

using StreamingState = GaussianSplatRenderer::StreamingState;
using PerformanceSettings = GaussianSplatRenderer::PerformanceSettings;
using ResourceState = GaussianSplatRenderer::ResourceState;
using RenderFallbackReason = GaussianSplatRenderer::RenderFallbackReason;
using InstanceBackendPolicy = GaussianSplatRenderer::InstanceBackendPolicy;
using InstancePipelineBuffers = GaussianSplatRenderer::InstancePipelineBuffers;
using PublishedInstanceAssetRemap = GaussianSplatRenderer::PublishedInstanceAssetRemap;
using InvariantViolation = GaussianSplatting::InstancePipelineContract::InvariantViolation;
using InvariantViolationReason = GaussianSplatting::InstancePipelineContract::InvariantViolationReason;

static uint64_t _mix_content_generation(uint64_t a, uint64_t b) {
	uint64_t x = a + 0x9e3779b97f4a7c15ULL;
	x ^= b + (x << 6) + (x >> 2);
	return x;
}

static uint64_t _mix_u32_generation(uint64_t p_generation, uint32_t p_value) {
	return _mix_content_generation(p_generation, uint64_t(p_value));
}

static uint64_t _mix_rid_generation(uint64_t p_generation, const RID &p_rid) {
	return _mix_content_generation(p_generation, p_rid.is_valid() ? p_rid.get_id() : 0ULL);
}

static uint64_t _compute_instance_pipeline_resource_fingerprint(const ResourceState &p_resource_state, const InstancePipelineBuffers &p_buffers) {
	uint64_t generation = 0x6a09e667f3bcc909ULL;
	generation = _mix_rid_generation(generation, p_resource_state.instance_buffer);
	generation = _mix_u32_generation(generation, p_resource_state.instance_buffer_capacity);
	generation = _mix_rid_generation(generation, p_resource_state.instance_grading_buffer);
	generation = _mix_u32_generation(generation, p_resource_state.instance_grading_buffer_capacity);
	generation = _mix_content_generation(generation,
			p_resource_state.instance_grading_defaults_generation.load(std::memory_order_relaxed));
	generation = _mix_rid_generation(generation, p_resource_state.instance_visible_chunk_buffer);
	generation = _mix_u32_generation(generation, p_resource_state.instance_visible_chunk_capacity);
	generation = _mix_rid_generation(generation, p_resource_state.instance_splat_ref_buffer);
	generation = _mix_u32_generation(generation, p_resource_state.instance_splat_ref_capacity);
	generation = _mix_rid_generation(generation, p_resource_state.instance_counter_buffer);
	generation = _mix_rid_generation(generation, p_resource_state.instance_chunk_dispatch_buffer);
	generation = _mix_rid_generation(generation, p_resource_state.instance_indirect_count_buffer);
	generation = _mix_rid_generation(generation, p_resource_state.instance_count_buffer);
	generation = _mix_rid_generation(generation, p_buffers.atlas_gaussian_buffer);
	generation = _mix_u32_generation(generation, p_buffers.atlas_gaussian_count);
	generation = _mix_rid_generation(generation, p_buffers.asset_meta_buffer);
	generation = _mix_rid_generation(generation, p_buffers.chunk_meta_buffer);
	generation = _mix_rid_generation(generation, p_buffers.asset_chunk_index_buffer);
	generation = _mix_u32_generation(generation, p_buffers.quantization_required ? 1u : 0u);
	generation = _mix_rid_generation(generation, p_buffers.quantization_buffer);
	generation = _mix_rid_generation(generation, p_buffers.visible_chunk_buffer);
	generation = _mix_rid_generation(generation, p_buffers.splat_ref_buffer);
	generation = _mix_rid_generation(generation, p_buffers.sort_key_buffer);
	generation = _mix_rid_generation(generation, p_buffers.sort_value_buffer);
	generation = _mix_rid_generation(generation, p_buffers.counter_buffer);
	generation = _mix_rid_generation(generation, p_buffers.chunk_dispatch_buffer);
	generation = _mix_rid_generation(generation, p_buffers.indirect_count_buffer);
	generation = _mix_rid_generation(generation, p_buffers.instance_count_buffer);
	generation = _mix_u32_generation(generation, p_buffers.instance_count);
	generation = _mix_u32_generation(generation, p_buffers.dispatch_chunk_count);
	generation = _mix_u32_generation(generation, p_buffers.max_visible_chunks);
	generation = _mix_u32_generation(generation, p_buffers.max_visible_splats);
	generation = _mix_u32_generation(generation, p_buffers.max_chunk_splats);
	return generation;
}

static uint64_t _compute_instance_asset_remap_fingerprint(const PublishedInstanceAssetRemap &p_remap) {
	uint64_t generation = 0x510e527fade682d1ULL;
	generation = _mix_u32_generation(generation, p_remap.valid ? 1u : 0u);
	generation = _mix_u32_generation(generation, p_remap.asset_to_dense_id.size());
	generation = _mix_content_generation(generation, p_remap.generation);
	if (p_remap.asset_to_dense_id.is_empty()) {
		return generation;
	}

	LocalVector<uint64_t> asset_ids;
	asset_ids.reserve(p_remap.asset_to_dense_id.size());
	for (const KeyValue<uint64_t, uint32_t> &entry : p_remap.asset_to_dense_id) {
		asset_ids.push_back(entry.key);
	}
	uint64_t *asset_ids_ptr = asset_ids.ptr();
	std::sort(asset_ids_ptr, asset_ids_ptr + asset_ids.size());
	for (uint32_t i = 0; i < asset_ids.size(); i++) {
		const uint64_t asset_id = asset_ids[i];
		const uint32_t *dense_id = p_remap.asset_to_dense_id.getptr(asset_id);
		generation = _mix_content_generation(generation, asset_id);
		generation = _mix_u32_generation(generation, dense_id ? *dense_id : UINT32_MAX);
	}
	return generation;
}

static uint64_t _compute_instance_pipeline_upload_fingerprint(const ResourceState &p_resource_state,
		const InstancePipelineBuffers &p_buffers,
		const PublishedInstanceAssetRemap &p_remap) {
	uint64_t generation = 0xbb67ae8584caa73bULL;
	generation = _mix_rid_generation(generation, p_resource_state.instance_buffer);
	generation = _mix_u32_generation(generation, p_resource_state.instance_buffer_capacity);
	generation = _mix_rid_generation(generation, p_resource_state.instance_grading_buffer);
	generation = _mix_u32_generation(generation, p_resource_state.instance_grading_buffer_capacity);
	generation = _mix_content_generation(generation,
			p_resource_state.instance_grading_defaults_generation.load(std::memory_order_relaxed));
	generation = _mix_u32_generation(generation, p_buffers.instance_count);
	generation = _mix_content_generation(generation, _compute_instance_asset_remap_fingerprint(p_remap));
	return generation;
}

constexpr uint32_t kInstanceAssetEmptySyncGraceFrames = 3u;
constexpr uint32_t kPrimaryStreamingAssetId = 0u;
constexpr uint32_t kInvalidStreamingAssetId = UINT32_MAX;
constexpr uint64_t kStreamingBootstrapRetryCooldownFrames = 30u;

PublishedInstanceAssetRemap RenderStreamingOrchestrator::_build_streaming_instance_asset_remap(
		GaussianStreamingSystem *p_streaming_system,
		const LocalVector<InstanceAssetRegistration> &p_asset_cache,
		const LocalVector<InstanceDataGPU> &p_instances,
		const LocalVector<uint64_t> &p_submission_asset_ids,
		uint64_t p_generation) const {
	PublishedInstanceAssetRemap remap;
	if (p_streaming_system == nullptr) {
		return remap;
	}

	// The remap KEY is the FULL 64-bit submission identity (collision-free) so it
	// matches the key update_instance_buffer() resolves against. The streaming dense
	// registry is uint32-keyed, so we map each 64-bit submission id through the
	// orchestrator's bijective slot projection (see _project_streaming_asset_slot)
	// before calling get_dense_asset_id(). This is read-only here, so we _peek the
	// slot (assigned by sync_instance_pipeline_assets) and fall back to the primary
	// dense id when no slot has been assigned yet. The published key stays 64-bit.
	const uint32_t primary_dense_id = p_streaming_system->get_dense_asset_id(kPrimaryStreamingAssetId) !=
					kInvalidStreamingAssetId
			? p_streaming_system->get_dense_asset_id(kPrimaryStreamingAssetId)
			: kPrimaryStreamingAssetId;
	remap.asset_to_dense_id.insert(uint64_t(kPrimaryStreamingAssetId), primary_dense_id);

	for (const InstanceAssetRegistration &entry : p_asset_cache) {
		if (entry.asset_id == 0) {
			continue;
		}
		const uint32_t slot = _peek_streaming_asset_slot(entry.asset_id);
		uint32_t dense_id = slot != kInvalidStreamingAssetId
				? p_streaming_system->get_dense_asset_id(slot)
				: kInvalidStreamingAssetId;
		if (dense_id == kInvalidStreamingAssetId) {
			dense_id = primary_dense_id;
		}
		remap.asset_to_dense_id.insert(entry.asset_id, dense_id);
	}

	// Fallback for any instance whose submission id was not covered by the asset cache.
	// Key on the parallel 64-bit submission id (NOT the truncated ids[0] GPU tag) so the
	// published key stays collision-free.
	const bool have_wide_ids = p_submission_asset_ids.size() == p_instances.size();
	for (uint32_t i = 0; i < p_instances.size(); i++) {
		const uint64_t asset_id = have_wide_ids
				? p_submission_asset_ids[i]
				: uint64_t(p_instances[i].ids[0]);
		if (remap.asset_to_dense_id.has(asset_id)) {
			continue;
		}
		const uint32_t slot = _peek_streaming_asset_slot(asset_id);
		uint32_t dense_id = slot != kInvalidStreamingAssetId
				? p_streaming_system->get_dense_asset_id(slot)
				: kInvalidStreamingAssetId;
		if (dense_id == kInvalidStreamingAssetId) {
			dense_id = primary_dense_id;
		}
		remap.asset_to_dense_id.insert(asset_id, dense_id);
	}

	remap.generation = p_generation == 0 ? 1u : p_generation;
	remap.valid = true;
	return remap;
}

enum class LayoutHintValidationUsage : uint8_t {
	IO = 0,
	PRIMARY = 1,
};

enum class LayoutHintFailureReason : uint8_t {
	NONE = 0,
	HINTS_EMPTY,
	HINT_COUNT_ZERO,
	HINT_NON_CONTIGUOUS_COVERAGE,
	HINT_OVERLAPPING_RANGES,
	REMAP_SOURCE_COUNT_MISMATCH,
	REMAP_TOTAL_COUNT_MISMATCH,
	REMAP_SOURCE_INDEX_OUT_OF_RANGE,
	REMAP_SOURCE_INDEX_DUPLICATE,
	VALIDATION_ALLOCATION_FAILED,
	COUNT,
};

enum class LayoutHintFailureCategory : uint8_t {
	INPUT = 0,
	NON_CONTIGUOUS,
	INDEX_RANGE,
	REMAP,
	OTHER,
};

static const char *_layout_hint_usage_code(LayoutHintValidationUsage p_usage) {
	return p_usage == LayoutHintValidationUsage::PRIMARY ? "primary" : "io";
}

static const char *_layout_hint_reason_code(LayoutHintFailureReason p_reason) {
	switch (p_reason) {
		case LayoutHintFailureReason::NONE:
			return "none";
		case LayoutHintFailureReason::HINTS_EMPTY:
			return "hints_empty";
		case LayoutHintFailureReason::HINT_COUNT_ZERO:
			return "hint_count_zero";
		case LayoutHintFailureReason::HINT_NON_CONTIGUOUS_COVERAGE:
			return "hint_non_contiguous_coverage";
		case LayoutHintFailureReason::HINT_OVERLAPPING_RANGES:
			return "hint_overlapping_ranges";
		case LayoutHintFailureReason::REMAP_SOURCE_COUNT_MISMATCH:
			return "remap_source_count_mismatch";
		case LayoutHintFailureReason::REMAP_TOTAL_COUNT_MISMATCH:
			return "remap_total_count_mismatch";
		case LayoutHintFailureReason::REMAP_SOURCE_INDEX_OUT_OF_RANGE:
			return "remap_source_index_out_of_range";
		case LayoutHintFailureReason::REMAP_SOURCE_INDEX_DUPLICATE:
			return "remap_source_index_duplicate";
		case LayoutHintFailureReason::VALIDATION_ALLOCATION_FAILED:
			return "validation_allocation_failed";
		case LayoutHintFailureReason::COUNT:
			break;
	}
	return "unknown";
}

static LayoutHintFailureCategory _layout_hint_reason_category(LayoutHintFailureReason p_reason) {
	switch (p_reason) {
		case LayoutHintFailureReason::HINTS_EMPTY:
		case LayoutHintFailureReason::HINT_COUNT_ZERO:
			return LayoutHintFailureCategory::INPUT;
		case LayoutHintFailureReason::HINT_NON_CONTIGUOUS_COVERAGE:
		case LayoutHintFailureReason::HINT_OVERLAPPING_RANGES:
			return LayoutHintFailureCategory::NON_CONTIGUOUS;
		case LayoutHintFailureReason::REMAP_SOURCE_INDEX_OUT_OF_RANGE:
			return LayoutHintFailureCategory::INDEX_RANGE;
		case LayoutHintFailureReason::REMAP_SOURCE_COUNT_MISMATCH:
		case LayoutHintFailureReason::REMAP_TOTAL_COUNT_MISMATCH:
		case LayoutHintFailureReason::REMAP_SOURCE_INDEX_DUPLICATE:
			return LayoutHintFailureCategory::REMAP;
		case LayoutHintFailureReason::VALIDATION_ALLOCATION_FAILED:
			return LayoutHintFailureCategory::OTHER;
		case LayoutHintFailureReason::NONE:
		case LayoutHintFailureReason::COUNT:
			break;
	}
	return LayoutHintFailureCategory::OTHER;
}

static const char *_layout_hint_category_code(LayoutHintFailureCategory p_category) {
	switch (p_category) {
		case LayoutHintFailureCategory::INPUT:
			return "input";
		case LayoutHintFailureCategory::NON_CONTIGUOUS:
			return "non_contiguous";
		case LayoutHintFailureCategory::INDEX_RANGE:
			return "index_range";
		case LayoutHintFailureCategory::REMAP:
			return "remap";
		case LayoutHintFailureCategory::OTHER:
			return "other";
	}
	return "other";
}

static String _layout_hint_failure_detail(int p_hint_index, uint64_t p_detail_a, uint64_t p_detail_b) {
	if (p_hint_index < 0 && p_detail_a == 0 && p_detail_b == 0) {
		return String();
	}
	return vformat("hint_idx=%d detail_a=%d detail_b=%d",
			p_hint_index,
			static_cast<int64_t>(p_detail_a),
			static_cast<int64_t>(p_detail_b));
}

struct PrimaryStaticLayoutValidation {
	LayoutHintFailureReason reason = LayoutHintFailureReason::NONE;
	int hint_index = -1;
	uint64_t detail_a = 0;
	uint64_t detail_b = 0;
};

// Builds the PRIMARY (remapped) static chunk layout the orchestrator hands to
// GaussianStreamingSystem::set_primary_chunk_layout(). Per source index it applies the two checks of the streaming
// system's remap source-index loop (core/gaussian_streaming.cpp), in the same order: a source index past the splat count
// is REMAP_SOURCE_INDEX_OUT_OF_RANGE, a source index that appears twice is REMAP_SOURCE_INDEX_DUPLICATE. It does NOT
// apply the system's earlier total check (source index count == splat count, REMAP_SOURCE_COUNT_MISMATCH): a layout
// with gaps passes here and is still rejected only by the system.
// PR-Q6 (#906): the duplicate check was missing here, so the orchestrator accepted overlapping chunks that the streaming
// system then rejected, and the two diagnostics disagreed. When the payload count is unknown (p_splat_count == 0, a
// file-backed or streamed world without resident data, e.g. the C2a route) the range check is skipped, as before, and
// duplicates are found on a sorted copy of the layout's own indices instead of a bitmap: the indices come raw from the
// file, so a bitmap sized by the largest index could be ~4 GiB on the render thread, and an index of UINT32_MAX would
// overflow its size to zero (PR-Q6 review). The sorted copy is bounded by the layout size; it reports the smallest
// duplicated index and no chunk (hint_index -1), the reason is the same.
static PrimaryStaticLayoutValidation _build_primary_static_layout(const Vector<GaussianSplatRenderer::StaticChunk> &p_chunks,
		uint32_t p_splat_count, Vector<GaussianStreamingSystem::ChunkLayoutHint> &r_hints, Vector<uint32_t> &r_source_indices) {
	PrimaryStaticLayoutValidation failure;
	auto fail = [&](LayoutHintFailureReason p_reason, int p_hint_index = -1, uint64_t p_detail_a = 0, uint64_t p_detail_b = 0) {
		failure.reason = p_reason;
		failure.hint_index = p_hint_index;
		failure.detail_a = p_detail_a;
		failure.detail_b = p_detail_b;
		return failure;
	};
	r_hints.clear();
	r_source_indices.clear();

	uint64_t total_source_indices = 0;
	for (int chunk_idx = 0; chunk_idx < p_chunks.size(); chunk_idx++) {
		const GaussianSplatRenderer::StaticChunk &chunk = p_chunks[chunk_idx];
		if (chunk.indices.is_empty()) {
			return fail(LayoutHintFailureReason::HINT_COUNT_ZERO, chunk_idx);
		}
		total_source_indices += static_cast<uint64_t>(chunk.indices.size());
		if (total_source_indices > static_cast<uint64_t>(UINT32_MAX)) {
			return fail(LayoutHintFailureReason::REMAP_SOURCE_COUNT_MISMATCH, chunk_idx, total_source_indices, UINT32_MAX);
		}
	}
	if (total_source_indices == 0) {
		return fail(LayoutHintFailureReason::HINTS_EMPTY);
	}

	if (!gs_resize_or_fail(r_source_indices, static_cast<int64_t>(total_source_indices),
				"RenderStreamingOrchestrator primary layout source indices")) {
		return fail(LayoutHintFailureReason::VALIDATION_ALLOCATION_FAILED, -1, total_source_indices, 0);
	}
	// Duplicate bitmap only when the splat count is known; it is then sized by that count and every index reaching it
	// has passed the range check. Otherwise the sorted copy after the loop finds duplicates.
	const bool check_indices = p_splat_count > 0;
	Vector<uint8_t> seen;
	if (check_indices) {
		if (!gs_resize_or_fail(seen, static_cast<int64_t>(p_splat_count), "RenderStreamingOrchestrator primary layout duplicate check")) {
			return fail(LayoutHintFailureReason::VALIDATION_ALLOCATION_FAILED, -1, p_splat_count, 0);
		}
		memset(seen.ptrw(), 0, seen.size());
	}
	uint32_t write_offset = 0;
	for (int chunk_idx = 0; chunk_idx < p_chunks.size(); chunk_idx++) {
		const GaussianSplatRenderer::StaticChunk &chunk = p_chunks[chunk_idx];
		uint32_t chunk_read_offset = 0;
		while (chunk_read_offset < static_cast<uint32_t>(chunk.indices.size())) {
			const uint32_t remaining = static_cast<uint32_t>(chunk.indices.size()) - chunk_read_offset;
			const uint32_t split_count = MIN(GaussianStreamingSystem::CHUNK_SIZE, remaining);
			GaussianStreamingSystem::ChunkLayoutHint hint;
			hint.start_idx = 0;
			hint.count = split_count;
			hint.source_index_offset = write_offset;
			hint.source_indices_remapped = true;
			hint.bounds = chunk.bounds;
			hint.center = chunk.center;
			hint.radius = chunk.radius;
			r_hints.push_back(hint);
			for (uint32_t local_idx = 0; local_idx < split_count; local_idx++) {
				const uint32_t source_idx = chunk.indices[chunk_read_offset + local_idx];
				if (check_indices) {
					if (source_idx >= p_splat_count) {
						return fail(LayoutHintFailureReason::REMAP_SOURCE_INDEX_OUT_OF_RANGE, chunk_idx, source_idx, p_splat_count);
					}
					if (seen[source_idx] != 0) {
						return fail(LayoutHintFailureReason::REMAP_SOURCE_INDEX_DUPLICATE, chunk_idx, source_idx, 0);
					}
					seen.write[source_idx] = 1;
				}
				r_source_indices.write[write_offset + local_idx] = source_idx;
			}
			write_offset += split_count;
			chunk_read_offset += split_count;
		}
	}
	if (!check_indices) {
		Vector<uint32_t> sorted_indices;
		if (!gs_resize_or_fail(sorted_indices, static_cast<int64_t>(write_offset),
					"RenderStreamingOrchestrator primary layout duplicate check (unknown count)")) {
			return fail(LayoutHintFailureReason::VALIDATION_ALLOCATION_FAILED, -1, write_offset, 0);
		}
		memcpy(sorted_indices.ptrw(), r_source_indices.ptr(), sizeof(uint32_t) * write_offset);
		sorted_indices.sort();
		for (uint32_t i = 1; i < write_offset; i++) {
			if (sorted_indices[i] == sorted_indices[i - 1]) {
				return fail(LayoutHintFailureReason::REMAP_SOURCE_INDEX_DUPLICATE, -1, sorted_indices[i], 0);
			}
		}
	}
	if (write_offset != static_cast<uint32_t>(total_source_indices)) {
		return fail(LayoutHintFailureReason::REMAP_TOTAL_COUNT_MISMATCH, -1, write_offset, total_source_indices);
	}
	return failure;
}

String RenderStreamingOrchestrator::validate_primary_static_layout(const Vector<GaussianSplatRenderer::StaticChunk> &p_chunks,
		uint32_t p_splat_count) {
	Vector<GaussianStreamingSystem::ChunkLayoutHint> hints;
	Vector<uint32_t> source_indices;
	return _layout_hint_reason_code(_build_primary_static_layout(p_chunks, p_splat_count, hints, source_indices).reason);
}

static void _apply_static_layout_fallback_diagnostics(Dictionary &r_streaming_metrics,
		uint64_t p_fallback_total,
		uint64_t p_fallback_io_total,
		uint64_t p_fallback_primary_total,
		const HashMap<String, uint64_t> &p_reason_counts,
		const HashMap<String, uint64_t> &p_category_counts,
		const String &p_last_usage,
		const String &p_last_reason,
		const String &p_last_reason_category,
		const String &p_last_context,
		const String &p_last_detail) {
	Dictionary reason_counts;
	for (int i = 1; i < static_cast<int>(LayoutHintFailureReason::COUNT); i++) {
		const LayoutHintFailureReason reason = static_cast<LayoutHintFailureReason>(i);
		reason_counts[_layout_hint_reason_code(reason)] = static_cast<int64_t>(0);
	}
	for (const KeyValue<String, uint64_t> &E : p_reason_counts) {
		reason_counts[E.key] = static_cast<int64_t>(E.value);
	}

	Dictionary category_counts;
	category_counts["input"] = static_cast<int64_t>(0);
	category_counts["non_contiguous"] = static_cast<int64_t>(0);
	category_counts["index_range"] = static_cast<int64_t>(0);
	category_counts["remap"] = static_cast<int64_t>(0);
	category_counts["other"] = static_cast<int64_t>(0);
	for (const KeyValue<String, uint64_t> &E : p_category_counts) {
		category_counts[E.key] = static_cast<int64_t>(E.value);
	}

	Dictionary orchestrator_validation;
	orchestrator_validation["fallback_total"] = static_cast<int64_t>(p_fallback_total);
	orchestrator_validation["fallback_io_total"] = static_cast<int64_t>(p_fallback_io_total);
	orchestrator_validation["fallback_primary_total"] = static_cast<int64_t>(p_fallback_primary_total);
	orchestrator_validation["last_usage"] = p_last_usage;
	orchestrator_validation["last_reason"] = p_last_reason;
	orchestrator_validation["last_reason_category"] = p_last_reason_category;
	orchestrator_validation["last_context"] = p_last_context;
	orchestrator_validation["last_detail"] = p_last_detail;
	orchestrator_validation["reason_counts"] = reason_counts;
	orchestrator_validation["category_counts"] = category_counts;
	r_streaming_metrics["layout_hint_orchestrator_validation"] = orchestrator_validation;

	Dictionary layout_hint_validation;
	if (r_streaming_metrics.has("layout_hint_validation")) {
		const Variant existing_layout_validation = r_streaming_metrics["layout_hint_validation"];
		if (existing_layout_validation.get_type() == Variant::DICTIONARY) {
			layout_hint_validation = existing_layout_validation;
		}
	}
	layout_hint_validation["orchestrator_fallback_total"] = static_cast<int64_t>(p_fallback_total);
	layout_hint_validation["orchestrator_fallback_io_total"] = static_cast<int64_t>(p_fallback_io_total);
	layout_hint_validation["orchestrator_fallback_primary_total"] = static_cast<int64_t>(p_fallback_primary_total);
	layout_hint_validation["orchestrator_last_usage"] = p_last_usage;
	layout_hint_validation["orchestrator_last_reason"] = p_last_reason;
	layout_hint_validation["orchestrator_last_reason_category"] = p_last_reason_category;
	layout_hint_validation["orchestrator_last_context"] = p_last_context;
	layout_hint_validation["orchestrator_last_detail"] = p_last_detail;
	layout_hint_validation["orchestrator_reason_counts"] = reason_counts;
	layout_hint_validation["orchestrator_category_counts"] = category_counts;
	r_streaming_metrics["layout_hint_validation"] = layout_hint_validation;

	r_streaming_metrics["layout_hint_orchestrator_fallback_total"] = static_cast<int64_t>(p_fallback_total);
	r_streaming_metrics["layout_hint_orchestrator_fallback_io_total"] = static_cast<int64_t>(p_fallback_io_total);
	r_streaming_metrics["layout_hint_orchestrator_fallback_primary_total"] = static_cast<int64_t>(p_fallback_primary_total);
	r_streaming_metrics["layout_hint_orchestrator_last_usage"] = p_last_usage;
	r_streaming_metrics["layout_hint_orchestrator_last_reason"] = p_last_reason;
	r_streaming_metrics["layout_hint_orchestrator_last_reason_category"] = p_last_reason_category;
	r_streaming_metrics["layout_hint_orchestrator_last_context"] = p_last_context;
	r_streaming_metrics["layout_hint_orchestrator_last_detail"] = p_last_detail;
	r_streaming_metrics["layout_hint_orchestrator_reason_counts"] = reason_counts;
	r_streaming_metrics["layout_hint_orchestrator_category_counts"] = category_counts;

	const String existing_last_reason = r_streaming_metrics.get("layout_hint_last_reason", String("none"));
	if (p_fallback_total > 0 && existing_last_reason == String("none")) {
		r_streaming_metrics["layout_hint_last_reason"] = p_last_reason;
		r_streaming_metrics["layout_hint_last_reason_category"] = p_last_reason_category;
		r_streaming_metrics["layout_hint_last_context"] = p_last_context;
		r_streaming_metrics["layout_hint_last_usage"] = p_last_usage;
	}
}

enum class StreamingReadinessState : uint8_t {
	READY = 0,
	MISSING_STREAMING_SYSTEM,
	RUNTIME_BOOTSTRAP_PENDING,
	REGISTRATION_PENDING,
	MISSING_ATLAS_INPUTS,
	MISSING_CULL_INPUTS,
	MISSING_SORT_INPUTS,
	MISSING_RASTER_INPUTS,
};

static const char *_streaming_readiness_state_token(StreamingReadinessState p_state) {
	switch (p_state) {
		case StreamingReadinessState::READY:
			return "READY";
		case StreamingReadinessState::MISSING_STREAMING_SYSTEM:
			return "MISSING_STREAMING_SYSTEM";
		case StreamingReadinessState::RUNTIME_BOOTSTRAP_PENDING:
			return "RUNTIME_BOOTSTRAP_PENDING";
		case StreamingReadinessState::REGISTRATION_PENDING:
			return "REGISTRATION_PENDING";
		case StreamingReadinessState::MISSING_ATLAS_INPUTS:
			return "MISSING_ATLAS_INPUTS";
		case StreamingReadinessState::MISSING_CULL_INPUTS:
			return "MISSING_CULL_INPUTS";
		case StreamingReadinessState::MISSING_SORT_INPUTS:
			return "MISSING_SORT_INPUTS";
		case StreamingReadinessState::MISSING_RASTER_INPUTS:
			return "MISSING_RASTER_INPUTS";
		default:
			return "UNKNOWN";
	}
}

static String _streaming_not_ready_route_uid(StreamingReadinessState p_state) {
	return String("COMMON.SKIP.STREAMING_NOT_READY.") + String(_streaming_readiness_state_token(p_state));
}

static String _streaming_not_ready_reason(StreamingReadinessState p_state) {
	switch (p_state) {
		case StreamingReadinessState::READY:
			return "Streaming path ready";
		case StreamingReadinessState::MISSING_STREAMING_SYSTEM:
			return "Streaming system unavailable";
		case StreamingReadinessState::RUNTIME_BOOTSTRAP_PENDING:
			return "Streaming runtime bootstrap pending";
		case StreamingReadinessState::REGISTRATION_PENDING:
			return "Streaming asset registration pending";
		case StreamingReadinessState::MISSING_ATLAS_INPUTS:
			return "Streaming atlas inputs unavailable";
		case StreamingReadinessState::MISSING_CULL_INPUTS:
			return "Streaming cull inputs unavailable";
		case StreamingReadinessState::MISSING_SORT_INPUTS:
			return "Streaming sort inputs unavailable";
		case StreamingReadinessState::MISSING_RASTER_INPUTS:
			return "Streaming raster inputs unavailable";
		default:
			return "Streaming readiness unknown";
	}
}

// The fallback counters as they stood at the end of a frame, for the analytics overlay.
struct StaticLayoutFallbackSnapshot {
	uint64_t total = 0;
	uint64_t io_total = 0;
	uint64_t primary_total = 0;
	HashMap<String, uint64_t> reason_counts;
	HashMap<String, uint64_t> category_counts;
	String last_usage;
	String last_reason;
	String last_reason_category;
	String last_context;
	String last_detail;

	void apply(Dictionary &r_streaming_metrics) const {
		_apply_static_layout_fallback_diagnostics(r_streaming_metrics, total, io_total, primary_total, reason_counts,
				category_counts, last_usage, last_reason, last_reason_category, last_context, last_detail);
	}
};

static void _apply_streaming_render_readiness_diagnostics(Dictionary &r_streaming_metrics,
		StreamingReadinessState p_state,
		const String &p_detail = String()) {
	const bool ready = p_state == StreamingReadinessState::READY;
	const String state_token = String(_streaming_readiness_state_token(p_state));
	const String reason = _streaming_not_ready_reason(p_state);
	const String route_uid = ready ? String("INSTANCE.STREAMING") : _streaming_not_ready_route_uid(p_state);
	Dictionary readiness;
	readiness["state"] = state_token;
	readiness["reason"] = reason;
	readiness["ready"] = ready;
	readiness["route_uid"] = route_uid;
	if (!p_detail.is_empty()) {
		readiness["detail"] = p_detail;
	}
	r_streaming_metrics["render_readiness"] = readiness;
	r_streaming_metrics["render_readiness_state"] = state_token;
	r_streaming_metrics["render_readiness_reason"] = reason;
	r_streaming_metrics["render_readiness_ready"] = ready;
	r_streaming_metrics["render_readiness_route_uid"] = route_uid;
	if (!p_detail.is_empty()) {
		r_streaming_metrics["render_readiness_detail"] = p_detail;
	}
	if (!ready) {
		r_streaming_metrics["diagnostics_category"] = String("render_not_ready");
		r_streaming_metrics["diagnostics_reason"] = reason;
		r_streaming_metrics["diagnostics_fingerprint"] =
				String("render_not_ready.") + state_token.to_lower();
		r_streaming_metrics["diagnostics_has_failure"] = true;
		Dictionary diagnostics;
		if (r_streaming_metrics.has("diagnostics")) {
			const Variant existing = r_streaming_metrics["diagnostics"];
			if (existing.get_type() == Variant::DICTIONARY) {
				diagnostics = existing;
			}
		}
		diagnostics["reason"] = reason;
		diagnostics["render_readiness_state"] = state_token;
		diagnostics["render_readiness_route_uid"] = route_uid;
		if (!p_detail.is_empty()) {
			diagnostics["detail"] = p_detail;
		}
		r_streaming_metrics["diagnostics"] = diagnostics;
	}
}

static bool _is_debug_or_test_invariant_hard_fail_enabled() {
#if defined(DEBUG_ENABLED) || defined(TESTS_ENABLED)
	return true;
#else
	return false;
#endif
}

static bool _is_impossible_streaming_activation_violation(uint32_t p_instance_count,
		const InvariantViolation &p_violation) {
	if (!p_violation.has_violation()) {
		return false;
	}
	if (p_instance_count == 0) {
		return false;
	}
	return true;
}

struct OwnerMismatchRemediationResult {
	bool mismatch_detected = false;
	bool remediated = false;
	bool forced_invalidation = false;
};

static OwnerMismatchRemediationResult _remediate_instance_pipeline_buffer_owner_mismatch(
		GaussianSplatRenderer *p_renderer,
		RenderingDevice *p_active_rd,
		RID &r_buffer,
		uint32_t *r_capacity,
		const char *p_label) {
	OwnerMismatchRemediationResult result;
	if (!p_renderer || !p_active_rd || !r_buffer.is_valid()) {
		return result;
	}

	RenderingDevice *owner = p_renderer->get_resource_owner(r_buffer, nullptr);
	ResourceOwnerMismatchContract::Inputs contract_inputs;
	contract_inputs.rid_valid = r_buffer.is_valid();
	contract_inputs.has_owner = owner != nullptr;
	contract_inputs.owner_instance_id = owner ? owner->get_device_instance_id() : 0;
	contract_inputs.active_instance_id = p_active_rd->get_device_instance_id();
	ResourceOwnerMismatchContract::Decision decision =
			ResourceOwnerMismatchContract::evaluate(contract_inputs);
	String decision_error;
	if (!ResourceOwnerMismatchContract::validate(contract_inputs, decision, &decision_error)) {
		ERR_PRINT(vformat("[GaussianSplatRenderer] Owner-mismatch contract violation for %s: %s",
				p_label ? String(p_label) : String("instance_buffer"),
				decision_error));
		decision.mismatch_detected = true;
		decision.should_attempt_release = true;
		decision.should_force_invalidate_after_release = true;
	}
	if (!decision.mismatch_detected) {
		return result;
	}

	result.mismatch_detected = true;
	if (decision.should_attempt_release) {
		p_renderer->free_owned_resource(owner ? owner : p_active_rd, r_buffer);
	}
	if (r_capacity) {
		*r_capacity = 0;
	}
	if (!r_buffer.is_valid()) {
		result.remediated = true;
		return result;
	}

	RenderingDevice *post_owner = p_renderer->get_resource_owner(r_buffer, nullptr);
	if (decision.should_force_invalidate_after_release ||
			!post_owner ||
			post_owner != p_active_rd) {
		result.forced_invalidation = true;
		p_renderer->forget_resource_owner(r_buffer);
		r_buffer = RID();
		if (r_capacity) {
			*r_capacity = 0;
		}
	}

	if (r_buffer.is_valid()) {
		RenderingDevice *validated_owner = p_renderer->get_resource_owner(r_buffer, nullptr);
		result.remediated = validated_owner == p_active_rd;
	} else {
		result.remediated = true;
	}

	if (!result.remediated) {
		ERR_PRINT(vformat("[GaussianSplatRenderer] Owner-mismatch remediation failed for %s; forcing handle invalidation.",
				p_label ? String(p_label) : String("instance_buffer")));
		p_renderer->forget_resource_owner(r_buffer);
		r_buffer = RID();
		if (r_capacity) {
			*r_capacity = 0;
		}
		result.forced_invalidation = true;
		result.remediated = true;
	}

	return result;
}

static void _collect_instance_pipeline_residency_requests(const LocalVector<InstanceDataGPU> &p_instance_cache,
		const LocalVector<uint32_t> &p_streaming_slots,
		HashMap<uint32_t, uint32_t> &r_lod_mask_cache,
		GaussianStreamingSystem *p_streaming_system,
		int *r_request_count = nullptr) {
	if (r_request_count) {
		*r_request_count = 0;
	}
	if (p_instance_cache.is_empty()) {
		return;
	}

	// request_asset_residency() keys on the SAME uint32 streaming-registry identity
	// as register_asset(), so it must receive the orchestrator's projected slot, not
	// the truncated 64-bit ObjectID that InstanceDataGPU::ids[0] still carries at this
	// pre-remap stage. The caller supplies the parallel projected-slot array; we fall
	// back to the legacy ids[0] tag only for callers that cannot provide it.
	const bool have_projected_slots = p_streaming_slots.size() == p_instance_cache.size();
	r_lod_mask_cache.clear();
	r_lod_mask_cache.reserve(p_instance_cache.size());
	for (uint32_t i = 0; i < p_instance_cache.size(); i++) {
		const InstanceDataGPU &entry = p_instance_cache[i];
		const uint32_t asset_id = have_projected_slots ? p_streaming_slots[i] : entry.ids[0];
		if (asset_id == 0 || asset_id == kInvalidStreamingAssetId) {
			continue;
		}
		const uint32_t lod_level = MIN<uint32_t>(entry.lod[0], GS_MAX_ASSET_LODS - 1);
		uint32_t *mask = r_lod_mask_cache.getptr(asset_id);
		if (!mask) {
			r_lod_mask_cache.insert(asset_id, 1u << lod_level);
		} else {
			*mask |= (1u << lod_level);
		}
	}

	for (const KeyValue<uint32_t, uint32_t> &E : r_lod_mask_cache) {
		const uint32_t asset_id = E.key;
		uint32_t mask = E.value;
		for (uint32_t lod = 0; lod < GS_MAX_ASSET_LODS; lod++) {
			if (mask & (1u << lod)) {
				p_streaming_system->request_asset_residency(asset_id, lod);
				if (r_request_count) {
					(*r_request_count)++;
				}
			}
		}
	}
}

RenderStreamingOrchestrator::RenderStreamingOrchestrator(const RenderStreamingOrchestratorDependencies &p_dependencies) :
		renderer(p_dependencies.renderer),
		data_orchestrator(p_dependencies.data_orchestrator),
		device_orchestrator(p_dependencies.device_orchestrator),
		runtime_ports(p_dependencies.runtime_ports) {
	ERR_FAIL_NULL(renderer);
	ERR_FAIL_NULL(data_orchestrator);
	ERR_FAIL_NULL(device_orchestrator);
	ERR_FAIL_COND_MSG(runtime_ports.ensure_rendering_device == nullptr, "RenderStreamingOrchestrator requires ensure_rendering_device runtime port.");
	ERR_FAIL_COND_MSG(runtime_ports.build_cull_projection == nullptr, "RenderStreamingOrchestrator requires build_cull_projection runtime port.");
	ERR_FAIL_COND_MSG(runtime_ports.validate_cull_projection_contract == nullptr, "RenderStreamingOrchestrator requires validate_cull_projection_contract runtime port.");
	ERR_FAIL_COND_MSG(runtime_ports.clear_instance_pipeline_buffers == nullptr, "RenderStreamingOrchestrator requires clear_instance_pipeline_buffers runtime port.");
	ERR_FAIL_COND_MSG(runtime_ports.update_instance_buffer == nullptr, "RenderStreamingOrchestrator requires update_instance_buffer runtime port.");
	ERR_FAIL_COND_MSG(runtime_ports.run_cull_sort_pipeline_frame == nullptr, "RenderStreamingOrchestrator requires run_cull_sort_pipeline_frame runtime port.");
	ERR_FAIL_COND_MSG(runtime_ports.get_cull_radius_multiplier == nullptr, "RenderStreamingOrchestrator requires get_cull_radius_multiplier runtime port.");
	ERR_FAIL_COND_MSG(runtime_ports.get_cull_frustum_plane_slack == nullptr, "RenderStreamingOrchestrator requires get_cull_frustum_plane_slack runtime port.");
}

uint32_t RenderStreamingOrchestrator::_project_streaming_asset_slot(uint64_t p_object_id) {
	// Synthetic primary/world id maps to the reserved slot 0 and must never consume a
	// real slot. Callers already skip asset_id==0 via their own guards, but keep this
	// here so the projection is self-consistent even if a 0 leaks through.
	if (p_object_id == uint64_t(kPrimaryStreamingAssetId)) {
		return kPrimaryStreamingAssetId;
	}
	if (const uint32_t *existing = streaming_asset_slot_by_object_id.getptr(p_object_id)) {
		return *existing;
	}
	uint32_t slot;
	if (!streaming_asset_slot_free_list.is_empty()) {
		slot = streaming_asset_slot_free_list[streaming_asset_slot_free_list.size() - 1];
		streaming_asset_slot_free_list.remove_at(streaming_asset_slot_free_list.size() - 1);
	} else {
		// kInvalidStreamingAssetId (UINT32_MAX) is reserved as the "no slot" sentinel;
		// never hand it out as a real slot. In practice the counter cannot reach it.
		slot = streaming_asset_slot_next;
		if (streaming_asset_slot_next != kInvalidStreamingAssetId) {
			streaming_asset_slot_next++;
		}
	}
	streaming_asset_slot_by_object_id.insert(p_object_id, slot);
	streaming_object_id_by_slot.insert(slot, p_object_id);
	return slot;
}

uint32_t RenderStreamingOrchestrator::_peek_streaming_asset_slot(uint64_t p_object_id) const {
	if (p_object_id == uint64_t(kPrimaryStreamingAssetId)) {
		return kPrimaryStreamingAssetId;
	}
	if (const uint32_t *existing = streaming_asset_slot_by_object_id.getptr(p_object_id)) {
		return *existing;
	}
	return kInvalidStreamingAssetId;
}

void RenderStreamingOrchestrator::_release_streaming_asset_slot(uint32_t p_slot) {
	// Slot 0 is the reserved primary slot and is never tracked in the maps.
	if (p_slot == kPrimaryStreamingAssetId || p_slot == kInvalidStreamingAssetId) {
		return;
	}
	const uint64_t *object_id_ptr = streaming_object_id_by_slot.getptr(p_slot);
	if (!object_id_ptr) {
		return;
	}
	// Copy out before erasing; object_id_ptr points into streaming_object_id_by_slot.
	const uint64_t object_id = *object_id_ptr;
	streaming_asset_slot_by_object_id.erase(object_id);
	streaming_object_id_by_slot.erase(p_slot);
	streaming_asset_slot_free_list.push_back(p_slot);
}

void RenderStreamingOrchestrator::invalidate_instance_pipeline_caches() {
	instance_pipeline_assets.clear();
	instance_pipeline_assets_next.clear();
	instance_pipeline_assets_to_remove.clear();
	instance_pipeline_assets_cache.clear();
	instance_pipeline_instance_cache.clear();
	instance_pipeline_submission_asset_ids_cache.clear();
	instance_pipeline_asset_versions.clear();
	instance_pipeline_lod_mask_cache.clear();
	// NOTE: do NOT reset the slot projection here. This only clears the orchestrator's
	// local tracking; it does NOT unregister assets from the GaussianStreamingSystem,
	// which can still be alive (e.g. the director-null sync path). If we re-based the
	// projection while those registrations persisted, the next sync could hand slot N to
	// a different ObjectID while the streaming system still holds the old slot-N entry, so
	// register_asset() would mutate the wrong registration. The projection must stay stable
	// (ObjectID->slot) for as long as the streaming registry lives; it is reset only when a
	// fresh streaming system is created (see ensure_instance_streaming_system) and it
	// self-cleans per asset via _release_streaming_asset_slot in the unregister path.
	instance_pipeline_asset_snapshot_generation = 0;
	instance_pipeline_empty_asset_sync_streak = 0;
	visible_lod_selection._internal_get_instances().clear();
	visible_lod_selection.residency_request_count = 0;
	visible_lod_selection_generation = 0;
}

bool RenderStreamingOrchestrator::refresh_instance_asset_snapshot(GaussianSplatSceneDirector *p_director, bool p_trace_enabled) {
	if (!p_director) {
		instance_pipeline_assets_cache.clear();
		instance_pipeline_asset_snapshot_generation = 0;
		return false;
	}

	const uint64_t asset_generation = p_director->get_instance_asset_generation_for_renderer(renderer);
	const bool cache_hit = asset_generation != 0 && instance_pipeline_asset_snapshot_generation == asset_generation;
	if (cache_hit) {
		if (p_trace_enabled) {
			GaussianSplatting::debug_trace_record_event("instance_pipeline",
					vformat("SyncAssets cached generation=%d collected=%d",
							static_cast<int64_t>(asset_generation),
							instance_pipeline_assets_cache.size()),
					false);
		}
		return true;
	}

	instance_pipeline_assets_cache.clear();
	p_director->collect_instance_assets_for_renderer(renderer, instance_pipeline_assets_cache);
	if (instance_pipeline_assets_cache.size() > 1) {
		InstanceAssetRegistration *asset_cache_ptr = instance_pipeline_assets_cache.ptr();
		std::sort(asset_cache_ptr, asset_cache_ptr + instance_pipeline_assets_cache.size(),
				[](const InstanceAssetRegistration &a, const InstanceAssetRegistration &b) {
					return a.asset_id < b.asset_id;
				});
	}
	instance_pipeline_asset_snapshot_generation = asset_generation;
	if (p_trace_enabled) {
		GaussianSplatting::debug_trace_record_event("instance_pipeline",
				vformat("SyncAssets collected=%d generation=%d", instance_pipeline_assets_cache.size(),
						static_cast<int64_t>(asset_generation)),
				false);
	}
	return true;
}

const RenderStreamingOrchestrator::VisibleLODSelection &RenderStreamingOrchestrator::produce_visible_lod_selection(
		GaussianSplatSceneDirector *p_director,
		GaussianStreamingSystem *p_streaming_system,
		const Vector3 &p_camera_origin) {
	visible_lod_selection.residency_request_count = 0;

	if (!p_director || !p_streaming_system) {
		visible_lod_selection._internal_get_instances().clear();
		visible_lod_selection_generation = 0;
		return visible_lod_selection;
	}

	const LODConfig &lod_config = p_streaming_system->get_lod_config();
	const float hysteresis_zone = p_streaming_system->get_lod_hysteresis_zone();
	p_director->update_instance_lods_for_renderer(renderer, p_camera_origin, lod_config, hysteresis_zone);
	const uint64_t instance_generation = _mix_content_generation(
			p_director->get_instance_generation_for_renderer(renderer),
			p_director->get_sphere_effector_generation_for_renderer(renderer));
	if (instance_generation != 0 && visible_lod_selection_generation == instance_generation) {
		return visible_lod_selection;
	}

	visible_lod_selection._internal_get_instances().clear();
	visible_lod_selection._internal_get_submission_asset_ids().clear();
	p_director->build_instance_buffer_for_renderer(renderer, visible_lod_selection._internal_get_instances(),
			false, &visible_lod_selection._internal_get_submission_asset_ids());
	visible_lod_selection_generation = instance_generation;

	return visible_lod_selection;
}

bool RenderStreamingOrchestrator::apply_chunk_drawn_cap(GaussianStreamingSystem *p_streaming_system, uint32_t p_cap,
		const Transform3D &p_camera_transform, const Projection &p_projection) {
	const uint32_t instance_count = instance_pipeline_instance_cache.size();
	HashMap<uint32_t, uint32_t> instance_counts;
	if (instance_pipeline_submission_asset_ids_cache.size() != instance_count) {
		return false; // The instance-contract validator rejects mismatched submissions.
	}
	for (uint64_t submission_id : instance_pipeline_submission_asset_ids_cache) {
		const uint32_t asset_id = _peek_streaming_asset_slot(submission_id);
		if (asset_id != UINT32_MAX) {
			instance_counts[asset_id]++;
		}
	}
	// O(chunks + instances), no transforms/frustum tests. All nominal resident
	// effective counts are charged, including offscreen chunks, so this is an
	// upper bound on GPU emission. A fitting frame retains the original plan.
	const bool retained_admission = p_streaming_system->has_draw_cap_metadata();
	if (!p_streaming_system->drawn_splat_cap_would_bind(p_cap, instance_counts)) {
		if (retained_admission) { p_streaming_system->publish_drawn_splat_metadata(); }
		return false;
	}
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	LocalVector<StreamingVisibilityController::DrawInstance> draw_instances;
	if (instance_pipeline_submission_asset_ids_cache.size() == instance_count) {
		for (uint32_t i = 0; i < instance_count; i++) {
			const uint32_t asset_id = _peek_streaming_asset_slot(instance_pipeline_submission_asset_ids_cache[i]);
			if (asset_id == UINT32_MAX) {
				continue; // The instance-contract validator rejects an unmapped submission.
			}
			const InstanceDataGPU &instance = instance_pipeline_instance_cache[i];
			StreamingVisibilityController::DrawInstance draw_instance;
			draw_instance.asset_id = asset_id;
			if ((instance.ids[1] & GS_INSTANCE_FLAG_ROTATION_IDENTITY) == 0) {
				draw_instance.transform.basis = Basis(Quaternion(instance.rotation[0], instance.rotation[1], instance.rotation[2], instance.rotation[3]));
			}
			if ((instance.ids[1] & GS_INSTANCE_FLAG_SCALE_IDENTITY) == 0) {
				const float scale = Math::abs(instance.translation_scale[3]);
				draw_instance.transform.basis.scale(Vector3(scale, scale, scale));
			}
			if ((instance.ids[1] & GS_INSTANCE_FLAG_TRANSLATION_ZERO) == 0) {
				draw_instance.transform.origin = Vector3(instance.translation_scale[0], instance.translation_scale[1], instance.translation_scale[2]);
			}
			draw_instances.push_back(draw_instance);
		}
	}
	const GPUCuller *culler = state_view.get_gpu_culler();
	p_streaming_system->apply_drawn_splat_admission(p_cap, draw_instances, p_camera_transform, p_projection,
			culler && culler->get_config().frustum_culling,
			culler ? culler->get_config().cull_frustum_plane_slack : 1.0f);
	return true;
}

void RenderStreamingOrchestrator::consume_visible_lod_selection_for_residency(
		const VisibleLODSelection &p_selection,
		GaussianStreamingSystem *p_streaming_system,
		bool p_trace_enabled) {
	if (!p_streaming_system) {
		return;
	}

	p_streaming_system->begin_residency_requests();
	if (p_trace_enabled) {
		GaussianSplatting::debug_trace_record_event("instance_pipeline",
				vformat("Residency instance_cache_size=%d", p_selection.get_instances().size()),
				false);
	}

	visible_lod_selection.residency_request_count = 0;
	if (p_selection.has_instances()) {
		// Resolve each instance's residency key in the streaming-registry identity
		// space: project the parallel 64-bit submission id through the same slot
		// projection sync_instance_pipeline_assets() used at register time, so
		// request_asset_residency() targets the registered slot rather than the
		// truncated ObjectID carried by ids[0]. _peek (not _project) because the
		// slot is already assigned during the sync that runs before this consume;
		// an unassigned slot (UINT32_MAX) is skipped, matching the prior behavior of
		// a residency request against an unregistered asset.
		const LocalVector<InstanceDataGPU> &instances = p_selection.get_instances();
		const LocalVector<uint64_t> &submission_ids = p_selection.get_submission_asset_ids();
		LocalVector<uint32_t> streaming_slots;
		if (submission_ids.size() == instances.size()) {
			streaming_slots.resize(instances.size());
			for (uint32_t i = 0; i < instances.size(); i++) {
				streaming_slots[i] = _peek_streaming_asset_slot(submission_ids[i]);
			}
		}
		int request_count = 0;
		_collect_instance_pipeline_residency_requests(
				instances,
				streaming_slots,
				instance_pipeline_lod_mask_cache,
				p_streaming_system,
				&request_count);
		visible_lod_selection.residency_request_count = static_cast<uint32_t>(MAX(request_count, 0));
	}

	if (p_trace_enabled) {
		GaussianSplatting::debug_trace_record_event("instance_pipeline",
				vformat("Residency lod_masks=%d requests=%d",
						instance_pipeline_lod_mask_cache.size(),
						visible_lod_selection.residency_request_count),
				false);
	}
	p_streaming_system->finalize_residency_requests();
}

bool RenderStreamingOrchestrator::ensure_instance_streaming_system(const GaussianSplatRenderer::FrameBackendPlan &p_backend_plan) {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	StreamingState &streaming_state = state_mut.get_streaming_state_mut();
	// Runtime-policy gate: when the shared policy prefers resident, never create the streaming system.
	// This remains the single chokepoint for the streaming bootstrap callers.
	if (p_backend_plan.prefer_resident_backend || !p_backend_plan.streaming_requested) {
		streaming_bootstrap_retry_after_frame = 0;
		streaming_bootstrap_last_error = p_backend_plan.prefer_resident_backend
				? String("resident_backend_selected")
				: String("streaming_not_requested");
		return false;
	}

	if (streaming_state.current_streaming_system.is_valid()) {
		streaming_bootstrap_retry_after_frame = 0;
		streaming_bootstrap_last_error = "none";
		return true;
	}
	const uint64_t current_frame = state_view.get_frame_state_view().frame_counter;
	if (streaming_bootstrap_retry_after_frame > current_frame) {
		return false;
	}
	streaming_state.last_streaming_init_attempt_frame = current_frame;
	if (!(renderer->*runtime_ports.ensure_rendering_device)("instance_pipeline_streaming")) {
		streaming_bootstrap_last_error = "rendering_device_unavailable";
		streaming_bootstrap_retry_after_frame = current_frame + kStreamingBootstrapRetryCooldownFrames;
		return false;
	}
	RenderingDevice *rd = state_view.get_rendering_device();
	if (!rd) {
		streaming_bootstrap_last_error = "rendering_device_null";
		streaming_bootstrap_retry_after_frame = current_frame + kStreamingBootstrapRetryCooldownFrames;
		return false;
	}

	Ref<GaussianStreamingSystem> streaming_system;
	streaming_system.instantiate();
	// A brand-new streaming system starts with an empty registry, so re-base the slot
	// projection to match: clear both maps + the free list and restart the counter at 1
	// (slot 0 stays reserved for kPrimaryStreamingAssetId). This is the ONLY place the
	// projection resets — invalidate_instance_pipeline_caches must not, because it leaves
	// existing registrations intact. Subsequent syncs assign collision-free slots against
	// this fresh registry.
	streaming_asset_slot_by_object_id.clear();
	streaming_object_id_by_slot.clear();
	streaming_asset_slot_free_list.clear();
	streaming_asset_slot_next = 1;
	GaussianStreamingSystem::ConfigOverrides overrides;
	if (data_orchestrator) {
		overrides = data_orchestrator->get_streaming_config_overrides();
	}
	// Instance pipeline: disable VRAM auto-regulation.
	// All instances share the same atlas chunks, so thrashing detection
	// falsely triggers (load+evict during initialization → regulation spiral).
	// The atlas for instance pipeline is small and stable — regulation is unnecessary.
	// Load max_chunks from project settings to avoid coupling with max_splat_count (Issue #798)
	VRAMBudgetConfig instance_budget = VRAMBudgetConfig::load_from_project_settings();
	instance_budget.auto_regulate_enabled = false;
	instance_budget.min_chunks = 4;
	overrides.override_vram_budget = true;
	overrides.vram_budget_config = instance_budget;
	streaming_system->set_config_overrides(overrides);
	streaming_system->set_chunk_radius_multiplier(
			(renderer->*runtime_ports.get_cull_radius_multiplier)() *
			(renderer->*runtime_ports.get_cull_frustum_plane_slack)());
	const Ref<GaussianData> primary_data = state_view.get_scene_state().gaussian_data;
	if (primary_data.is_valid() && primary_data->get_count() > 0) {
		// World/static callers can populate primary gaussian data before any SceneDirector
		// registrations exist. Bootstrap the streaming runtime from that data so the
		// instance pipeline can still come up without resident-path fallback.
		streaming_system->initialize_with_device(primary_data, rd);
	} else {
		streaming_system->initialize_empty(rd);
	}
	// A streamed (file-backed) world's payload source stays on the renderer (set_file_backed_payload_source); only the
	// streaming system that held it is gone. Hand it to the new system as the data path does when it creates one
	// (RenderDataOrchestrator::update_gpu_buffers_with_real_data), or a world whose streaming system was reset never
	// registers its asset again and every frame resets the system (instances_without_registered_assets).
	if (streaming_state.pending_payload_source.is_valid() && streaming_state.pending_payload_source->is_valid()) {
		streaming_system->set_chunk_payload_source(0 /* PRIMARY_ASSET_ID */, streaming_state.pending_payload_source);
	}
	if (streaming_state.memory_stream.is_valid()) {
		streaming_system->attach_memory_stream(streaming_state.memory_stream);
	}
	String init_error;
	if (!streaming_system->is_runtime_ready(&init_error)) {
		ERR_PRINT(vformat("[GaussianSplatRenderer] Failed to initialize streaming bootstrap: %s", init_error));
		streaming_bootstrap_last_error = init_error;
		streaming_bootstrap_retry_after_frame = current_frame + kStreamingBootstrapRetryCooldownFrames;
		return false;
	}
	streaming_state.current_streaming_system = streaming_system;
	// #1087: push the load distance limit once the runtime exists, from current
	// settings (a settings change can be what recreated this system).
	streaming_system->reload_config_if_dirty();
	streaming_system->set_load_distance_limit(renderer->refresh_streaming_load_distance_limit());
	streaming_state.use_streamed_data = false;
	streaming_state.cached_streamed_indices_valid = false;
	streaming_state.current_stream_gpu_buffer = RID();
	streaming_state.streaming_gpu_splat_count = 0;
	streaming_state.streaming_gpu_total_capacity = 0;
	streaming_state.streamed_indices_are_local = false;
	streaming_bootstrap_retry_after_frame = 0;
	streaming_bootstrap_last_error = "none";
	invalidate_instance_pipeline_caches();
	// Streaming system can be recreated while static chunk revision stays unchanged.
	// Force one sync cache miss so primary/io chunk layout hints are reapplied.
	static_layout_cache_revision = UINT64_MAX;
	static_layout_cache_hints.clear();
	static_layout_cache_valid = false;
	static_layout_warned_non_contiguous = false;
	static_layout_fallback_total = 0;
	static_layout_fallback_io_total = 0;
	static_layout_fallback_primary_total = 0;
	static_layout_fallback_reason_counts.clear();
	static_layout_fallback_category_counts.clear();
	static_layout_fallback_last_usage = "none";
	static_layout_fallback_last_reason = "none";
	static_layout_fallback_last_reason_category = "other";
	static_layout_fallback_last_context = "none";
	static_layout_fallback_last_detail = "none";
	static_layout_bound_asset_id = UINT32_MAX;
	primary_layout_cache_hints.clear();
	primary_layout_cache_source_indices.clear();
	primary_layout_cache_valid = false;
	primary_layout_warned_invalid = false;
	return streaming_state.current_streaming_system.is_valid();
}

void RenderStreamingOrchestrator::sync_instance_pipeline_assets(GaussianStreamingSystem *p_streaming_system) {
	const bool trace_enabled = GaussianSplatting::debug_trace_is_enabled();
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	if (!p_streaming_system) {
		if (trace_enabled) {
			GaussianSplatting::debug_trace_record_event("instance_pipeline", "SyncAssets FAIL: streaming_system=NULL", true);
		}
		invalidate_instance_pipeline_caches();
		return;
	}
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	if (!director) {
		if (trace_enabled) {
			GaussianSplatting::debug_trace_record_event("instance_pipeline", "SyncAssets FAIL: director=NULL", true);
		}
		invalidate_instance_pipeline_caches();
		return;
	}
	refresh_instance_asset_snapshot(director, trace_enabled);
	bool transient_empty_asset_sync = false;
	if (instance_pipeline_assets_cache.is_empty()) {
		if (!instance_pipeline_assets.is_empty()) {
			instance_pipeline_empty_asset_sync_streak++;
			transient_empty_asset_sync = instance_pipeline_empty_asset_sync_streak < kInstanceAssetEmptySyncGraceFrames;
			if (trace_enabled && transient_empty_asset_sync) {
				GaussianSplatting::debug_trace_record_event("instance_pipeline",
						vformat("SyncAssets transient-empty streak=%d/%d (keeping previous asset registration)",
								instance_pipeline_empty_asset_sync_streak, kInstanceAssetEmptySyncGraceFrames - 1u),
						false);
			}
		} else {
			instance_pipeline_empty_asset_sync_streak = 0;
		}
	} else {
		instance_pipeline_empty_asset_sync_streak = 0;
	}

	const auto &cull_state = state_view.get_subsystem_state_view().gpu_culler->get_state();
	const Vector<GaussianSplatRenderer::StaticChunk> &static_chunks = cull_state.static_chunks;
	const uint64_t static_chunks_revision = cull_state.static_chunks_revision;
	const bool static_layout_cache_miss = static_layout_cache_revision != static_chunks_revision;
	const uint32_t prev_bound_asset_id = static_layout_bound_asset_id;
	bool static_layout_rebind_required = false;
	LayoutHintFailureReason primary_layout_failure_reason = LayoutHintFailureReason::NONE;
	int primary_layout_failure_hint_index = -1;
	uint64_t primary_layout_failure_detail_a = 0;
	uint64_t primary_layout_failure_detail_b = 0;
	auto set_primary_layout_failure = [&](LayoutHintFailureReason p_reason,
			int p_hint_index = -1,
			uint64_t p_detail_a = 0,
			uint64_t p_detail_b = 0) {
		if (primary_layout_failure_reason == LayoutHintFailureReason::NONE) {
			primary_layout_failure_reason = p_reason;
			primary_layout_failure_hint_index = p_hint_index;
			primary_layout_failure_detail_a = p_detail_a;
			primary_layout_failure_detail_b = p_detail_b;
		}
	};
	LayoutHintFailureReason io_layout_failure_reason = LayoutHintFailureReason::NONE;
	int io_layout_failure_hint_index = -1;
	uint64_t io_layout_failure_detail_a = 0;
	uint64_t io_layout_failure_detail_b = 0;
	auto set_io_layout_failure = [&](LayoutHintFailureReason p_reason,
			int p_hint_index = -1,
			uint64_t p_detail_a = 0,
			uint64_t p_detail_b = 0) {
		if (io_layout_failure_reason == LayoutHintFailureReason::NONE) {
			io_layout_failure_reason = p_reason;
			io_layout_failure_hint_index = p_hint_index;
			io_layout_failure_detail_a = p_detail_a;
			io_layout_failure_detail_b = p_detail_b;
		}
	};
	auto record_static_layout_fallback = [&](LayoutHintValidationUsage p_usage,
			LayoutHintFailureReason p_reason,
			const String &p_context,
			int p_hint_index = -1,
			uint64_t p_detail_a = 0,
			uint64_t p_detail_b = 0) {
		if (p_reason == LayoutHintFailureReason::NONE) {
			return;
		}
		static_layout_fallback_total++;
		if (p_usage == LayoutHintValidationUsage::PRIMARY) {
			static_layout_fallback_primary_total++;
		} else {
			static_layout_fallback_io_total++;
		}
		const String reason_code = _layout_hint_reason_code(p_reason);
		const String category_code = _layout_hint_category_code(_layout_hint_reason_category(p_reason));
		uint64_t *reason_count = static_layout_fallback_reason_counts.getptr(reason_code);
		if (!reason_count) {
			static_layout_fallback_reason_counts.insert(reason_code, 1);
		} else {
			(*reason_count)++;
		}
		uint64_t *category_count = static_layout_fallback_category_counts.getptr(category_code);
		if (!category_count) {
			static_layout_fallback_category_counts.insert(category_code, 1);
		} else {
			(*category_count)++;
		}
		static_layout_fallback_last_usage = _layout_hint_usage_code(p_usage);
		static_layout_fallback_last_reason = reason_code;
		static_layout_fallback_last_reason_category = category_code;
		static_layout_fallback_last_context = p_context;
		const String detail = _layout_hint_failure_detail(p_hint_index, p_detail_a, p_detail_b);
		static_layout_fallback_last_detail = detail.is_empty() ? String("none") : detail;
	};
	if (static_layout_cache_miss) {
		static_layout_cache_revision = static_chunks_revision;
		static_layout_cache_hints.clear();
		static_layout_cache_valid = false;
		static_layout_warned_non_contiguous = false;
		primary_layout_cache_hints.clear();
		primary_layout_cache_source_indices.clear();
		primary_layout_cache_valid = false;
		primary_layout_warned_invalid = false;
		// Layout changed: force deterministic rebind of the target asset.
		static_layout_bound_asset_id = UINT32_MAX;
		static_layout_rebind_required = true;

		if (static_chunks.is_empty()) {
			static_layout_cache_valid = true;
			primary_layout_cache_valid = true;
		} else {
			const Ref<GaussianData> primary_data = state_view.get_scene_state().gaussian_data;
			const uint32_t primary_splat_count = primary_data.is_valid() ? primary_data->get_count() : 0;
			const PrimaryStaticLayoutValidation primary_validation = _build_primary_static_layout(static_chunks,
					primary_splat_count, primary_layout_cache_hints, primary_layout_cache_source_indices);
			const bool primary_layout_valid = primary_validation.reason == LayoutHintFailureReason::NONE;
			if (!primary_layout_valid) {
				set_primary_layout_failure(primary_validation.reason, primary_validation.hint_index,
						primary_validation.detail_a, primary_validation.detail_b);
			}
			primary_layout_cache_valid = primary_layout_valid;
			if (!primary_layout_cache_valid) {
				primary_layout_cache_hints.clear();
				primary_layout_cache_source_indices.clear();
			}

			Vector<GaussianStreamingSystem::ChunkLayoutHint> layout_hints;
			layout_hints.resize(static_chunks.size());
			struct ChunkLayoutRange {
				uint32_t start = 0;
				uint32_t end = 0;
				int hint_index = -1;
			};
			LocalVector<ChunkLayoutRange> layout_ranges;
			layout_ranges.resize(static_chunks.size());
			bool layout_valid = true;
			for (int chunk_idx = 0; chunk_idx < static_chunks.size(); chunk_idx++) {
				const GaussianSplatRenderer::StaticChunk &chunk = static_chunks[chunk_idx];
				if (chunk.indices.is_empty()) {
					set_io_layout_failure(LayoutHintFailureReason::HINT_COUNT_ZERO, chunk_idx);
					layout_valid = false;
					break;
				}
				uint32_t min_idx = UINT32_MAX;
				uint32_t max_idx = 0;
				for (int i = 0; i < chunk.indices.size(); i++) {
					const uint32_t idx = chunk.indices[i];
					min_idx = MIN(min_idx, idx);
					max_idx = MAX(max_idx, idx);
				}
				const uint64_t expected_count = uint64_t(max_idx) - uint64_t(min_idx) + 1;
				if (expected_count != static_cast<uint64_t>(chunk.indices.size())) {
					set_io_layout_failure(LayoutHintFailureReason::HINT_NON_CONTIGUOUS_COVERAGE,
							chunk_idx,
							expected_count,
							static_cast<uint64_t>(chunk.indices.size()));
					layout_valid = false;
					break;
				}
				Vector<uint8_t> seen;
				// #794: deliberately left unchecked -- this site is NOT a trap. Unlike
				// the sibling in gaussian_streaming.cpp, the loop below bound-checks
				// `offset >= seen.size()` before both the read and the write, so a
				// failed resize (size 0) makes every offset fail that check and report
				// a layout failure rather than walking off the end.
				//
				// It does MISREPORT such a failure as HINT_NON_CONTIGUOUS_COVERAGE,
				// sending the reader hunting for corrupt hints in a file that is fine.
				// Fixing that needs a distinct reason code, and this translation unit
				// carries its own FILE-LOCAL copy of LayoutHintFailureReason (above)
				// holding a subset of core/streaming_layout_hint.h's values -- so the
				// honest fix is to de-duplicate those enums, not to add the value twice.
				// Tracked separately; out of scope for a crash-class sweep.
				seen.resize(chunk.indices.size());
				for (int i = 0; i < seen.size(); i++) {
					seen.write[i] = 0;
				}
				for (int i = 0; i < chunk.indices.size(); i++) {
					const uint32_t idx = chunk.indices[i];
					const uint32_t offset = idx - min_idx;
					if (offset >= static_cast<uint32_t>(seen.size()) || seen[offset] != 0) {
						set_io_layout_failure(LayoutHintFailureReason::HINT_NON_CONTIGUOUS_COVERAGE,
								chunk_idx,
								offset,
								static_cast<uint64_t>(seen.size()));
						layout_valid = false;
						break;
					}
					seen.write[offset] = 1;
				}
				if (!layout_valid) {
					break;
				}
				layout_ranges[chunk_idx].start = min_idx;
				layout_ranges[chunk_idx].end = max_idx;
				layout_ranges[chunk_idx].hint_index = chunk_idx;
				GaussianStreamingSystem::ChunkLayoutHint hint;
				hint.start_idx = min_idx;
				hint.count = chunk.indices.size();
				hint.bounds = chunk.bounds;
				hint.center = chunk.center;
				hint.radius = chunk.radius;
				layout_hints.write[chunk_idx] = hint;
			}
			if (layout_valid && layout_ranges.size() > 1) {
				ChunkLayoutRange *ranges = layout_ranges.ptr();
				std::sort(ranges, ranges + layout_ranges.size(), [](const ChunkLayoutRange &a, const ChunkLayoutRange &b) {
					if (a.start == b.start) {
						return a.end < b.end;
					}
					return a.start < b.start;
				});
				uint32_t prev_end = ranges[0].end;
				for (uint32_t i = 1; i < layout_ranges.size(); i++) {
					if (ranges[i].start <= prev_end) {
						set_io_layout_failure(LayoutHintFailureReason::HINT_OVERLAPPING_RANGES,
								ranges[i].hint_index,
								ranges[i].start,
								prev_end);
						layout_valid = false;
						break;
					}
					prev_end = MAX(prev_end, ranges[i].end);
				}
			}
			static_layout_cache_valid = layout_valid;
			if (layout_valid) {
				static_layout_cache_hints = layout_hints;
			} else {
				static_layout_cache_hints.clear();
			}
		}
	}

	if (static_layout_cache_miss) {
		if (primary_layout_cache_valid) {
			p_streaming_system->set_primary_chunk_layout(primary_layout_cache_hints, primary_layout_cache_source_indices);
		} else {
			if (primary_layout_failure_reason == LayoutHintFailureReason::NONE) {
				primary_layout_failure_reason = LayoutHintFailureReason::HINTS_EMPTY;
			}
			record_static_layout_fallback(LayoutHintValidationUsage::PRIMARY,
					primary_layout_failure_reason,
					"orchestrator.primary_static_layout",
					primary_layout_failure_hint_index,
					primary_layout_failure_detail_a,
					primary_layout_failure_detail_b);
			if (!primary_layout_warned_invalid) {
				const String detail = _layout_hint_failure_detail(
						primary_layout_failure_hint_index,
						primary_layout_failure_detail_a,
						primary_layout_failure_detail_b);
				WARN_PRINT(vformat("[Streaming] Static chunk layout indices are invalid for primary streaming; "
								   "falling back to contiguous runtime chunk partitioning "
								   "(usage=%s reason=%s category=%s%s%s).",
						_layout_hint_usage_code(LayoutHintValidationUsage::PRIMARY),
						_layout_hint_reason_code(primary_layout_failure_reason),
						_layout_hint_category_code(_layout_hint_reason_category(primary_layout_failure_reason)),
						detail.is_empty() ? "" : " ",
						detail));
				primary_layout_warned_invalid = true;
			}
			p_streaming_system->set_primary_chunk_layout(Vector<GaussianStreamingSystem::ChunkLayoutHint>(), Vector<uint32_t>());
		}
	}

	bool bound_asset_present = false;
	uint32_t deterministic_asset_id = UINT32_MAX;
	for (const InstanceAssetRegistration &entry : instance_pipeline_assets_cache) {
		if (entry.asset_id == 0 || entry.data.is_null()) {
			continue;
		}
		// The streaming registry's identity space is uint32. Map the full 64-bit
		// submission ObjectID through the orchestrator's bijective slot projection so
		// the registry key is collision-free (vs the old low-32 truncation). This is
		// the first pass over the asset cache this frame, so it ASSIGNS the slot the
		// register/version/layout-bind paths below (and the published-remap _peek)
		// then reuse. The collision-free 64-bit key is preserved in the published
		// remap above. static_layout_bound_asset_id is therefore also a projected
		// slot, matching the asset_id register_asset() will be called with — required
		// so GaussianStreamingSystem's io_chunk_layout_asset_id binding compares equal.
		const uint32_t streaming_asset_id = _project_streaming_asset_slot(entry.asset_id);
		if (deterministic_asset_id == UINT32_MAX || streaming_asset_id < deterministic_asset_id) {
			deterministic_asset_id = streaming_asset_id;
		}
		if (streaming_asset_id == static_layout_bound_asset_id) {
			bound_asset_present = true;
		}
	}
	if (!transient_empty_asset_sync && !bound_asset_present) {
		static_layout_bound_asset_id = deterministic_asset_id;
	}
	if (static_layout_bound_asset_id != prev_bound_asset_id) {
		static_layout_rebind_required = true;
	}

	if (static_chunks.is_empty()) {
		p_streaming_system->set_io_chunk_layout_hints(Vector<GaussianStreamingSystem::ChunkLayoutHint>());
	} else if (static_layout_cache_valid) {
		p_streaming_system->set_io_chunk_layout_hints(static_layout_cache_hints, static_layout_bound_asset_id);
	} else {
		if (static_layout_cache_miss) {
			if (io_layout_failure_reason == LayoutHintFailureReason::NONE) {
				io_layout_failure_reason = LayoutHintFailureReason::HINT_NON_CONTIGUOUS_COVERAGE;
			}
			record_static_layout_fallback(LayoutHintValidationUsage::IO,
					io_layout_failure_reason,
					"orchestrator.io_static_layout",
					io_layout_failure_hint_index,
					io_layout_failure_detail_a,
					io_layout_failure_detail_b);
		}
		if (!static_layout_warned_non_contiguous) {
			const String detail = _layout_hint_failure_detail(
					io_layout_failure_hint_index,
					io_layout_failure_detail_a,
					io_layout_failure_detail_b);
			const LayoutHintFailureReason emit_reason = io_layout_failure_reason == LayoutHintFailureReason::NONE
					? LayoutHintFailureReason::HINT_NON_CONTIGUOUS_COVERAGE
					: io_layout_failure_reason;
			WARN_PRINT(vformat("[Streaming] Static chunk layout is non-contiguous; falling back to contiguous runtime chunk partitioning "
							   "(usage=%s reason=%s category=%s%s%s).",
					_layout_hint_usage_code(LayoutHintValidationUsage::IO),
					_layout_hint_reason_code(emit_reason),
					_layout_hint_category_code(_layout_hint_reason_category(emit_reason)),
					detail.is_empty() ? "" : " ",
					detail));
			static_layout_warned_non_contiguous = true;
		}
		p_streaming_system->set_io_chunk_layout_hints(Vector<GaussianStreamingSystem::ChunkLayoutHint>());
	}

	instance_pipeline_assets_next.clear();
	if (transient_empty_asset_sync) {
		instance_pipeline_assets_next.reserve(instance_pipeline_assets.size());
		for (uint32_t asset_id : instance_pipeline_assets) {
			instance_pipeline_assets_next.insert(asset_id);
		}
	} else {
		instance_pipeline_assets_next.reserve(instance_pipeline_assets_cache.size());
		for (const InstanceAssetRegistration &entry : instance_pipeline_assets_cache) {
			if (entry.asset_id == 0 || entry.data.is_null()) {
				if (trace_enabled) {
					GaussianSplatting::debug_trace_record_event("instance_pipeline",
							vformat("SyncAssets SKIP asset_id=%s data=%s",
									String::num_uint64(entry.asset_id), entry.data.is_valid() ? "valid" : "null"),
							true);
				}
				continue;
			}
			// Map the full 64-bit submission ObjectID through the orchestrator's
			// bijective slot projection (collision-free, unlike the old low-32
			// truncation). The slot was already assigned by the deterministic_asset_id
			// pass above, so this _project is an idempotent get; every consumer below
			// (register_asset, is_asset_registered, version map, assets/_next sets,
			// static_layout_bound_asset_id compare) keys on the SAME projected slot.
			// The published remap keeps the 64-bit key.
			const uint32_t asset_id = _project_streaming_asset_slot(entry.asset_id);
			instance_pipeline_assets_next.insert(asset_id);
			uint32_t *version_ptr = instance_pipeline_asset_versions.getptr(asset_id);
			const bool version_changed = !version_ptr || *version_ptr != entry.edited_version;
			const bool layout_rebind_for_asset = static_layout_rebind_required &&
					(asset_id == static_layout_bound_asset_id || asset_id == prev_bound_asset_id);
			const bool needs_register = !instance_pipeline_assets.has(asset_id) ||
					!p_streaming_system->is_asset_registered(asset_id) ||
					version_changed ||
					layout_rebind_for_asset;
			if (trace_enabled) {
				GaussianSplatting::debug_trace_record_event("instance_pipeline",
						vformat("SyncAssets asset_id=%d count=%d needs_register=%s version_changed=%s layout_rebind=%s",
									asset_id, entry.data.is_valid() ? entry.data->get_count() : 0,
									needs_register ? "YES" : "no",
									version_changed ? "YES" : "no",
									layout_rebind_for_asset ? "YES" : "no"),
						false);
			}
			if (needs_register) {
				p_streaming_system->register_asset(asset_id, entry.data);
				if (trace_enabled) {
					GaussianSplatting::debug_trace_record_event("instance_pipeline",
							vformat("SyncAssets REGISTERED asset_id=%d", asset_id),
							false);
				}
				instance_pipeline_asset_versions.insert(asset_id, entry.edited_version);
			}
		}
	}

	if (!transient_empty_asset_sync && !instance_pipeline_assets.is_empty()) {
		instance_pipeline_assets_to_remove.clear();
		instance_pipeline_assets_to_remove.reserve(instance_pipeline_assets.size());
		for (uint32_t asset_id : instance_pipeline_assets) {
			if (!instance_pipeline_assets_next.has(asset_id)) {
				instance_pipeline_assets_to_remove.push_back(asset_id);
			}
		}
		for (uint32_t asset_id : instance_pipeline_assets_to_remove) {
			// asset_id here is already a projected slot (it came from
			// instance_pipeline_assets). Unregister it from the streaming registry,
			// then recycle the slot so its ObjectID->slot mapping is dropped and the
			// slot can be reused for a future asset.
			p_streaming_system->unregister_asset(asset_id);
			instance_pipeline_asset_versions.erase(asset_id);
			_release_streaming_asset_slot(asset_id);
		}
	}

	instance_pipeline_assets.clear();
	instance_pipeline_assets.reserve(instance_pipeline_assets_next.size());
	for (uint32_t asset_id : instance_pipeline_assets_next) {
		instance_pipeline_assets.insert(asset_id);
	}
}

bool RenderStreamingOrchestrator::render_streaming_frame(RenderDataRD *p_render_data, const Transform3D &p_camera_to_world_transform,
		const Transform3D &p_world_to_camera_transform, const Projection &p_projection, const Projection &p_render_projection,
		RenderSceneBuffersRD *p_render_buffers, const GaussianSplatRenderer::FrameBackendPlan &p_backend_plan) {
	const bool trace_enabled = GaussianSplatting::debug_trace_is_enabled();
	// DEBUG: Track if this function runs every frame
	static int streaming_frame_counter = 0;
	if (trace_enabled && ++streaming_frame_counter % 60 == 1) {
		GaussianSplatting::debug_trace_record_event("render_streaming",
				vformat("frame=%d", streaming_frame_counter),
				false);
	}

	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	StreamingState &streaming_state = state_mut.get_streaming_state_mut();
	GaussianSplatRenderer::PerformanceState &performance_state = state_mut.get_performance_state_mut();
	GaussianSplatRenderer::ResourceState &resource_state = state_mut.get_resource_state_mut();
	auto publish_not_ready_route = [&](StreamingReadinessState p_state) {
		const String route_uid = _streaming_not_ready_route_uid(p_state);
		state_mut.get_debug_state_mut().route_uid = route_uid;
		const String reason_code = String("streaming_not_ready_") +
				String(_streaming_readiness_state_token(p_state)).to_lower();
		renderer->publish_route_skip_stage_metrics(route_uid, GaussianSplatRenderer::InstanceBackendPolicy::STREAMING,
				reason_code, "Cull skipped: streaming path not ready",
				GaussianSplatRenderer::RenderFallbackReason::STREAMING_DATA_UNAVAILABLE);
	};
	if (!streaming_state.current_streaming_system.is_valid()) {
		const StreamingReadinessState readiness_state = StreamingReadinessState::MISSING_STREAMING_SYSTEM;
		publish_not_ready_route(readiness_state);
		Dictionary streaming_metrics = performance_state.resolve_streaming_state();
		_apply_streaming_render_readiness_diagnostics(streaming_metrics, readiness_state,
				"current_streaming_system invalid");
		performance_state.set_streaming_state(streaming_metrics);
		return false;
	}
	const uint32_t desired_runtime_splats = p_backend_plan.runtime_policy.runtime_budget_splats;
	if (desired_runtime_splats > 0 && streaming_state.memory_stream.is_valid()) {
		const uint32_t current_memory_capacity = streaming_state.memory_stream->get_max_gaussians();
		// Only compare against the memory stream capacity.  The streaming
		// system's persistent buffer (get_buffer_capacity_splats()) is
		// intentionally smaller than the total budget — the whole point of
		// streaming is to page chunks in and out of a smaller resident
		// window.  Comparing against that capacity caused an infinite
		// rebuild loop for large datasets.
		if (desired_runtime_splats > current_memory_capacity) {
			RenderingDevice *rd = state_view.get_rendering_device();
			if (!rd) {
				const StreamingReadinessState readiness_state = StreamingReadinessState::RUNTIME_BOOTSTRAP_PENDING;
				publish_not_ready_route(readiness_state);
				Dictionary streaming_metrics = performance_state.resolve_streaming_state();
				_apply_streaming_render_readiness_diagnostics(streaming_metrics, readiness_state,
						"rendering_device unavailable for streaming capacity rebuild");
				performance_state.set_streaming_state(streaming_metrics);
				return false;
			}

			const bool async_upload_enabled = streaming_state.memory_stream->get_async_upload();
			streaming_state.current_streaming_system.unref();
			streaming_state.memory_stream->shutdown();
			const Error resize_err = streaming_state.memory_stream->initialize(rd, desired_runtime_splats, 64);
			if (resize_err != OK) {
				const StreamingReadinessState readiness_state = StreamingReadinessState::RUNTIME_BOOTSTRAP_PENDING;
				publish_not_ready_route(readiness_state);
				Dictionary streaming_metrics = performance_state.resolve_streaming_state();
				_apply_streaming_render_readiness_diagnostics(streaming_metrics, readiness_state,
						vformat("streaming capacity rebuild failed: %d", resize_err));
				performance_state.set_streaming_state(streaming_metrics);
				return false;
			}
			streaming_state.memory_stream->set_async_upload(async_upload_enabled);
			streaming_state.current_stream_gpu_buffer = RID();
			streaming_state.streaming_gpu_splat_count = 0;
			streaming_state.streaming_gpu_total_capacity = 0;
			streaming_state.streamed_indices_generation = 0;
			streaming_state.streamed_indices_are_local = false;
			streaming_state.cached_streamed_indices_valid = false;
			streaming_state.cached_streamed_gaussians.clear();
			streaming_state.cached_streamed_indices.clear();
			streaming_state.cached_streamed_source_indices.clear();
			streaming_state.cached_streamed_sh_limits.clear();
			streaming_state.cached_streamed_index_lookup.clear();
			(renderer->*runtime_ports.clear_instance_pipeline_buffers)();
			if (!ensure_instance_streaming_system(p_backend_plan)) {
				const StreamingReadinessState readiness_state = StreamingReadinessState::RUNTIME_BOOTSTRAP_PENDING;
				publish_not_ready_route(readiness_state);
				Dictionary streaming_metrics = performance_state.resolve_streaming_state();
				_apply_streaming_render_readiness_diagnostics(streaming_metrics, readiness_state,
						"streaming system rebuild after capacity resize failed");
				performance_state.set_streaming_state(streaming_metrics);
				return false;
			}
		}
	}
	auto log_streaming_reset = [&](const char *p_reason) {
		const uint64_t system_id = streaming_state.current_streaming_system.is_valid()
				? uint64_t(reinterpret_cast<uintptr_t>(streaming_state.current_streaming_system.ptr()))
				: 0u;
		ERR_PRINT(vformat("[GaussianSplatRenderer] Streaming system reset (%s), previous_system=%s",
				p_reason ? String(p_reason) : String("unknown"),
				String::num_uint64(system_id)));
	};

	String instance_invariant_route = "instance_pipeline/invariant/not_checked";
	String instance_invariant_class = "none";
	String instance_invariant_reason = "none";
	bool instance_invariant_failed = false;
	uint32_t owner_mismatch_detected_count = 0;
	uint32_t owner_mismatch_forced_invalidation_count = 0;
	auto set_instance_invariant_status = [&](const InvariantViolation &p_violation) {
		instance_invariant_failed = p_violation.has_violation();
		if (!instance_invariant_failed) {
			instance_invariant_route = "instance_pipeline/invariant/ok";
			instance_invariant_class = "none";
			instance_invariant_reason = "none";
			return;
		}
		instance_invariant_route = GaussianSplatting::InstancePipelineContract::get_violation_route(p_violation.reason);
		instance_invariant_class = GaussianSplatting::InstancePipelineContract::get_violation_class_name(p_violation.violation_class);
		instance_invariant_reason = GaussianSplatting::InstancePipelineContract::get_violation_reason_name(p_violation.reason);
	};

	auto finalize_streaming_frame = [&](StreamingReadinessState p_readiness_state = StreamingReadinessState::READY,
			const String &p_readiness_detail = String()) {
		// Copies only: the overlay runs when something reads the metrics, which can be after this frame and on
		// another thread. Nothing on the frame path builds the Dictionary.
		const StaticLayoutFallbackSnapshot layout_fallback{ static_layout_fallback_total, static_layout_fallback_io_total,
				static_layout_fallback_primary_total, static_layout_fallback_reason_counts,
				static_layout_fallback_category_counts, static_layout_fallback_last_usage, static_layout_fallback_last_reason,
				static_layout_fallback_last_reason_category, static_layout_fallback_last_context,
				static_layout_fallback_last_detail };
		streaming_state.current_streaming_system->end_frame_with_overlay(
				[layout_fallback, p_readiness_state, readiness_detail = p_readiness_detail,
						invariant_route = instance_invariant_route, invariant_class = instance_invariant_class,
						invariant_reason = instance_invariant_reason, invariant_failed = instance_invariant_failed,
						mismatch_detected = owner_mismatch_detected_count,
						mismatch_forced = owner_mismatch_forced_invalidation_count](Dictionary &r_streaming_metrics) {
					layout_fallback.apply(r_streaming_metrics);
					_apply_streaming_render_readiness_diagnostics(r_streaming_metrics, p_readiness_state, readiness_detail);
					r_streaming_metrics["instance_pipeline_invariant_route"] = invariant_route;
					r_streaming_metrics["instance_pipeline_invariant_class"] = invariant_class;
					r_streaming_metrics["instance_pipeline_invariant_reason"] = invariant_reason;
					r_streaming_metrics["instance_pipeline_invariant_failed"] = invariant_failed;
					r_streaming_metrics["instance_pipeline_owner_mismatch_detected"] = static_cast<int64_t>(mismatch_detected);
					r_streaming_metrics["instance_pipeline_owner_mismatch_forced_invalidation"] =
							static_cast<int64_t>(mismatch_forced);
				});
		performance_state.streaming_state_frame = streaming_state.current_streaming_system->get_analytics_frame();
	};

	streaming_state.current_streaming_system->begin_frame();

	Projection cull_projection = (renderer->*runtime_ports.build_cull_projection)(p_render_data, p_projection);
	(renderer->*runtime_ports.validate_cull_projection_contract)(p_render_data, p_projection, cull_projection,
			"render_streaming_orchestrator::render_streaming_frame");

	// Update streaming based on camera transform and projection.
	Transform3D streaming_camera_transform = p_camera_to_world_transform;

	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	GaussianStreamingSystem *streaming_system = streaming_state.current_streaming_system.ptr();
	if (!streaming_system) {
		const StreamingReadinessState readiness_state = StreamingReadinessState::MISSING_STREAMING_SYSTEM;
		finalize_streaming_frame(readiness_state, "current_streaming_system.ptr() returned null");
		publish_not_ready_route(readiness_state);
		log_streaming_reset("null_system_ptr");
		streaming_state.current_streaming_system.unref();
		(renderer->*runtime_ports.clear_instance_pipeline_buffers)();
		return false;
	}
	String bootstrap_error;
	if (!streaming_system->is_runtime_ready(&bootstrap_error)) {
		const StreamingReadinessState readiness_state = StreamingReadinessState::RUNTIME_BOOTSTRAP_PENDING;
		ERR_PRINT(vformat("[GaussianSplatRenderer] Streaming runtime invalid; resetting system (%s).", bootstrap_error));
		finalize_streaming_frame(readiness_state, bootstrap_error);
		publish_not_ready_route(readiness_state);
		log_streaming_reset("runtime_not_ready");
		streaming_state.current_streaming_system.unref();
		(renderer->*runtime_ports.clear_instance_pipeline_buffers)();
		return false;
	}
	instance_pipeline_instance_cache.clear();
	instance_pipeline_submission_asset_ids_cache.clear();
	if (director && streaming_system) {
		sync_instance_pipeline_assets(streaming_system);
		const VisibleLODSelection &selection = produce_visible_lod_selection(
				director,
				streaming_system,
				p_camera_to_world_transform.origin);
		instance_pipeline_instance_cache = selection.get_instances();
		instance_pipeline_submission_asset_ids_cache = selection.get_submission_asset_ids();
		consume_visible_lod_selection_for_residency(selection, streaming_system, trace_enabled);
	}
	const uint32_t registered_assets_with_data = streaming_system->get_registered_asset_count_with_data();
	if (!instance_pipeline_instance_cache.is_empty() &&
			registered_assets_with_data == 0) {
		const StreamingReadinessState readiness_state = StreamingReadinessState::REGISTRATION_PENDING;
		ERR_PRINT("[GaussianSplatRenderer] Streaming bootstrap produced instances but no registered streaming assets with data; resetting streaming system.");
		finalize_streaming_frame(readiness_state,
				vformat("instances=%d registered_assets_with_data=%d",
						instance_pipeline_instance_cache.size(),
						registered_assets_with_data));
		publish_not_ready_route(readiness_state);
		log_streaming_reset("instances_without_registered_assets");
		streaming_state.current_streaming_system.unref();
		(renderer->*runtime_ports.clear_instance_pipeline_buffers)();
		return false;
	}

	streaming_state.current_streaming_system->set_chunk_radius_multiplier(
			(renderer->*runtime_ports.get_cull_radius_multiplier)() *
			(renderer->*runtime_ports.get_cull_frustum_plane_slack)());
	// #1087: demand only what can be drawn (lod_max_distance / lod_bias; 0 = unbounded).
	// Apply a pending settings reload first, then refresh the culler from it, so the
	// pushed limit is the one this frame's draw pass uses.
	streaming_state.current_streaming_system->reload_config_if_dirty();
	streaming_state.current_streaming_system->set_load_distance_limit(renderer->refresh_streaming_load_distance_limit());

	streaming_state.current_streaming_system->update_streaming_for_admission(streaming_camera_transform, cull_projection);
	renderer->report_chunk_route_to_device_vram_ledger(streaming_state.current_streaming_system->get_vram_usage());

	uint64_t instance_generation = 0;
	uint64_t instance_asset_generation = 0;
	if (GaussianSplatSceneDirector *generation_director = GaussianSplatSceneDirector::get_singleton()) {
		instance_generation = _mix_content_generation(
				generation_director->get_instance_generation_for_renderer(renderer),
				generation_director->get_sphere_effector_generation_for_renderer(renderer));
		// The canonical instance pipeline draws `visible && !frustum_culled`: its contract follows frustum flips too.
		instance_asset_generation = generation_director->get_instance_canonical_asset_generation_for_renderer(renderer);
	}
	uint64_t atlas_generation = 0;
	if (streaming_state.current_streaming_system.is_valid()) {
		atlas_generation = streaming_state.current_streaming_system->get_atlas_generation();
	}
	uint64_t base_content_generation = _mix_content_generation(instance_generation, atlas_generation);
	uint64_t contract_generation = _mix_content_generation(instance_asset_generation, atlas_generation);
	uint64_t upload_generation = base_content_generation;
	const uint64_t previous_contract_generation = resource_state.instance_pipeline_contract_generation;
	const uint64_t previous_contract_fingerprint = resource_state.instance_pipeline_contract_fingerprint;
	const uint64_t previous_upload_generation = resource_state.instance_pipeline_upload_generation;
	const uint64_t previous_upload_fingerprint = resource_state.instance_pipeline_upload_fingerprint;
	// Flipped true by the grading-upload failure branches below so the
	// end-of-frame persistence site knows to skip updating
	// `instance_pipeline_upload_{generation,fingerprint}` — leaving both at 0
	// forces `upload_changed` on next frame and re-enters the upload path.
	// Using a dedicated flag instead of inspecting zeroed state on
	// resource_state (which is also the normal initial / route-reset state)
	// so a successful first-frame upload still persists its fingerprint.
	bool upload_retry_pending = false;
	resource_state.instance_pipeline_content_generation = base_content_generation;
	bool instance_buffers_atlas_ready = false;
	bool instance_buffers_cull_ready = false;
	bool instance_buffers_sort_ready = false;
	bool instance_buffers_raster_ready = false;
	bool instance_buffers_atlas_required = false;
	uint32_t instance_pipeline_instance_count = 0;
	uint32_t instance_pipeline_dispatch_chunk_count = 0;
	uint32_t instance_pipeline_max_visible_chunks = 0;
	uint32_t instance_pipeline_max_visible_splats = 0;
	uint32_t instance_pipeline_max_chunk_splats = 0;
	uint32_t instance_pipeline_working_set_chunks = 0;
	StreamingReadinessState stream_readiness_state = StreamingReadinessState::MISSING_STREAMING_SYSTEM;

	if (streaming_system) {
		InstancePipelineBuffers buffers = renderer->instance_pipeline_buffers;
		// The chunk route never draws an HLOD draw list. Since PR-11a-1 the contract an HLOD bundle leaves bound between
		// frames is its idle RELATIVE bundle (path (c), the non-relative canonical copy, is gone), so its HLOD-only fields
		// must not carry over into this route's contract: the sort would bind the bundle's draw list and page table,
		// which a released bundle has freed.
		buffers.hlod_relative = false;
		buffers.hlod_draw_entry_buffer = RID();
		buffers.hlod_page_table_buffer = RID();
		buffers.hlod_page_owner_buffer = RID();
		buffers.hlod_source_generation = 0;
		buffers.hlod_content_generation = 0;
		buffers.hlod_origin_revision = 0;
		buffers.hlod_draw_count = 0;
		if (resource_state.instance_buffer.is_valid()) {
			buffers.instance_buffer = resource_state.instance_buffer;
		}
		const GlobalAtlasState &atlas_state = streaming_system->get_global_atlas_state();
		const bool quantization_required = streaming_system->is_per_chunk_quantization_enabled();

		buffers.atlas_gaussian_buffer = atlas_state.atlas_gaussian_buffer;
		buffers.atlas_gaussian_count = atlas_state.atlas_gaussian_count;
		if (trace_enabled) {
			GaussianSplatting::debug_trace_record_event("instance_pipeline",
					vformat("AtlasState gaussian_count=%d buffer_valid=%s",
								atlas_state.atlas_gaussian_count,
								atlas_state.atlas_gaussian_buffer.is_valid() ? "YES" : "no"),
					false);
		}
			buffers.asset_meta_buffer = atlas_state.asset_meta_buffer;
			buffers.chunk_meta_buffer = atlas_state.chunk_meta_buffer;
			buffers.asset_chunk_index_buffer = atlas_state.asset_chunk_index_buffer;
			static int instance_buffer_diag_counter = 0;
			if (trace_enabled && ++instance_buffer_diag_counter <= 20) {
				GS_LOG_STREAMING_DEBUG(vformat("[Streaming] instance buffer handoff: chunk_meta_rid=%d asset_meta_rid=%d chunk_index_rid=%d atlas_gen=%d",
						buffers.chunk_meta_buffer.get_id(),
						buffers.asset_meta_buffer.get_id(),
						buffers.asset_chunk_index_buffer.get_id(),
						int64_t(atlas_state.atlas_generation)));
			}
			buffers.quantization_required = quantization_required;
			buffers.quantization_buffer = quantization_required ? atlas_state.quantization_buffer : RID();

		buffers.world_submission_active = renderer->world_submission_contract_active;
		buffers.instance_count = instance_pipeline_instance_cache.size();
		const uint32_t instance_count = buffers.instance_count;
		instance_pipeline_instance_count = instance_count;
		buffers.dispatch_chunk_count = streaming_system->get_max_chunk_count_per_asset();
		instance_pipeline_dispatch_chunk_count = buffers.dispatch_chunk_count;
		buffers.max_chunk_splats = streaming_system->get_max_chunk_splats();
		instance_pipeline_max_chunk_splats = buffers.max_chunk_splats;

		// Size cull/sort buffers from the actual runtime working-set capacity,
		// not the atlas upper bound.  effective_max_chunks is the VRAM
		// regulator's chunk cap — the real ceiling on how many chunks can be
		// resident simultaneously.  Using it instead of dispatch_chunk_count
		// (structural per-asset maximum) avoids massively over-allocated
		// buffers and unnecessary sorter rebuilds for large datasets with
		// limited VRAM budgets.
		const uint32_t effective_max = streaming_system->get_effective_max_chunks();
		const uint32_t working_set_chunks_per_instance = (effective_max > 0)
				? MIN(effective_max, buffers.dispatch_chunk_count)
				: buffers.dispatch_chunk_count;

		uint64_t max_visible_splats_u64 = desired_runtime_splats > 0
				? uint64_t(desired_runtime_splats)
				: uint64_t(working_set_chunks_per_instance) * uint64_t(buffers.max_chunk_splats);

		// Multi-instance: scale by instance count using working-set budget.
		if (instance_count > 1 && working_set_chunks_per_instance > 0 && buffers.max_chunk_splats > 0) {
			const uint64_t needed = uint64_t(instance_count)
					* uint64_t(working_set_chunks_per_instance)
					* uint64_t(buffers.max_chunk_splats);
			max_visible_splats_u64 = MAX(max_visible_splats_u64, needed);
		}
		const uint64_t sort_cap = g_gpu_sorting_config.max_sort_elements > 0
				? uint64_t(g_gpu_sorting_config.max_sort_elements)
				: uint64_t(UINT32_MAX);
		max_visible_splats_u64 = MIN(max_visible_splats_u64, sort_cap);
		uint32_t max_visible_splats = max_visible_splats_u64 > UINT32_MAX
				? UINT32_MAX
				: uint32_t(max_visible_splats_u64);
		buffers.max_visible_splats = max_visible_splats;

		uint64_t max_visible_chunks_u64 = uint64_t(instance_count) * uint64_t(working_set_chunks_per_instance);
		uint32_t max_visible_chunks = max_visible_chunks_u64 > UINT32_MAX ? UINT32_MAX : uint32_t(max_visible_chunks_u64);
		if (max_visible_chunks > 0 && max_visible_splats > 0) {
			max_visible_chunks = MIN(max_visible_chunks, max_visible_splats);
		}
		buffers.max_visible_chunks = max_visible_chunks;
		instance_pipeline_max_visible_chunks = buffers.max_visible_chunks;
		instance_pipeline_working_set_chunks = working_set_chunks_per_instance;

		ResourceState &resource_state_mut = resource_state;
		RenderingDevice *rd = state_view.get_rendering_device();
		if (rd) {
			const auto remediate_instance_pipeline_buffer = [&](RID &r_buffer, uint32_t *r_capacity, const char *p_label) {
				const OwnerMismatchRemediationResult remediation =
						_remediate_instance_pipeline_buffer_owner_mismatch(
								renderer, rd, r_buffer, r_capacity, p_label);
				if (remediation.mismatch_detected) {
					owner_mismatch_detected_count++;
				}
				if (remediation.forced_invalidation) {
					owner_mismatch_forced_invalidation_count++;
				}
			};

			remediate_instance_pipeline_buffer(resource_state_mut.instance_visible_chunk_buffer,
					&resource_state_mut.instance_visible_chunk_capacity,
					"instance_visible_chunk_buffer");
			remediate_instance_pipeline_buffer(resource_state_mut.instance_splat_ref_buffer,
					&resource_state_mut.instance_splat_ref_capacity,
					"instance_splat_ref_buffer");
			remediate_instance_pipeline_buffer(resource_state_mut.instance_counter_buffer, nullptr, "instance_counter_buffer");
			remediate_instance_pipeline_buffer(resource_state_mut.instance_chunk_dispatch_buffer, nullptr, "instance_chunk_dispatch_buffer");
			remediate_instance_pipeline_buffer(resource_state_mut.instance_indirect_count_buffer, nullptr, "instance_indirect_count_buffer");
			remediate_instance_pipeline_buffer(resource_state_mut.instance_count_buffer, nullptr, "instance_count_buffer");
		}
		if (rd && buffers.max_visible_chunks > 0) {
			if (!resource_state_mut.instance_visible_chunk_buffer.is_valid() ||
					resource_state_mut.instance_visible_chunk_capacity < buffers.max_visible_chunks) {
				renderer->free_owned_resource(rd, resource_state_mut.instance_visible_chunk_buffer);
				const uint32_t new_capacity = buffers.max_visible_chunks;
				const uint32_t buffer_size = new_capacity * sizeof(VisibleChunkRefGPU);
				resource_state_mut.instance_visible_chunk_buffer = rd->storage_buffer_create(buffer_size);
				if (resource_state_mut.instance_visible_chunk_buffer.is_valid()) {
					rd->set_resource_name(resource_state_mut.instance_visible_chunk_buffer, "GS_InstanceVisibleChunks");
					renderer->track_resource_owner(resource_state_mut.instance_visible_chunk_buffer, rd);
					resource_state_mut.instance_visible_chunk_capacity = new_capacity;
				} else {
					resource_state_mut.instance_visible_chunk_capacity = 0;
				}
			}
			buffers.visible_chunk_buffer = resource_state_mut.instance_visible_chunk_buffer;
		}

		if (rd && buffers.max_visible_splats > 0) {
			if (!resource_state_mut.instance_splat_ref_buffer.is_valid() ||
					resource_state_mut.instance_splat_ref_capacity < buffers.max_visible_splats) {
				renderer->free_owned_resource(rd, resource_state_mut.instance_splat_ref_buffer);
				const uint32_t new_capacity = buffers.max_visible_splats;
				const uint32_t buffer_size = new_capacity * sizeof(SplatRefGPU);
				resource_state_mut.instance_splat_ref_buffer = rd->storage_buffer_create(buffer_size);
				if (resource_state_mut.instance_splat_ref_buffer.is_valid()) {
					rd->set_resource_name(resource_state_mut.instance_splat_ref_buffer, "GS_InstanceSplatRefs");
					renderer->track_resource_owner(resource_state_mut.instance_splat_ref_buffer, rd);
					resource_state_mut.instance_splat_ref_capacity = new_capacity;
				} else {
					resource_state_mut.instance_splat_ref_capacity = 0;
				}
			}
			buffers.splat_ref_buffer = resource_state_mut.instance_splat_ref_buffer;
		}

		if (rd) {
			if (!resource_state_mut.instance_counter_buffer.is_valid()) {
				// 3 uints: [0]=visible_chunk_count, [1]=overflowed_chunks (both re-aliased by the
				// Stage-B depth/clamp shaders), [2]=frustum_culled_chunks (M0 telemetry; written only
				// by frustum_cull.glsl, never cleared by the Stage-B reuse, read back post-cull).
				resource_state_mut.instance_counter_buffer = rd->storage_buffer_create(sizeof(uint32_t) * 3);
				if (resource_state_mut.instance_counter_buffer.is_valid()) {
					rd->set_resource_name(resource_state_mut.instance_counter_buffer, "GS_InstanceCounters");
					renderer->track_resource_owner(resource_state_mut.instance_counter_buffer, rd);
				}
			}
			buffers.counter_buffer = resource_state_mut.instance_counter_buffer;
		}

		if (rd) {
			if (!resource_state_mut.instance_chunk_dispatch_buffer.is_valid()) {
				resource_state_mut.instance_chunk_dispatch_buffer = rd->storage_buffer_create(
						sizeof(uint32_t) * 3, Vector<uint8_t>(), RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
				if (resource_state_mut.instance_chunk_dispatch_buffer.is_valid()) {
					rd->set_resource_name(resource_state_mut.instance_chunk_dispatch_buffer, "GS_InstanceChunkDispatch");
					renderer->track_resource_owner(resource_state_mut.instance_chunk_dispatch_buffer, rd);
				}
			}
			buffers.chunk_dispatch_buffer = resource_state_mut.instance_chunk_dispatch_buffer;
		}

		if (rd) {
			if (!resource_state_mut.instance_indirect_count_buffer.is_valid()) {
				resource_state_mut.instance_indirect_count_buffer =
						rd->storage_buffer_create(sizeof(GaussianSplatting::IndirectDispatchLayout),
								Vector<uint8_t>(), RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
				if (resource_state_mut.instance_indirect_count_buffer.is_valid()) {
					rd->set_resource_name(resource_state_mut.instance_indirect_count_buffer, "GS_InstanceIndirectCount");
					renderer->track_resource_owner(resource_state_mut.instance_indirect_count_buffer, rd);
				}
			}
			buffers.indirect_count_buffer = resource_state_mut.instance_indirect_count_buffer;
		}
		if (rd) {
			if (!resource_state_mut.instance_count_buffer.is_valid()) {
				// Zero-init: the instance-count clamp accumulates a STICKY overflow_flag
				// (C4b/G4, Channel B), so the buffer must start clean and never accumulate
				// onto uninitialized memory.
				Vector<uint8_t> instance_count_init;
				instance_count_init.resize(sizeof(GaussianSplatting::IndirectDispatchLayout));
				instance_count_init.fill(0);
				resource_state_mut.instance_count_buffer =
						rd->storage_buffer_create(instance_count_init.size(), instance_count_init);
				if (resource_state_mut.instance_count_buffer.is_valid()) {
					rd->set_resource_name(resource_state_mut.instance_count_buffer, "GS_InstanceCount");
					renderer->track_resource_owner(resource_state_mut.instance_count_buffer, rd);
				}
			}
			buffers.instance_count_buffer = resource_state_mut.instance_count_buffer;
		}

		// Propagate the persistent per-renderer instance_grading_buffer RID
		// into the local `buffers` snapshot before it is handed to
		// publish_instance_pipeline_contract(). Every other persistent SSBO
		// above (splat_ref, counter, chunk_dispatch, indirect_count,
		// instance_count) is forwarded the same way; grading was the only
		// one whose RID lived only on `instance_pipeline_buffers` via
		// update_instance_grading_buffer() (gaussian_splat_renderer.cpp:2720),
		// which runs inside the `upload_changed` branch. When a contract
		// republish landed with `upload_changed == false` — or when
		// clear_instance_pipeline_buffers() had zeroed the pipeline buffers
		// between a prior world teardown and the next world bind — the
		// grading RID never made it back into instance_pipeline_buffers,
		// tripping first_raster_violation()'s
		// RASTER_INSTANCE_GRADING_BUFFER_MISSING check on the next readiness
		// evaluation even though atlas/cull/sort were valid.
		buffers.instance_grading_buffer = resource_state_mut.instance_grading_buffer;

		GPUSortingPipeline *sorting_pipeline = state_view.get_subsystem_state_view().sorting_pipeline.ptr();
		if (sorting_pipeline) {
			// Instance pipeline may need more sort capacity than the per-instance
			// max_splats budget used to initialize the sorter. Rebuild the sorter
			// with the actual required capacity if it is insufficient.
			const uint32_t required_capacity = buffers.max_visible_splats;
			const uint32_t current_capacity = sorting_pipeline->get_max_elements();
			if (required_capacity > current_capacity && required_capacity > 0) {
				sorting_pipeline->rebuild_sorter(required_capacity);
			}
			sorting_pipeline->ensure_buffers(buffers.max_visible_splats);
			SortBufferHandles handles = sorting_pipeline->get_buffer_handles();
			if (handles.valid) {
				buffers.sort_key_buffer = handles.keys_buffer;
				buffers.sort_value_buffer = handles.indices_buffer;
				// Clamp max_visible_splats to sort buffer capacity to prevent
				// GPU OOB writes in depth_compute and OOB reads in rasterizer.
				if (handles.capacity > 0 && buffers.max_visible_splats > handles.capacity) {
					WARN_PRINT_ONCE(vformat("[GaussianSplat] Sort buffer capacity (%d) < required (%d); clamping max_visible_splats.", handles.capacity, buffers.max_visible_splats));
					buffers.max_visible_splats = handles.capacity;
				}
				if (buffers.max_visible_chunks > 0 && buffers.max_visible_splats > 0 &&
						buffers.max_visible_chunks > buffers.max_visible_splats) {
					buffers.max_visible_chunks = buffers.max_visible_splats;
				}
			}
		}
		// Admission runs only after the original allocation/clamp, against the
		// same effective capacity depth emission uses (including its fallback).
		// Before the first sort, the fallback cache is unknown (0), so admission
		// uses buffers.max_visible_splats; GPU clamp/overflow remain the backstop.
		const uint32_t sorter_capacity = sorting_pipeline ? sorting_pipeline->get_instance_sorter_capacity() : 0;
		const uint32_t admission_cap = sorter_capacity > 0 ? MIN(buffers.max_visible_splats, sorter_capacity) : buffers.max_visible_splats;
		if (apply_chunk_drawn_cap(streaming_system, admission_cap, streaming_camera_transform, cull_projection) ||
				atlas_generation != streaming_system->get_atlas_generation()) {
			if (streaming_system->is_drawn_splat_admission_engaged()) { buffers.max_visible_splats = admission_cap; }
			atlas_generation = streaming_system->get_atlas_generation();
			base_content_generation = _mix_content_generation(instance_generation, atlas_generation);
			contract_generation = _mix_content_generation(instance_asset_generation, atlas_generation);
			upload_generation = base_content_generation;
			resource_state_mut.instance_pipeline_content_generation = base_content_generation;
			const GlobalAtlasState &admitted_atlas = streaming_system->get_global_atlas_state();
			buffers.asset_meta_buffer = admitted_atlas.asset_meta_buffer;
			buffers.chunk_meta_buffer = admitted_atlas.chunk_meta_buffer;
			buffers.asset_chunk_index_buffer = admitted_atlas.asset_chunk_index_buffer;
		}
		instance_pipeline_max_visible_splats = buffers.max_visible_splats;
		instance_pipeline_max_visible_chunks = buffers.max_visible_chunks;

		const bool atlas_buffers_required = !instance_pipeline_assets_cache.is_empty();
		instance_buffers_atlas_required = atlas_buffers_required;
		const PublishedInstanceAssetRemap published_remap = _build_streaming_instance_asset_remap(
				streaming_system, instance_pipeline_assets_cache, instance_pipeline_instance_cache,
				instance_pipeline_submission_asset_ids_cache, base_content_generation);
		const bool atlas_ready_preupload = GaussianSplatting::InstancePipelineContract::has_atlas_buffers(buffers);
		uint64_t contract_fingerprint = _compute_instance_pipeline_resource_fingerprint(resource_state_mut, buffers);
		const bool contract_changed = previous_contract_generation != contract_generation ||
				previous_contract_fingerprint != contract_fingerprint ||
				!renderer->instance_pipeline_buffers_valid ||
				renderer->get_instance_backend_policy() != InstanceBackendPolicy::STREAMING;
		uint64_t upload_fingerprint = _compute_instance_pipeline_upload_fingerprint(resource_state_mut, buffers, published_remap);
		const bool upload_changed = previous_upload_generation != upload_generation ||
				previous_upload_fingerprint != upload_fingerprint ||
				!resource_state_mut.instance_buffer.is_valid();
		if (atlas_ready_preupload) {
			if (trace_enabled && contract_changed) {
				GaussianSplatting::debug_trace_record_event("instance_pipeline",
						"InstanceBufferCheck atlas ready - publish_instance_pipeline_contract",
						false);
			}
			if (contract_changed) {
				renderer->publish_instance_pipeline_contract(
						buffers,
						published_remap,
						InstanceBackendPolicy::STREAMING,
						contract_generation,
						"atlas_emulation");
			}
			if (upload_changed) {
				if (!(renderer->*runtime_ports.update_instance_buffer)(instance_pipeline_instance_cache, published_remap,
							&instance_pipeline_submission_asset_ids_cache)) {
					buffers = renderer->get_instance_pipeline_buffers();
					renderer->clear_instance_pipeline_buffers();
				} else {
					// Per-instance color grading SSBO runs parallel to instance_buffer and must
					// be refreshed on the same cadence. The buffer capacity is sized by the
					// renderer, so this tolerates the empty-director (shim) case too.
					LocalVector<InstanceGradingGPU> gradings;
					if (director) {
						director->build_instance_grading_buffer_for_renderer(renderer, gradings);
					}
					// If the instance cache is populated but the director produced no grading
					// rows, mirror the cache length with the renderer's default grading so the
					// downstream SSBO contract stays aligned instead of silently forcing every
					// instance to neutral grading.
					if (gradings.is_empty() && !instance_pipeline_instance_cache.is_empty()) {
						const Ref<ColorGradingResource> renderer_default = renderer->get_color_grading();
						gradings.resize(instance_pipeline_instance_cache.size());
						for (uint32_t i = 0; i < gradings.size(); ++i) {
							GaussianSplatSceneDirector::fill_instance_grading_entry(renderer_default, gradings[i]);
						}
					}
					// Contract: grading rows and instance rows must have identical counts
					// and ordering because the shader indexes both with the same
					// splat_ref.instance_id. If the director's filter logic and the streaming
					// cache ever drift, this assertion catches it before uploading a short
					// buffer the shader would read past.
					if (gradings.size() != instance_pipeline_instance_cache.size()) {
						ERR_PRINT_ONCE(vformat(
								"[Streaming] grading buffer row count (%d) does not match instance cache row count (%d). "
								"build_instance_grading_buffer_for_renderer and the streaming instance cache must stay 1:1.",
								int(gradings.size()), int(instance_pipeline_instance_cache.size())));
						// Flag the frame so the persistence site at ~line 2150 skips writing
						// back `upload_generation`/`upload_fingerprint`. Leaving them at the
						// previous values forces `upload_changed` next frame and re-enters
						// the upload path for a retry.
						upload_retry_pending = true;
						buffers = renderer->get_instance_pipeline_buffers();
						renderer->clear_instance_pipeline_buffers();
					} else if (!renderer->update_instance_grading_buffer(gradings)) {
						// Transient OOM / device hiccup — same retry mechanism.
						upload_retry_pending = true;
						buffers = renderer->get_instance_pipeline_buffers();
						renderer->clear_instance_pipeline_buffers();
					} else {
						buffers = renderer->get_instance_pipeline_buffers();
					}
				}
			} else if (!contract_changed) {
				buffers = renderer->get_instance_pipeline_buffers();
			}
			contract_fingerprint = _compute_instance_pipeline_resource_fingerprint(resource_state_mut, buffers);
			upload_fingerprint = _compute_instance_pipeline_upload_fingerprint(resource_state_mut, buffers, published_remap);
		}

		// Refresh after admission AND cached-buffer restoration. This is frame metadata, not a
		// resource fingerprint: retirement/LOD changes must be visible even when uploads are reused.
		HashMap<uint32_t, uint32_t> draw_domain_instances;
		if (instance_pipeline_submission_asset_ids_cache.size() == instance_pipeline_instance_cache.size()) {
			for (uint64_t submission_id : instance_pipeline_submission_asset_ids_cache) {
				const uint32_t asset_id = _peek_streaming_asset_slot(submission_id);
				if (asset_id != UINT32_MAX) {
					draw_domain_instances[asset_id]++;
				}
			}
		}
		buffers.current_cpu_draw_domain_count = streaming_system->get_cpu_draw_domain_count(draw_domain_instances);
		renderer->instance_pipeline_buffers.current_cpu_draw_domain_count = buffers.current_cpu_draw_domain_count;

		const bool atlas_ready = GaussianSplatting::InstancePipelineContract::has_atlas_buffers(buffers);
		const bool cull_ready = GaussianSplatting::InstancePipelineContract::has_cull_buffers(buffers);
		const bool sort_ready = GaussianSplatting::InstancePipelineContract::has_sort_buffers(buffers);
		const bool raster_ready = GaussianSplatting::InstancePipelineContract::has_raster_buffers(buffers);
		stream_readiness_state = StreamingReadinessState::READY;
		if (!atlas_ready) {
			stream_readiness_state = StreamingReadinessState::MISSING_ATLAS_INPUTS;
		} else if (!cull_ready) {
			stream_readiness_state = StreamingReadinessState::MISSING_CULL_INPUTS;
		} else if (!sort_ready) {
			stream_readiness_state = StreamingReadinessState::MISSING_SORT_INPUTS;
		} else if (!raster_ready) {
			stream_readiness_state = StreamingReadinessState::MISSING_RASTER_INPUTS;
		}
		const InvariantViolationReason atlas_violation_reason = atlas_buffers_required
				? GaussianSplatting::InstancePipelineContract::first_atlas_violation(buffers)
				: InvariantViolationReason::NONE;
		const InvariantViolationReason cull_violation_reason = cull_ready
				? InvariantViolationReason::NONE
				: GaussianSplatting::InstancePipelineContract::first_cull_violation(buffers);
		const InvariantViolationReason sort_violation_reason = sort_ready
				? InvariantViolationReason::NONE
				: GaussianSplatting::InstancePipelineContract::first_sort_violation(buffers);
		const InvariantViolationReason raster_violation_reason = raster_ready
				? InvariantViolationReason::NONE
				: GaussianSplatting::InstancePipelineContract::first_raster_violation(buffers);
		instance_buffers_atlas_ready = atlas_ready;
		instance_buffers_cull_ready = cull_ready;
		instance_buffers_sort_ready = sort_ready;
		instance_buffers_raster_ready = raster_ready;

		if (trace_enabled) {
			GaussianSplatting::debug_trace_record_event("instance_pipeline",
					vformat("InstanceBufferCheck atlas=%s cull=%s sort=%s raster=%s",
							atlas_ready ? "YES" : "no",
							cull_ready ? "YES" : "no",
							sort_ready ? "YES" : "no",
							raster_ready ? "YES" : "no"),
					false);
		}
		if (trace_enabled && !atlas_ready) {
			GaussianSplatting::debug_trace_record_event("instance_pipeline",
					vformat("InstanceBufferCheck atlas_gaussian=%s asset_meta=%s chunk_meta=%s asset_chunk_idx=%s quant=%s(req=%s)",
								buffers.atlas_gaussian_buffer.is_valid() ? "Y" : "N",
								buffers.asset_meta_buffer.is_valid() ? "Y" : "N",
								buffers.chunk_meta_buffer.is_valid() ? "Y" : "N",
								buffers.asset_chunk_index_buffer.is_valid() ? "Y" : "N",
								buffers.quantization_buffer.is_valid() ? "Y" : "N",
								quantization_required ? "YES" : "no"),
					true);
		}
		if (trace_enabled && !cull_ready) {
			GaussianSplatting::debug_trace_record_event("instance_pipeline",
					vformat("InstanceBufferCheck cull inst_buf=%s vis_chunk=%s counter=%s inst_cnt=%d chunk_cnt=%d max_vis_chunks=%d",
								buffers.instance_buffer.is_valid() ? "Y" : "N",
								buffers.visible_chunk_buffer.is_valid() ? "Y" : "N",
								buffers.counter_buffer.is_valid() ? "Y" : "N",
								buffers.instance_count, buffers.dispatch_chunk_count, buffers.max_visible_chunks),
					true);
		}
		if (trace_enabled && !sort_ready) {
			GaussianSplatting::debug_trace_record_event("instance_pipeline",
					vformat("InstanceBufferCheck sort splat_ref=%s sort_key=%s sort_val=%s chunk_dispatch=%s indirect=%s count=%s max_vis_splats=%d max_chunk_splats=%d",
								buffers.splat_ref_buffer.is_valid() ? "Y" : "N",
								buffers.sort_key_buffer.is_valid() ? "Y" : "N",
								buffers.sort_value_buffer.is_valid() ? "Y" : "N",
								buffers.chunk_dispatch_buffer.is_valid() ? "Y" : "N",
								buffers.indirect_count_buffer.is_valid() ? "Y" : "N",
								buffers.instance_count_buffer.is_valid() ? "Y" : "N",
								buffers.max_visible_splats, buffers.max_chunk_splats),
					true);
		}
		if (trace_enabled && !raster_ready) {
			GaussianSplatting::debug_trace_record_event("instance_pipeline",
					vformat("InstanceBufferCheck raster atlas=%s instance=%s splat_ref=%s count=%s quant=%s(req=%s)",
							buffers.atlas_gaussian_buffer.is_valid() ? "Y" : "N",
							buffers.instance_buffer.is_valid() ? "Y" : "N",
							buffers.splat_ref_buffer.is_valid() ? "Y" : "N",
							buffers.instance_count_buffer.is_valid() ? "Y" : "N",
							buffers.quantization_buffer.is_valid() ? "Y" : "N",
							quantization_required ? "YES" : "no"),
					true);
		}

		InvariantViolation activation_violation;
		if (atlas_violation_reason != InvariantViolationReason::NONE) {
			activation_violation = GaussianSplatting::InstancePipelineContract::make_violation(atlas_violation_reason);
		} else if (cull_violation_reason != InvariantViolationReason::NONE) {
			activation_violation = GaussianSplatting::InstancePipelineContract::make_violation(cull_violation_reason);
		} else if (sort_violation_reason != InvariantViolationReason::NONE) {
			activation_violation = GaussianSplatting::InstancePipelineContract::make_violation(sort_violation_reason);
		} else if (raster_violation_reason != InvariantViolationReason::NONE) {
			activation_violation = GaussianSplatting::InstancePipelineContract::make_violation(raster_violation_reason);
		} else {
			activation_violation = GaussianSplatting::InstancePipelineContract::evaluate_streaming_activation(
					buffers, atlas_buffers_required);
		}
		set_instance_invariant_status(activation_violation);
		const auto emit_invariant_violation_diagnostic = [&](InvariantViolationReason p_reason) {
			if (p_reason == InvariantViolationReason::NONE) {
				return;
			}
			static bool emitted_reasons[static_cast<int>(InvariantViolationReason::COUNT)] = {};
			const int reason_index = static_cast<int>(p_reason);
			bool should_emit_log = true;
			if (reason_index >= 0 && reason_index < static_cast<int>(InvariantViolationReason::COUNT)) {
				should_emit_log = !emitted_reasons[reason_index];
				emitted_reasons[reason_index] = true;
			}
			const char *route = GaussianSplatting::InstancePipelineContract::get_violation_route(p_reason);
			const char *violation_class_name = GaussianSplatting::InstancePipelineContract::get_violation_class_name(
					GaussianSplatting::InstancePipelineContract::get_violation_class(p_reason));
			const char *reason_name = GaussianSplatting::InstancePipelineContract::get_violation_reason_name(p_reason);
			const bool expected_zero_instance_warmup_reason =
					instance_pipeline_instance_count == 0 ||
					p_reason == InvariantViolationReason::CULL_INSTANCE_COUNT_ZERO;
			if (should_emit_log) {
				if (expected_zero_instance_warmup_reason) {
					GS_LOG_RENDERER_DEBUG(vformat("[GaussianSplatRenderer] Instance pipeline not-ready invariant route=%s class=%s reason=%s inst=%d registered_assets=%d atlas_required=%s",
							route,
							violation_class_name,
							reason_name,
							instance_pipeline_instance_count,
							registered_assets_with_data,
							atlas_buffers_required ? "yes" : "no"));
				} else {
					ERR_PRINT(vformat("[GaussianSplatRenderer] Instance pipeline invariant violation route=%s class=%s reason=%s inst=%d registered_assets=%d atlas_required=%s",
							route,
							violation_class_name,
							reason_name,
							instance_pipeline_instance_count,
							registered_assets_with_data,
							atlas_buffers_required ? "yes" : "no"));
				}
			}
			if (trace_enabled) {
				GaussianSplatting::debug_trace_record_event("instance_pipeline",
						vformat("InvariantViolation route=%s class=%s reason=%s", route, violation_class_name, reason_name),
						true);
			}
		};
		emit_invariant_violation_diagnostic(atlas_violation_reason);
		emit_invariant_violation_diagnostic(cull_violation_reason);
		emit_invariant_violation_diagnostic(sort_violation_reason);
		emit_invariant_violation_diagnostic(raster_violation_reason);

		if (_is_debug_or_test_invariant_hard_fail_enabled() &&
				_is_impossible_streaming_activation_violation(
						instance_pipeline_instance_count,
						activation_violation)) {
			renderer->clear_instance_pipeline_buffers();
			renderer->instance_pipeline_buffers = buffers;
			renderer->instance_pipeline_buffers_valid = false;
			resource_state.instance_pipeline_content_generation = _mix_content_generation(
					base_content_generation,
					_compute_instance_pipeline_resource_fingerprint(resource_state_mut, buffers));
			StreamingReadinessState hard_fail_state = stream_readiness_state;
			if (hard_fail_state == StreamingReadinessState::READY) {
				if (atlas_violation_reason != InvariantViolationReason::NONE) {
					hard_fail_state = StreamingReadinessState::MISSING_ATLAS_INPUTS;
				} else if (cull_violation_reason != InvariantViolationReason::NONE) {
					hard_fail_state = StreamingReadinessState::MISSING_CULL_INPUTS;
				} else if (sort_violation_reason != InvariantViolationReason::NONE) {
					hard_fail_state = StreamingReadinessState::MISSING_SORT_INPUTS;
				} else {
					hard_fail_state = StreamingReadinessState::MISSING_RASTER_INPUTS;
				}
			}
			publish_not_ready_route(hard_fail_state);
			finalize_streaming_frame(
					hard_fail_state,
					vformat("hard_fail invariant route=%s class=%s reason=%s",
							instance_invariant_route,
							instance_invariant_class,
							instance_invariant_reason));
			ERR_FAIL_V_MSG(false, vformat("[GaussianSplatRenderer] Hard-fail: impossible instance pipeline activation invariant violation route=%s class=%s reason=%s",
					instance_invariant_route,
					instance_invariant_class,
					instance_invariant_reason));
		}

		if (stream_readiness_state == StreamingReadinessState::MISSING_ATLAS_INPUTS) {
			if (atlas_buffers_required) {
				WARN_PRINT_ONCE("[GaussianSplatRenderer] Instance pipeline requires global atlas buffers; streaming not ready.");
			}
			renderer->clear_instance_pipeline_buffers();
			renderer->instance_pipeline_buffers = buffers;
			renderer->instance_pipeline_buffers_valid = false;
		} else if (stream_readiness_state == StreamingReadinessState::READY) {
			// Contract publication and instance-buffer upload must happen before
			// readiness validation so instance_buffer can satisfy cull/sort/raster.
		} else {
			if (trace_enabled) {
				GaussianSplatting::debug_trace_record_event("instance_pipeline",
						vformat("InstanceBufferCheck NOT READY state=%s",
								String(_streaming_readiness_state_token(stream_readiness_state))),
						true);
			}
			renderer->clear_instance_pipeline_buffers();
			renderer->instance_pipeline_buffers = buffers;
			renderer->instance_pipeline_buffers_valid = false;
		}
		resource_state.instance_pipeline_contract_generation = contract_generation;
		resource_state.instance_pipeline_contract_fingerprint = contract_fingerprint;
		// When a grading upload failure flagged `upload_retry_pending` above,
		// DO NOT overwrite `instance_pipeline_upload_{generation,fingerprint}`
		// — leave them at the previous frame's values so next frame's
		// `upload_changed` comparison trips against the freshly computed
		// fingerprint and the upload path retries. The flag is the
		// authoritative "retry" signal; inspecting zeroed resource state
		// wouldn't distinguish a just-failed frame from the normal initial /
		// route-reset state.
		if (!upload_retry_pending) {
			resource_state.instance_pipeline_upload_generation = upload_generation;
			resource_state.instance_pipeline_upload_fingerprint = upload_fingerprint;
		}
		resource_state.instance_pipeline_content_generation = _mix_content_generation(
				base_content_generation,
				contract_fingerprint);
	} else {
		renderer->clear_instance_pipeline_buffers();
		resource_state.instance_pipeline_contract_generation = 0;
		resource_state.instance_pipeline_contract_fingerprint = 0;
		resource_state.instance_pipeline_upload_generation = 0;
		resource_state.instance_pipeline_upload_fingerprint = 0;
		resource_state.instance_pipeline_content_generation = base_content_generation;
	}

	// Reset legacy streaming buffers, but do not publish a pre-cull visible count.
	// The active cull->sort path is the authoritative source for frame visibility.
	renderer->reset_legacy_streaming_data_path_state();

	// Legacy instance transforms removed; use the view transform directly.
	Transform3D effective_view_transform = p_world_to_camera_transform;

	if (!renderer->instance_pipeline_buffers_valid && stream_readiness_state == StreamingReadinessState::READY) {
		stream_readiness_state = StreamingReadinessState::MISSING_RASTER_INPUTS;
	}
	const bool stream_ready = stream_readiness_state == StreamingReadinessState::READY &&
			renderer->instance_pipeline_buffers_valid;
	if (trace_enabled && stream_ready) {
		GaussianSplatting::debug_trace_record_event("instance_pipeline",
				"InstancePipeline readiness=READY",
				false);
	}
	if (!stream_ready) {
		String readiness_detail;
		if (trace_enabled) {
			Dictionary chunk_stats = streaming_state.current_streaming_system->get_chunk_culling_stats();
			const int64_t total_chunks = int64_t(chunk_stats.get("total_chunks", int64_t(0)));
			const int64_t visible_chunks = int64_t(chunk_stats.get("visible_chunks", int64_t(0)));
			const int64_t loaded_chunks = int64_t(chunk_stats.get("loaded_chunks", int64_t(0)));
				readiness_detail = vformat("state=%s atlas=%s cull=%s sort=%s raster=%s atlas_required=%s inst=%d chunk_count=%d ws_chunks=%d max_vis_chunks=%d max_vis_splats=%d max_chunk_splats=%d chunks=%d/%d (visible=%d)",
						String(_streaming_readiness_state_token(stream_readiness_state)),
						instance_buffers_atlas_ready ? "Y" : "N",
					instance_buffers_cull_ready ? "Y" : "N",
					instance_buffers_sort_ready ? "Y" : "N",
					instance_buffers_raster_ready ? "Y" : "N",
					instance_buffers_atlas_required ? "Y" : "N",
					instance_pipeline_instance_count,
					instance_pipeline_dispatch_chunk_count,
					instance_pipeline_working_set_chunks,
					instance_pipeline_max_visible_chunks,
					instance_pipeline_max_visible_splats,
					instance_pipeline_max_chunk_splats,
					loaded_chunks,
						total_chunks,
						visible_chunks);
				GaussianSplatting::debug_trace_record_event("instance_pipeline",
						vformat("InstancePipeline readiness NOT READY %s invariant_route=%s invariant_class=%s invariant_reason=%s",
								readiness_detail,
								instance_invariant_route,
								instance_invariant_class,
								instance_invariant_reason),
						true);
			}
		publish_not_ready_route(stream_readiness_state);
		finalize_streaming_frame(stream_readiness_state, readiness_detail);
		return false;
	}

	(renderer->*runtime_ports.run_cull_sort_pipeline_frame)(p_render_data, effective_view_transform, p_projection, p_render_projection,
			p_render_buffers, stream_ready,
			"Cull skipped: streaming data unavailable",
			"Sort skipped: streaming data unavailable",
			RenderFallbackReason::STREAMING_DATA_UNAVAILABLE,
			RenderFallbackReason::STREAMING_DATA_UNAVAILABLE,
			true, false);

	finalize_streaming_frame(StreamingReadinessState::READY);
	return true;
}

void RenderStreamingOrchestrator::tick_streaming_only(const Transform3D &p_camera_to_world_transform, const Projection &p_projection,
		const GaussianSplatRenderer::FrameBackendPlan &p_backend_plan) {
	GaussianSplatRenderer::FrameStateProvider state_provider(renderer);
	GaussianSplatRenderer::IFrameMutationAccess &state_mut = state_provider;
	const GaussianSplatRenderer::IFrameStateView &state_view = state_provider;
	StreamingState &streaming_state = state_mut.get_streaming_state_mut();
	GaussianSplatRenderer::FrameState &frame_state_mut = state_mut.get_frame_state_mut();
	GaussianSplatRenderer::PerformanceState &performance_state = state_mut.get_performance_state_mut();
	if (p_backend_plan.prefer_resident_backend || !p_backend_plan.streaming_requested) {
		return;
	}
	if (!streaming_state.current_streaming_system.is_valid()) {
		if (!ensure_instance_streaming_system(p_backend_plan)) {
			return;
		}
	}

	GaussianStreamingSystem *streaming_system = streaming_state.current_streaming_system.ptr();
	if (!streaming_system) {
		return;
	}
	String bootstrap_error;
	if (!streaming_system->is_runtime_ready(&bootstrap_error)) {
		ERR_PRINT(vformat("[GaussianSplatRenderer] Streaming tick skipped: invalid runtime bootstrap (%s).", bootstrap_error));
		const uint64_t system_id = streaming_state.current_streaming_system.is_valid()
				? uint64_t(reinterpret_cast<uintptr_t>(streaming_state.current_streaming_system.ptr()))
				: 0u;
		ERR_PRINT(vformat("[GaussianSplatRenderer] Streaming system reset (tick_runtime_not_ready), previous_system=%s",
				String::num_uint64(system_id)));
		streaming_state.current_streaming_system.unref();
		(renderer->*runtime_ports.clear_instance_pipeline_buffers)();
		return;
	}

	streaming_system->begin_frame();

	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	if (director) {
		sync_instance_pipeline_assets(streaming_system);
		const VisibleLODSelection &selection = produce_visible_lod_selection(
				director,
				streaming_system,
				p_camera_to_world_transform.origin);
		instance_pipeline_instance_cache = selection.get_instances();
		instance_pipeline_submission_asset_ids_cache = selection.get_submission_asset_ids();
		const uint32_t registered_assets_with_data = streaming_system->get_registered_asset_count_with_data();
		if (!instance_pipeline_instance_cache.is_empty() && registered_assets_with_data == 0) {
			ERR_PRINT("[GaussianSplatRenderer] Streaming tick found instances but no registered streaming assets with data; resetting streaming system.");
			streaming_system->end_frame();
			const uint64_t system_id = streaming_state.current_streaming_system.is_valid()
					? uint64_t(reinterpret_cast<uintptr_t>(streaming_state.current_streaming_system.ptr()))
					: 0u;
			ERR_PRINT(vformat("[GaussianSplatRenderer] Streaming system reset (tick_instances_without_registered_assets), previous_system=%s",
					String::num_uint64(system_id)));
			streaming_state.current_streaming_system.unref();
			(renderer->*runtime_ports.clear_instance_pipeline_buffers)();
			return;
		}

		consume_visible_lod_selection_for_residency(selection, streaming_system, false);
	}

	streaming_system->set_chunk_radius_multiplier(
			(renderer->*runtime_ports.get_cull_radius_multiplier)() *
			(renderer->*runtime_ports.get_cull_frustum_plane_slack)());
	streaming_system->reload_config_if_dirty();
	streaming_system->set_load_distance_limit(renderer->refresh_streaming_load_distance_limit());
	const Projection cull_projection = (renderer->*runtime_ports.build_cull_projection)(nullptr, p_projection);
	(renderer->*runtime_ports.validate_cull_projection_contract)(nullptr, p_projection, cull_projection,
			"render_streaming_orchestrator::tick_streaming_only");
	streaming_system->update_streaming(p_camera_to_world_transform, cull_projection);
	renderer->report_chunk_route_to_device_vram_ledger(streaming_system->get_vram_usage());
	frame_state_mut.visible_splat_count.store(streaming_system->get_visible_count(), std::memory_order_release);

	auto &perf_metrics = performance_state.metrics;
	const auto &frame_state = state_view.get_frame_state_view();
	const auto &debug_state = state_view.get_debug_state_view();

	bool stage_metrics_valid = debug_state.last_stage_metrics_valid;
	float stage_cull_time_ms = perf_metrics.culling_time_ms;
	float stage_sort_time_ms = frame_state.sort_time_ms;
	float stage_raster_time_ms = frame_state.render_time_ms;
	float stage_composite_time_ms = 0.0f;
	bool stage_composite_executed = false;
	if (stage_metrics_valid) {
		const auto &stage_metrics = debug_state.last_stage_metrics;
		stage_cull_time_ms = stage_metrics.cull.cull_time_ms;
		stage_sort_time_ms = stage_metrics.sort.sort_time_ms;
		stage_raster_time_ms = stage_metrics.raster.render_time_ms;
		stage_composite_time_ms = stage_metrics.composite_time_ms;
		stage_composite_executed = stage_metrics.composite_executed;
	}

	// Copies only, as in finalize_streaming_frame.
	GaussianSplatRenderer::PerformanceMetrics metrics_at_frame_end = perf_metrics;
	const StaticLayoutFallbackSnapshot layout_fallback{ static_layout_fallback_total, static_layout_fallback_io_total,
			static_layout_fallback_primary_total, static_layout_fallback_reason_counts,
			static_layout_fallback_category_counts, static_layout_fallback_last_usage, static_layout_fallback_last_reason,
			static_layout_fallback_last_reason_category, static_layout_fallback_last_context,
			static_layout_fallback_last_detail };
	streaming_system->end_frame_with_overlay(
			[layout_fallback, metrics_at_frame_end, stage_metrics_valid, stage_cull_time_ms, stage_sort_time_ms,
					stage_raster_time_ms, stage_composite_time_ms, stage_composite_executed,
					frame_sort_time_ms = frame_state.sort_time_ms,
					frame_render_time_ms = frame_state.render_time_ms](Dictionary &streaming_metrics) {
				layout_fallback.apply(streaming_metrics);
streaming_metrics["stage_metrics_valid"] = stage_metrics_valid;
				streaming_metrics["stage_cull_time_ms"] = stage_cull_time_ms;
				streaming_metrics["stage_sort_time_ms"] = stage_sort_time_ms;
				streaming_metrics["stage_raster_time_ms"] = stage_raster_time_ms;
				streaming_metrics["stage_composite_time_ms"] = stage_composite_time_ms;
				streaming_metrics["stage_composite_executed"] = stage_composite_executed;
				streaming_metrics["cull_ms"] = stage_cull_time_ms;
				streaming_metrics["sort_ms"] = stage_sort_time_ms;
				streaming_metrics["raster_ms"] = stage_raster_time_ms;
				streaming_metrics["composite_ms"] = stage_composite_time_ms;
				streaming_metrics["frame_sort_time_ms"] = frame_sort_time_ms;
				streaming_metrics["frame_render_time_ms"] = frame_render_time_ms;

				streaming_metrics["gpu_frame_time_ms"] = metrics_at_frame_end.gpu_frame_time_ms;
				streaming_metrics["gpu_frame_time_valid"] = metrics_at_frame_end.gpu_frame_time_valid;
				streaming_metrics["gpu_tile_overlap_count_time_ms"] = metrics_at_frame_end.gpu_tile_overlap_count_time_ms;
				streaming_metrics["gpu_tile_overlap_count_time_valid"] = metrics_at_frame_end.gpu_tile_overlap_count_time_valid;
				streaming_metrics["gpu_tile_binning_time_ms"] = metrics_at_frame_end.gpu_tile_binning_time_ms;
				streaming_metrics["gpu_tile_binning_time_valid"] = metrics_at_frame_end.gpu_tile_binning_time_valid;
				streaming_metrics["gpu_tile_overlap_emit_time_ms"] = metrics_at_frame_end.gpu_tile_overlap_emit_time_ms;
				streaming_metrics["gpu_tile_overlap_emit_time_valid"] = metrics_at_frame_end.gpu_tile_overlap_emit_time_valid;
				streaming_metrics["gpu_tile_overlap_sort_time_ms"] = metrics_at_frame_end.gpu_tile_overlap_sort_time_ms;
				streaming_metrics["gpu_tile_overlap_sort_time_valid"] = metrics_at_frame_end.gpu_tile_overlap_sort_time_valid;
				streaming_metrics["tile_overlap_sort_cpu_dispatch_ms"] = metrics_at_frame_end.tile_overlap_sort_cpu_dispatch_ms;
				streaming_metrics["tile_overlap_sort_cpu_dispatch_valid"] = metrics_at_frame_end.tile_overlap_sort_cpu_dispatch_valid;
				streaming_metrics["gpu_tile_prefix_time_ms"] = metrics_at_frame_end.gpu_tile_prefix_time_ms;
				streaming_metrics["gpu_tile_prefix_time_valid"] = metrics_at_frame_end.gpu_tile_prefix_time_valid;
				streaming_metrics["tile_prefix_cpu_sync_fallback_ms"] = metrics_at_frame_end.tile_prefix_cpu_sync_fallback_ms;
				streaming_metrics["tile_prefix_cpu_sync_fallback_valid"] = metrics_at_frame_end.tile_prefix_cpu_sync_fallback_valid;
				streaming_metrics["gpu_tile_raster_time_ms"] = metrics_at_frame_end.gpu_tile_raster_time_ms;
				streaming_metrics["gpu_tile_raster_time_valid"] = metrics_at_frame_end.gpu_tile_raster_time_valid;
				streaming_metrics["gpu_tile_resolve_time_ms"] = metrics_at_frame_end.gpu_tile_resolve_time_ms;
				streaming_metrics["gpu_tile_resolve_time_valid"] = metrics_at_frame_end.gpu_tile_resolve_time_valid;
				streaming_metrics["gpu_timing_frame_serial"] = static_cast<int64_t>(metrics_at_frame_end.gpu_timing_frame_serial);
				streaming_metrics["gpu_timing_frames_behind"] = static_cast<int64_t>(metrics_at_frame_end.gpu_timing_frames_behind);
				GaussianSplatting::GpuPassTiming::append_to_dictionary(streaming_metrics, metrics_at_frame_end.gpu_pass_timing);
				streaming_metrics["gpu_pass_breakdown_available"] = metrics_at_frame_end.gpu_tile_overlap_count_time_valid ||
						metrics_at_frame_end.gpu_tile_overlap_emit_time_valid ||
						metrics_at_frame_end.gpu_tile_overlap_sort_time_valid ||
						metrics_at_frame_end.tile_overlap_sort_cpu_dispatch_valid ||
						metrics_at_frame_end.gpu_tile_prefix_time_valid ||
						metrics_at_frame_end.tile_prefix_cpu_sync_fallback_valid ||
						metrics_at_frame_end.gpu_tile_raster_time_valid ||
						metrics_at_frame_end.gpu_tile_resolve_time_valid ||
						metrics_at_frame_end.gpu_tile_binning_time_valid ||
						metrics_at_frame_end.gpu_tile_prefix_time_ms > 0.0f ||
						metrics_at_frame_end.gpu_tile_raster_time_ms > 0.0f ||
						metrics_at_frame_end.gpu_tile_resolve_time_ms > 0.0f;
			});
	performance_state.streaming_state_frame = streaming_system->get_analytics_frame();
}
