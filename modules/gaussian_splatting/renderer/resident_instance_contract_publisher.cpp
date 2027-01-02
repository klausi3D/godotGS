#include "splat_identity_test_control.h"
#include "splat_identity.h"
#include "../lod/hlod_edit.h"
#include "resident_instance_contract_publisher.h"

#include "../core/gs_vector_alloc.h"
#include "../core/gs_upload_sizing.h"
#include "gaussian_gpu_layout.h"
#include "hlod_budget_classes.h"
#include "hlod_pool_resize.h"
#include "hlod_bundle_rows.h"
#include "hlod_drawn_node.h"
#include "hlod_view_distance_limit.h"
#include "hlod_world_instances.h"
#include "hlod_projection_indices.h"
#include "hlod_world_placement.h"
#include "hlod_objects_only.h"
#include "../core/gs_low_pass_compensation.h"
#include "hlod_route_exit.h"
#include "hlod_lod_off_cut.h"
#include "hlod_node_pack.h"
#include "gaussian_splat_renderer.h"
#include "gpu_sorting_config.h"
#include "gpu_pass_timing.h"
#include "instance_pipeline_contract.h"
#include "quantization_config.h"
#include "../core/gs_chunk_constants.h"
#include "../core/streaming_quantization.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../interfaces/output_compositor.h"
#include "tile_renderer.h"
#include "transparent_order_stats.h"
#include "core/os/os.h"
#include "../resources/color_grading_resource.h"
#include "gs_shadow_caster.h"
#include "gs_wind_bounds.h"
#include "servers/rendering/rendering_server_globals.h"
#include "resident_atlas_budget.h"
#include "../core/gs_project_settings.h"
#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/object/worker_thread_pool.h"
#include "core/templates/hashfuncs.h"
#include "servers/rendering/rendering_device.h"

#include <algorithm>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <iterator>
#include <memory>
#ifdef TESTS_ENABLED
#include "../core/gaussian_splat_world.h"
#include "../core/gaussian_splat_hlod_bake.h"
#include "../interfaces/sync_policy.h"
#include "pipeline_io_contracts.h"
#include "servers/display_server.h"
#include "servers/rendering_server.h"
#endif

static uint64_t hlod_measured_view_bytes(const GaussianRenderFacadeState::ResourceState &p_state, const Vector2i &p_size);

namespace {

using GaussianSplatting::InstancePipelineContract::InvariantViolationReason;
constexpr uint32_t kPrimaryResidentAssetId = 0u;

struct ResidentChunkDescriptor {
	AABB bounds; // Of a static chunk only, see bounds_of().
	Vector<uint32_t> source_indices;
	uint32_t start_idx = 0;
	uint32_t count = 0;
	bool source_index_remapped = false;

	// Of the splats copied for this chunk. A script may edit the live storage at any time, also from a thread of its own: only the
	// copy, which is made under the lock of the data, is read here.
	AABB bounds_of(const LocalVector<Gaussian> &p_copied) const;
};

struct ResidentAssetDescriptor {
	// Full 64-bit host submission identity (asset_records key / ObjectID). Must stay
	// 64-bit so it remains the collision-free key into the published remap. The dense
	// atlas slot below stays 32-bit (sequential, collision-free, GPU-facing).
	uint64_t submission_asset_id = 0;
	uint32_t dense_asset_id = 0;
	Ref<GaussianData> data;
	Vector<GaussianSplatRenderer::StaticChunk> static_chunks;
};

static uint64_t _mix_generation(uint64_t p_accum, uint64_t p_value) {
	uint64_t x = p_accum + 0x9e3779b97f4a7c15ULL;
	x ^= p_value + (x << 6) + (x >> 2);
	return x;
}

static AABB _compute_contiguous_chunk_bounds(const LocalVector<Gaussian> &p_gaussians, uint32_t p_start, uint32_t p_count) {
	if (p_count == 0 || p_start >= p_gaussians.size()) {
		return AABB();
	}

	Vector3 min_pos = p_gaussians[p_start].position;
	Vector3 max_pos = p_gaussians[p_start].position;
	const uint32_t end = MIN<uint32_t>(p_start + p_count, p_gaussians.size());
	for (uint32_t i = p_start + 1; i < end; i++) {
		const Vector3 &pos = p_gaussians[i].position;
		min_pos.x = MIN(min_pos.x, pos.x);
		min_pos.y = MIN(min_pos.y, pos.y);
		min_pos.z = MIN(min_pos.z, pos.z);
		max_pos.x = MAX(max_pos.x, pos.x);
		max_pos.y = MAX(max_pos.y, pos.y);
		max_pos.z = MAX(max_pos.z, pos.z);
	}
	Vector3 size = max_pos - min_pos;
	if (size == Vector3()) {
		size = Vector3(0.001f, 0.001f, 0.001f);
	}
	return AABB(min_pos, size);
}

AABB ResidentChunkDescriptor::bounds_of(const LocalVector<Gaussian> &p_copied) const {
	return source_index_remapped ? bounds : _compute_contiguous_chunk_bounds(p_copied, 0, p_copied.size());
}

static GaussianDCEncoding _resolve_data_dc_encoding(const Ref<GaussianData> &p_data) {
	if (p_data.is_null() || p_data->get_count() <= 0) {
		return GAUSSIAN_DC_ENCODING_LEGACY_BIAS;
	}
	return gaussian_get_dc_encoding(p_data->get_gaussian(0).render_meta);
}

template <typename T>
static bool _upload_typed_storage_buffer(GaussianSplatRenderer *p_renderer, RenderingDevice *p_rd, RID &r_buffer,
		uint32_t &r_buffer_size, const char *p_label, const Vector<T> &p_data) {
	if (p_data.is_empty()) {
		p_renderer->free_owned_resource(p_rd, r_buffer);
		r_buffer_size = 0;
		return false;
	}

	const uint64_t required_size_u64 = uint64_t(p_data.size()) * sizeof(T);
	static constexpr uint64_t kMaxResidentUploadBytes = uint64_t(2) * 1024 * 1024 * 1024; // 2 GB staging limit
	if (required_size_u64 > kMaxResidentUploadBytes) {
		return false;
	}
	const uint32_t required_size = uint32_t(required_size_u64);
	Vector<uint8_t> upload_bytes;
	// #798: the memcpy length is required_size (the REQUESTED count), not
	// upload_bytes.size(), so an ignored resize failure would memcpy into a null
	// destination. Fail closed exactly like the staging-limit branch above: return false
	// and leave the existing buffer/size alone (do NOT free it — the caller decides, and
	// it already clears the instance-pipeline buffers on false).
	if (!gs_resize_or_fail(upload_bytes, (int64_t)required_size,
				"ResidentInstanceContractPublisher::_upload_typed_storage_buffer")) {
		return false;
	}
	memcpy(upload_bytes.ptrw(), p_data.ptr(), required_size);

	if (!r_buffer.is_valid() || r_buffer_size != required_size) {
		p_renderer->free_owned_resource(p_rd, r_buffer);
		r_buffer = p_rd->storage_buffer_create(required_size, upload_bytes);
		if (!r_buffer.is_valid()) {
			r_buffer_size = 0;
			return false;
		}
		p_rd->set_resource_name(r_buffer, p_label);
		p_renderer->track_resource_owner(r_buffer, p_rd);
		r_buffer_size = required_size;
		return true;
	}

	p_rd->buffer_update(r_buffer, 0, required_size, upload_bytes.ptr());
	return true;
}

// #794 review: returns false ONLY on allocation failure. This used to return void, so
// an allocation failure produced an empty list that the caller could not distinguish
// from "this asset legitimately has no chunks" -- it did `continue`, published a
// successful contract, and cached the source generation, leaving the asset with a valid
// dense id but no atlas chunks: invisible, with no retry until its generation changed.
[[nodiscard]] static bool _append_chunk_descriptors_for_asset(const ResidentAssetDescriptor &p_asset,
		LocalVector<ResidentChunkDescriptor> &r_chunks) {
	const uint32_t total_count = p_asset.data.is_valid() ? uint32_t(MAX(0, p_asset.data->get_count())) : 0u;
	if (total_count == 0) {
		return true; // nothing to append is not a failure
	}

	if (!p_asset.static_chunks.is_empty()) {
		for (int chunk_idx = 0; chunk_idx < p_asset.static_chunks.size(); chunk_idx++) {
			const GaussianSplatRenderer::StaticChunk &chunk = p_asset.static_chunks[chunk_idx];
			if (chunk.indices.is_empty()) {
				continue;
			}
			uint32_t offset = 0;
			while (offset < uint32_t(chunk.indices.size())) {
				const uint32_t split_count = MIN<uint32_t>(gs_chunk::CHUNK_SIZE,
						uint32_t(chunk.indices.size()) - offset);
				ResidentChunkDescriptor descriptor;
				descriptor.bounds = chunk.bounds;
				descriptor.count = split_count;
				descriptor.source_index_remapped = true;
				// #794: the copy loop is bounded by split_count, not by
				// source_indices.size(), so an ignored resize failure would write past
				// the end and hard-trap. Publishing a descriptor whose count says
				// split_count but whose source_indices are empty would be worse than
				// dropping it -- #793 showed exactly that shape reaching
				// buffer_update() as a null pointer with a nonzero byte count. So bail
				// out of publishing entirely rather than emit a partial chunk set.
				if (!gs_resize_or_fail(descriptor.source_indices, (int64_t)split_count,
							"ResidentInstanceContractPublisher::_append_chunk_descriptors_for_asset")) {
					r_chunks.clear();
					return false;
				}
				for (uint32_t local_idx = 0; local_idx < split_count; local_idx++) {
					descriptor.source_indices.write[local_idx] = chunk.indices[offset + local_idx];
				}
				r_chunks.push_back(descriptor);
				offset += split_count;
			}
		}
		return true;
	}

	for (uint32_t start = 0; start < total_count; start += gs_chunk::CHUNK_SIZE) {
		const uint32_t count = MIN<uint32_t>(gs_chunk::CHUNK_SIZE, total_count - start);
		ResidentChunkDescriptor descriptor;
		descriptor.start_idx = start;
		descriptor.count = count;
		r_chunks.push_back(descriptor);
	}
	return true;
}

// The one read of the device heap for the budgets of this file. The ledger owns the limits (renderer/device_vram_ledger.h).
// Codex F7 (ADR BV-33): the device's storage-buffer binding range, queried from the RenderingDevice, never above the 32-bit
// creation size (DeviceVramLedger::binding_limit_for_device). The test override only lowers it.
uint64_t device_storage_buffer_binding_limit(const GaussianRenderFacadeState::ResourceState &p_state, RenderingDevice *p_rd) {
    uint64_t range = p_rd->limit_get(RD::LIMIT_MAX_STORAGE_BUFFER_RANGE);
#ifdef TESTS_ENABLED
    const uint64_t test_range = p_state.hlod_test_storage_buffer_range_override.load(std::memory_order_acquire);
    if (test_range != 0 && test_range < range) { range = test_range; }
#else
    (void)p_state;
#endif
    return DeviceVramLedger::binding_limit_for_device(range);
}

DeviceVramLedger &refresh_device_vram_ledger(GaussianRenderFacadeState::ResourceState &p_state, RenderingDevice *p_rd, uint64_t p_limit_clamp = 0) {
    p_state.device_vram_ledger.configure(p_rd->get_device_memory_budget(), GaussianSplatHlodRuntimeData::UNKNOWN_HEAP_GS_BYTE_LIMIT, p_limit_clamp,
            device_storage_buffer_binding_limit(p_state, p_rd));
    return p_state.device_vram_ledger;
}

// PR-11a-3c3 (plan section 2.3, B1): the HLOD route's ledger, limited to the route budget G = min(setting, L)
// (gs_hlod_budget::route_budget) and, in a test build, to the test override (test_set_hlod_route_limit_override, which since
// c3 binds the publication as well as the frame). Every HLOD caller prices through this. The limit it configures is the G the route is held to (hlod_budget_g_bytes).
uint64_t hlod_route_limit_clamp(const GaussianRenderFacadeState::ResourceState &p_state) {
    uint64_t clamp = p_state.hlod_budget_g_setting_mb > 0 ? gs_hlod_budget::sat_mul(uint64_t(p_state.hlod_budget_g_setting_mb), gs_hlod_budget::MIB) : 0u;
#ifdef TESTS_ENABLED
    const uint64_t test_clamp = p_state.hlod_test_route_limit_override.load(std::memory_order_acquire);
    if (test_clamp != 0 && (clamp == 0 || test_clamp < clamp)) { clamp = test_clamp; }
#endif
    return clamp;
}

// The same G without configuring the ledger (a const caller): L of the device, clamped as hlod_route_ledger() clamps it.
uint64_t hlod_route_limit_of(const GaussianRenderFacadeState::ResourceState &p_state, RenderingDevice *p_rd) {
    const uint64_t limit = DeviceVramLedger::gs_limit_for_device(p_rd->get_device_memory_budget(), GaussianSplatHlodRuntimeData::UNKNOWN_HEAP_GS_BYTE_LIMIT);
    const uint64_t clamp = hlod_route_limit_clamp(p_state);
    return clamp != 0 && clamp < limit ? clamp : limit;
}

DeviceVramLedger &hlod_route_ledger(GaussianRenderFacadeState::ResourceState &p_state, RenderingDevice *p_rd) {
    DeviceVramLedger &ledger = refresh_device_vram_ledger(p_state, p_rd, hlod_route_limit_clamp(p_state));
    p_state.hlod_budget_g_bytes = ledger.limit();
    return ledger;
}

// D1: the HLOD-owned byte cap of a whole-tree or a streamed bundle under `p_ledger_limit` (ResidentAtlasBudget::hlod_owned_cap_bytes).
uint64_t hlod_owned_cap_for(bool p_streaming, uint64_t p_ledger_limit) {
    const uint32_t budget_mb = gs::settings::get_uint(ProjectSettings::get_singleton(),
            "rendering/gaussian_splatting/lod/hlod_whole_tree_vram_budget_mb", 0u);
    return ResidentAtlasBudget::hlod_owned_cap_bytes(p_streaming, budget_mb, GaussianSplatHlodRuntimeData::WHOLE_TREE_GPU_BYTE_BUDGET,
            p_ledger_limit);
}

// The same cap for a bundle of splat objects without a world: there is no tree that could stream instead, so without an
// explicit setting it is the whole route limit, not the budget from which a world's tree streams.
uint64_t hlod_objects_only_cap_for(uint64_t p_ledger_limit) {
    const uint32_t budget_mb = gs::settings::get_uint(ProjectSettings::get_singleton(),
            "rendering/gaussian_splatting/lod/hlod_whole_tree_vram_budget_mb", 0u);
    return ResidentAtlasBudget::hlod_owned_cap_bytes(false, budget_mb, p_ledger_limit, p_ledger_limit);
}

// BV-17: the atlas limit of a streamed HLOD world, a share of the ledger limit (DeviceVramLedger::streamed_atlas_limit_for_device).
// The frame reserve is the overlap storage at its configured cap and the sort at `p_sort_capacity`, priced with the ledger's
// own charges. Without a tile renderer nothing can be priced: everything is reserved (no share, refused with a named reason).
// Never above one bindable storage buffer of the device (`p_max_buffer_bytes`, Codex F7).
// PR-11a-3c3 (plan section 2.3, B3): with an admitted world the reserve is G - W (the objects' class O, the frame class F:
// the view, the sort at the reserve, the fixed scratch, the overlap R_F, the shadow caster, the CPU views; and the margin)
// instead of the overlap storage at its hard cap (2.98 GiB at the default cap), so the pool is at most W.
// `p_frame_class_bytes` is G - W, or UINT64_MAX before an admission (the reserve as before).
DeviceVramLedger::StreamedAtlasLimit hlod_streamed_atlas_limit(uint64_t p_device_heap_bytes, uint64_t p_ledger_limit_bytes,
        uint32_t p_override_mb, const Ref<TileRenderer> &p_tile, uint32_t p_sort_capacity, uint64_t p_max_buffer_bytes,
        uint64_t p_frame_class_bytes = UINT64_MAX) {
    uint64_t reserve = UINT64_MAX;
    if (p_frame_class_bytes != UINT64_MAX) {
        reserve = p_frame_class_bytes;
    } else if (p_tile.is_valid()) {
        reserve = ResidentAtlasBudget::hlod_streamed_frame_reserve_bytes(p_tile->clamp_hlod_overlap_records(UINT32_MAX),
                p_tile->get_hlod_overlap_bytes_per_record(), p_sort_capacity, p_tile->get_hlod_overlap_bytes_per_record() / 2u);
    }
    return DeviceVramLedger::streamed_atlas_limit_for_device(p_device_heap_bytes, p_ledger_limit_bytes, p_override_mb, reserve,
            p_max_buffer_bytes);
}

// The pages of the coarsest cut the views need: the smallest pool a world draws from. The root, or in an edited world, whose root is
// never loaded, what its streamer names, or the last one named before it was released (#1899). Never named: one page, and the
// streamer loads what is asked for.
// r_world: of the whole world. A pool takes it where it fits, never as a minimum.
uint64_t hlod_coarsest_pages(const GaussianRenderFacadeState::ResourceState &p_state, const GaussianSplatHlodRuntimeData &p_tree, uint64_t *r_world = nullptr) {
    static constexpr uint64_t PAGE = GaussianSplatHlodRuntimeData::DEFAULT_PAGE_SPLATS;
    uint64_t views = 1, world = 1;
    if (p_state.hlod_streamer.is_valid() && p_state.hlod_streamer->is_active() && p_state.hlod_streamer->get_data()->is_stale(0) &&
            p_state.hlod_streamer->get_data()->source_world == p_tree.source_world) {
        p_state.hlod_streamer->get_base_pages(views, world);
    } else if (p_state.hlod_committed_edit.is_null() && !p_tree.nodes.is_empty()) {
        views = world = (uint64_t(p_tree.nodes[0].topology.payload_count) + PAGE - 1u) / PAGE;
    } else if (p_state.hlod_edited_base_source != 0 && p_tree.source_world.is_valid() &&
            p_state.hlod_edited_base_source == uint64_t(p_tree.source_world->get_instance_id())) {
        views = p_state.hlod_edited_base_views;
        world = p_state.hlod_edited_base_world;
    }
    if (r_world) { *r_world = MAX<uint64_t>(world, 1u); }
    return MAX<uint64_t>(views, 1u);
}

// #1716: whether a pool rebuilt for this tree can be small enough for the packed projection layout, which allocates the
// projection buffer anew: asked of the smallest pool with the condition the frame's scratch is planned with.
bool hlod_smallest_pool_packs(const GaussianRenderFacadeState::ResourceState &p_state, const GaussianSplatHlodRuntimeData &p_tree, bool p_requested, uint64_t p_page_splats, uint64_t p_region_records) {
    return TileRenderer::hlod_scratch_packs(p_requested, hlod_coarsest_pages(p_state, p_tree) * p_page_splats + p_region_records);
}

// Only this admission owns a complete O/F/W split under the active G.
bool hlod_matching_admission(const GaussianRenderFacadeState::ResourceState &p_state, uint64_t p_g) {
    return p_state.hlod_budget_classes.g == p_g &&
            (p_state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE ||
                    p_state.hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM);
}

// A seed set by the inexpensive minimum for small worlds is not evidence
// of their demand. Let a real request trigger their first physical growth.
bool hlod_pregrow_overlap(uint32_t p_seed) {
    return p_seed > gs_hlod_bundle::WORLD_OVERLAP_SEED_FLOOR_RECORDS && p_seed < UINT32_MAX;
}

// Admission can precede both the contract and the final K. A paged
// world must reconcile *before* allocating the first overlap storage:
// a full-sized atlas may leave no room for a second sorter beside it.
void hlod_reconcile_streamed_reserve(GaussianSplatRenderer *p_renderer, const Ref<GaussianSplatHlodRuntimeData> &p_input,
        uint64_t p_limit, uint32_t p_capacity) {
    auto &state = p_renderer->get_resource_state();
    if (state.hlod_world_admission != gs_hlod_budget::WorldAdmission::STREAM || !hlod_matching_admission(state, p_limit) ||
            p_input != state.hlod_snapshot || p_input.is_null()) { return; }
    const auto &terms = state.hlod_budget_classes.inputs;
    const auto &view = state.hlod_view_extent.allocated;
    const uint32_t seed = gs_hlod_bundle::world_overlap_seed_records(p_input->leaf_count, int(MIN(p_capacity, uint32_t(INT32_MAX))));
    const bool new_extent = hlod_pregrow_overlap(seed) && view.x > 0 && view.y > 0 &&
            (terms.view_pixels != uint64_t(view.x) * uint64_t(view.y) || state.hlod_budget_classes.streamed_world_target == 0u);
    const bool new_cost = hlod_pregrow_overlap(seed) && p_input->is_paged() && !terms.view_measured &&
            state.hlod_budget_g_source == gs_hlod_budget::BudgetSource::SETTING && hlod_measured_view_bytes(state, Vector2i(view.x, view.y)) != 0u;
    if (!new_extent && !new_cost && terms.splat_reserve == p_capacity) { return; }
    const auto decision = p_renderer->admit_hlod_world(p_input, p_renderer->get_max_splats(), state.hlod_budget_g_setting_mb);
    if (decision.kind == state.hlod_world_admission && decision.classes.g == p_limit && !decision.drops_transparent_order &&
            decision.classes.inputs.splat_reserve == p_capacity) {
        state.hlod_budget_classes = decision.classes;
        state.hlod_budget_pool_stride_bytes = decision.pool_stride_bytes;
        state.hlod_budget_pool_scratch_bytes_per_record = decision.pool_scratch_bytes_per_record;
    }
}

// The logical target is the complete growth priced by the streamed atlas.
// Actual admission, storage and object reservations still bound drawing.
uint32_t hlod_overlap_target(const GaussianRenderFacadeState::ResourceState &p_state, const Ref<TileRenderer> &p_tile,
        uint64_t p_g, uint32_t p_seed) {
    if (p_state.hlod_world_admission != gs_hlod_budget::WorldAdmission::STREAM ||
            !hlod_matching_admission(p_state, p_g) || p_seed == UINT32_MAX) { return 0u; }
    // A minimum-cost seed says nothing about the world's coverage. Its
    // real demand is admitted at the next safe point, not capped here.
    if (!hlod_pregrow_overlap(p_seed)) { return 0u; }
    const uint32_t growth = p_tile->clamp_hlod_overlap_records(gs_hlod_bundle::world_demand_overlap_growth(p_seed + 1u));
    // A clipped speculative growth can consume the space the next grid
    // needs alongside this one. Only pre-grow a complete step. A measured
    // overflow continues to use the ordinary admission and the live ledger.
    const uint64_t admitted = p_state.hlod_budget_classes.overlap_records;
    const uint32_t target = p_state.hlod_budget_classes.streamed_world_target;
    if (target > growth && target <= admitted) { return p_tile->clamp_hlod_overlap_records(target); }
    if (growth <= admitted) { return growth; }
    return uint32_t(MIN<uint64_t>(p_seed, admitted));
}

// Review P-M1 (round 1): the part of the admitted class F that is not in the route's ledger yet (a first streamed load
// prices its pages before the grid, the overlap storage, the compositor scratch and the shadow caster exist). The page
// budget's ledger term is G - this - live, not G - live, so the pages never take the room F was admitted with. The CPU
// view reservation is never in the route's ledger and stays outstanding (it is charged against G). 0 without an admission.
uint64_t hlod_outstanding_frame_class(const GaussianRenderFacadeState::ResourceState &p_state, uint64_t p_route_limit,
        const gs_hlod_budget::Classes *p_pool = nullptr) {
    const bool admitted = p_state.hlod_world_admission == gs_hlod_budget::WorldAdmission::WHOLE ||
            p_state.hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM;
    const gs_hlod_budget::Classes &classes = p_pool ? *p_pool : p_state.hlod_budget_classes;
    if (!admitted || classes.g != p_route_limit) { return 0u; }
    const RouteOwnedLedger &route = p_state.hlod_route_ledger;
    uint64_t live = 0;
    for (const RouteOwnedLedger::Source source : { RouteOwnedLedger::SORT, RouteOwnedLedger::TILE_BUFFERS, RouteOwnedLedger::TARGET_TEXTURES,
                 RouteOwnedLedger::COMPOSITOR, RouteOwnedLedger::SHADOW_CASTER, RouteOwnedLedger::TRANSPARENT_ORDER }) {
        live = gs_hlod_budget::sat_add(live, route.live_bytes(source));
    }
    // The fixed frame scratch is not outstanding here: the page budget reserves it itself (hlod_stream_page_budget*, scratch_fixed),
    // and counting it in this term too priced it twice (the Riff at G = 1 GiB: 375 MB twice, no page left, the world never drew).
    const uint64_t f = classes.f > classes.inputs.fixed_scratch_bytes ? classes.f - classes.inputs.fixed_scratch_bytes : 0u;
    return f > live ? f - live : 0u;
}

// The reserve as last applied, for a const check (the contract check prices what the publication applied).
uint64_t hlod_applied_pool_reserve(const GaussianRenderFacadeState::ResourceState &p_state, uint64_t p_route_limit) {
    // PR-11a-3c4 (C-B3): a pool re-priced for the route's own bytes over G keeps the measured reserve it was priced with
    // under that G (G minus the measurement), with or without an admission under it.
    const uint64_t repriced = p_state.hlod_repriced_reserve_g == p_route_limit ? p_state.hlod_repriced_reserve_bytes : UINT64_MAX;
    if (!hlod_matching_admission(p_state, p_route_limit)) { return repriced; }
    const uint64_t applied = p_state.hlod_pool_reserve_g == p_route_limit ? p_state.hlod_pool_reserve_bytes : UINT64_MAX;
    return applied == UINT64_MAX ? repriced : (repriced == UINT64_MAX ? applied : MAX(applied, repriced));
}

} // namespace

// PR-11a-3c1 (ADR section 13.1): counts one frame of a world with a snapshot that drew no world record, once per frame
// (p_frame: the main-view sequence, ResourceState::hlod_main_view_sequence). p_world_drawn: the frame's world draw records (a
// frame that ends before its view is prepared drew none).
static void hlod_count_world_absent_frame(GaussianRenderFacadeState::ResourceState &r_state, uint64_t p_frame, bool p_world_drawn) {
    if (r_state.hlod_snapshot.is_null() || p_world_drawn || r_state.hlod_world_absent_frame == p_frame) { return; }
    r_state.hlod_world_absent_frame = p_frame;
    ++r_state.hlod_world_absent_frames;
}

namespace ResidentInstanceContractPublisher {

bool publish_resident_direct_data_contract(GaussianSplatRenderer *p_renderer, String *r_reason) {
	ERR_FAIL_NULL_V(p_renderer, false);

	if (r_reason) {
		*r_reason = String();
	}

	if (!p_renderer->ensure_rendering_device("resident_instance_contract_publish")) {
		if (r_reason) {
			*r_reason = "rendering_device_unavailable";
		}
		p_renderer->clear_instance_pipeline_buffers();
		return false;
	}

	// Per-chunk quantization: the resident atlas packs the 80-byte PackedGaussianQuantized
	// layout with per-chunk bounds (GS-PERF-Q80B). The in-memory resident data lets us
	// compute exact per-chunk bounds (unlike the out-of-core streaming path), and the
	// resident atlas already carries a chunk structure with a ChunkMetaGPU per chunk.
	const bool quantize_atlas = g_quantization_config.per_chunk_quantization;

	RenderingDevice *rd = p_renderer->get_device_state().rd;
	if (rd == nullptr) {
		if (r_reason) {
			*r_reason = "rendering_device_unavailable";
		}
		p_renderer->clear_instance_pipeline_buffers();
		return false;
	}

    using gs_hlod_route_exit::Outcome;
    String hlod_reason;
    bool omit_edited_world = false;
    const Outcome hlod_outcome = p_renderer->try_publish_hlod_resident_contract(hlod_reason);
    // PR-11a-3b-2 (B3): only the shadow checks refuse the shadow rows; a route refusal is a shadow refusal only where the
    // frame latched its rows (gs_hlod_route_exit::refuses_shadow_rows).
    if (gs_hlod_route_exit::refuses_shadow_rows(hlod_outcome, p_renderer->hlod_shadow_rows_latched(), p_renderer->hlod_shadow_colour_refused())) {
        // A latched frame cannot replace its shadow rows through any other publication either.
        const bool refused = hlod_outcome == Outcome::SHADOW_ROWS_REFUSED || hlod_outcome == Outcome::ROUTE_REFUSED;
        p_renderer->note_hlod_shadow_rows_contract_refusal((refused ? String("route_refused=") : String("route_not_taken=")) + hlod_reason);
        auto &state = p_renderer->get_resource_state();
        if (!p_renderer->hlod_shadow_colour_refused()) {
            state.hlod_shadow_rows_contract_refused_frame = state.hlod_shadow_rows_server_frame;
        }
        state.hlod_reason = "hlod_shadow_rows_contract_changed_within_frame";
        state.hlod_shadow_rows_refusal = gs_shadow_caster::Refusal::BUNDLE_CHANGED;
        state.hlod_active = state.hlod_frame_active = false;
        p_renderer->clear_instance_pipeline_buffers();
        p_renderer->publish_hlod_shadow_rows_snapshot();
        if (r_reason) { *r_reason = "hlod_shadow_rows_contract_changed_within_frame"; }
        return false;
    }
    // A route-owned frame ends here, empty and loud, never in path (b) (PR-11a-3b-2): its buffers are cleared, so neither the
    // shadow nor the sort pass keeps an old atlas, and the renderer skips the frame with the reason
    // (resident_not_feasible:<reason>, gaussian_splat_renderer.cpp).
    auto route_owned_empty = [&]() {
        auto &state = p_renderer->get_resource_state();
        // PR-11a-3c1: a route-owned frame that ends here draws no world record (prepare_hlod_frame does not run for it).
        hlod_count_world_absent_frame(state, state.hlod_main_view_sequence, false);
        state.hlod_active = state.hlod_frame_active = false;
        p_renderer->clear_instance_pipeline_buffers();
        if (r_reason) { *r_reason = state.hlod_reason.is_empty() ? String("hlod_route_refused") : state.hlod_reason; }
        return false;
    };
    if (hlod_outcome == Outcome::NO_RENDER_TARGET) {
        // Owner decision 9: the route cannot draw a frame without a usable render target (prepare_hlod_frame refuses its
        // view), and no other publisher draws it instead: nothing is drawn, no old image is reported as this frame's.
        auto &state = p_renderer->get_resource_state();
        state.hlod_reason = GaussianSplatRenderer::HLOD_VIEW_NO_RENDER_TARGET;
        ++state.hlod_view_no_render_target_frames;
        return route_owned_empty();
    }
    {
        // Package F1 (ADR 14.5): decided AFTER the publish attempt, in the same frame. The attempt is what rebuilds a
        // released streamer from the committed snapshot, so it must run; but a frame whose route does not serve the
        // committed edits (the attempt released the route, failed, or has not rebuilt yet) must not publish the
        // unedited world: the edited world draws nothing in it.
        // F-3: an outcome other than PUBLISHED means the HLOD route did not publish this frame (idle failed, sort buffers
        // invalid, not taken...): blank as well.
        String edit_blank_reason;
        const bool committed_here = p_renderer->hlod_edit_committed_here();
        GaussianSplatSceneDirector *edit_director = GaussianSplatSceneDirector::get_singleton();
        const bool blanks = p_renderer->hlod_edit_blanks_frame(edit_blank_reason);
        const GaussianSplatRenderer::HlodEditFrame edit_frame = GaussianSplatRenderer::decide_hlod_edit_frame(committed_here, blanks,
                hlod_outcome == Outcome::PUBLISHED ? 1 : 0,
                edit_director != nullptr && edit_director->get_instance_count_for_renderer(p_renderer) != 0);
        if (edit_frame != GaussianSplatRenderer::HlodEditFrame::PUBLISH) {
            if (edit_blank_reason.is_empty()) {
                edit_blank_reason = GaussianSplatRenderer::compose_hlod_edit_blank_reason(p_renderer->get_resource_state().hlod_reason);
            }
            ++p_renderer->get_resource_state().hlod_edit_blank_frames;
            // A blanked frame never reaches the tile stage: it is not active (a stale active flag of the last frame would make
            // it look like one) and it is not a tile-stage refusal either (hlod_mark_tile_stage_refused only counts frames
            // that were admitted as active and then rasterized).
            p_renderer->get_resource_state().hlod_frame_active = false;
            p_renderer->get_resource_state().hlod_reason = edit_blank_reason;
            if (r_reason) { *r_reason = edit_blank_reason; }
            // F-2: only the edited world is omitted. Other instances of the scene keep rendering, through an objects-only
            // bundle without the world (PR-11a-3b-2; before, path (b) packed them); with nothing else to draw the frame is
            // skipped and the buffers cleared.
            if (edit_frame == GaussianSplatRenderer::HlodEditFrame::SKIP_FRAME) {
                p_renderer->clear_instance_pipeline_buffers();
                return false;
            }
            omit_edited_world = true;
            if (hlod_outcome == Outcome::PUBLISHED) { p_renderer->release_hlod_resources(); } // Never keep an unedited HLOD bundle published.
        }
    }
    if (!omit_edited_world) {
        switch (gs_hlod_route_exit::exit_for(hlod_outcome)) {
            case gs_hlod_route_exit::Exit::DRAW_ROUTE:
                if (r_reason) { *r_reason = hlod_reason; }
                return true;
            case gs_hlod_route_exit::Exit::PATH_B:
                break;
            case gs_hlod_route_exit::Exit::SHADOW_ROWS_REFUSAL:
            case gs_hlod_route_exit::Exit::ROUTE_EMPTY:
#ifdef TESTS_ENABLED
                // Owner decision 7: the forcing control of the gate (test_force_path_b_once) sends this one frame to path (b).
                if (p_renderer->test_take_forced_path_b()) { break; }
#endif
                return route_owned_empty();
        }
    }
    if (p_renderer->hlod_shadow_rows_latched() || p_renderer->hlod_shadow_colour_refused()) {
        // The edited-world branch above can release a bundle too. No canonical asset/row collection is legal after
        // any successful shadow snapshot in this frame, including an object-only edited-world fallback.
        p_renderer->note_hlod_shadow_rows_contract_refusal("edited_world_fallback");
        auto &state = p_renderer->get_resource_state();
        if (!p_renderer->hlod_shadow_colour_refused()) {
            state.hlod_shadow_rows_contract_refused_frame = state.hlod_shadow_rows_server_frame;
        }
        state.hlod_reason = "hlod_shadow_rows_contract_changed_within_frame";
        state.hlod_shadow_rows_refusal = gs_shadow_caster::Refusal::BUNDLE_CHANGED;
        state.hlod_active = state.hlod_frame_active = false;
        p_renderer->clear_instance_pipeline_buffers();
        p_renderer->publish_hlod_shadow_rows_snapshot();
        if (r_reason) { *r_reason = state.hlod_reason; }
        return false;
    }
    if (omit_edited_world) {
        // F-2 (PR-11a-3b-2): the other instances draw through an objects-only bundle without the edited world. The frame is
        // the route's either way: when that bundle cannot be published it stays empty, never path (b).
        auto &state = p_renderer->get_resource_state();
        const String edit_blank_reason = state.hlod_reason;
        GaussianSplatRenderer::HlodObjectsOnlyRequest request;
        request.omit_world = true;
        String objects_reason;
        const int objects_published = p_renderer->try_publish_hlod_objects_only_contract(objects_reason, request);
        if (objects_published > 0) {
            ++state.hlod_edit_objects_only_frames;
            state.hlod_reason = edit_blank_reason;
            if (r_reason) { *r_reason = edit_blank_reason; }
            return true;
        }
        // The objects-only refusal is the frame's cause; the edit blank stays counted (hlod_edit_blank_frames).
        if (state.hlod_reason.is_empty() || state.hlod_reason == String("prepared_awaiting_view_admission")) { state.hlod_reason = edit_blank_reason; }
        return route_owned_empty();
    }
    {
        // Package E1: a V4 paged world has no canonical payload to publish instead; the frame is skipped, with the
        // reason the HLOD route gave (also in the stats as hlod_reason).
        const auto &paged_state = p_renderer->get_resource_state();
        if (paged_state.hlod_snapshot.is_valid() && paged_state.hlod_snapshot->is_paged()) {
            if (r_reason) { *r_reason = paged_state.hlod_reason.is_empty() ? String("hlod_paged_route_unavailable") : paged_state.hlod_reason; }
            return false;
        }
    }
	// Path (b) is entered here: the HLOD route did not publish this frame and the world is not paged. Counted only
	// (render stat resident_direct_entries); one-route ADR section 12.7, PR-11a-2c.
	++p_renderer->get_resource_state().resident_direct_entries;
	p_renderer->get_resource_state().resident_direct_last_reason = p_renderer->get_resource_state().hlod_reason;

	// Resident atlas VRAM budget (#321 follow-up). A default GaussianSplatNode3D is
	// resident-only by contract, so an over-large atlas cannot fall back to streaming and
	// would OOM / device-lost on a low-end GPU. Clamp the packed atlas to the device VRAM
	// budget (or an explicit project override) and pack an importance-ordered subset below
	// instead. Unknown/UMA budgets and capable GPUs resolve to the 2 GB staging ceiling, so
	// the effective cap == the staging ceiling and nothing below changes.
	const uint32_t resident_atlas_override_mb = gs::settings::get_uint(ProjectSettings::get_singleton(),
			"rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u);
	const uint64_t effective_atlas_cap_bytes =
			refresh_device_vram_ledger(p_renderer->get_resource_state(), rd).atlas_limit(resident_atlas_override_mb);

	// PR-11a-3b-2: an edited world never reaches path (b) (its F-2 frame draws the other instances objects-only above).
	const Ref<GaussianData> primary_data = p_renderer->get_scene_state().gaussian_data;
	const bool has_primary_data = primary_data.is_valid() && primary_data->get_count() > 0;

	LocalVector<ResidentAssetDescriptor> assets;
	assets.reserve(8);

	ResidentAssetDescriptor primary_asset;
	primary_asset.submission_asset_id = kPrimaryResidentAssetId;
	primary_asset.dense_asset_id = 0;
	primary_asset.data = primary_data;
	if (has_primary_data) {
		primary_asset.static_chunks = p_renderer->get_static_chunks();
	}
	assets.push_back(primary_asset);

	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	LocalVector<InstanceAssetRegistration> instance_assets;
	if (director != nullptr) {
		// Stable-superset collection: include every registered asset regardless of any
		// instance's current visibility or shadow-casting state. Visibility/casts_shadow
		// flips therefore never mutate atlas membership and never trigger a full atlas
		// repack via the atlas_generation gate below. The per-instance shadow filter is
		// still applied later by build_instance_buffer_for_renderer when populating the
		// instance buffer rows.
		director->collect_registered_assets_for_renderer(p_renderer, instance_assets);
	}
	std::sort(instance_assets.ptr(), instance_assets.ptr() + instance_assets.size(),
			[](const InstanceAssetRegistration &a, const InstanceAssetRegistration &b) {
				return a.asset_id < b.asset_id;
			});

	uint32_t next_dense_id = 1;
	for (const InstanceAssetRegistration &entry : instance_assets) {
		if (entry.asset_id == 0 || entry.data.is_null()) {
			continue;
		}
		ResidentAssetDescriptor asset;
		asset.submission_asset_id = entry.asset_id;
		asset.dense_asset_id = next_dense_id++;
		asset.data = entry.data;
		assets.push_back(asset);
	}

	// Generation split: atlas_generation hashes only inputs that affect packed atlas content
	// (asset list + per-asset content_revision + primary data + static chunk topology +
	// quantization config). instance_generation hashes everything else (per-instance state,
	// effectors, grading defaults, shadow filter, max_splats). The full early-out below
	// requires both to match the cached source_generation; if only instance_generation
	// changed, we skip the expensive atlas pack/upload and re-run only the cheap
	// per-instance buffer + grading buffer paths.
	uint64_t atlas_generation = 0x6a09e667f3bcc909ULL;
	atlas_generation = _mix_generation(atlas_generation, has_primary_data ? uint64_t(primary_data->get_instance_id()) : 0ULL);
	atlas_generation = _mix_generation(atlas_generation, has_primary_data ? primary_data->get_content_revision() : 0ULL);
	const Ref<GPUCuller> &gpu_culler = p_renderer->get_subsystem_state().gpu_culler;
	atlas_generation = _mix_generation(atlas_generation,
			gpu_culler.is_valid() ? gpu_culler->get_state().static_chunks_revision : 0ULL);
	for (const ResidentAssetDescriptor &asset : assets) {
		atlas_generation = _mix_generation(atlas_generation, asset.submission_asset_id);
		atlas_generation = _mix_generation(atlas_generation, asset.data.is_valid() ? uint64_t(asset.data->get_instance_id()) : 0ULL);
		atlas_generation = _mix_generation(atlas_generation, asset.data.is_valid() ? asset.data->get_content_revision() : 0ULL);
	}
	// Only perturb the atlas hash when the VRAM cap actually differs from the staging
	// ceiling (low-end device budget or an explicit override). On capable GPUs the cap
	// equals the ceiling, so the hash stays byte-identical to pre-#321 builds and there is
	// no one-time repack on deploy. The cap is a stable per-device fixpoint, so once mixed
	// it does not cause per-frame repacks.
	if (effective_atlas_cap_bytes != ResidentAtlasBudget::kResidentStagingCeilingBytes) {
		atlas_generation = _mix_generation(atlas_generation, effective_atlas_cap_bytes);
	}
	// Quantization config changes the PACKED ATLAS CONTENT (80-byte quantized layout +
	// the per-chunk quant params) vs the 144-byte raw layout, so it must perturb the
	// atlas hash — the "quantization config" input the comment above lists. Without this,
	// flipping quantization at runtime (e.g. a quality-tier switch to a quantized tier)
	// leaves atlas_changed false and the pack/upload is skipped, so the toggle is silently
	// ignored until an unrelated content/topology change lands.
	atlas_generation = _mix_generation(atlas_generation, quantize_atlas ? 1ULL : 0ULL);
	if (quantize_atlas) {
		atlas_generation = _mix_generation(atlas_generation, uint64_t(MIN(g_quantization_config.position_bits, GS_QUANTIZED_BITS_MAX)));
		atlas_generation = _mix_generation(atlas_generation, uint64_t(MIN(g_quantization_config.scale_bits, GS_QUANTIZED_BITS_MAX)));
		atlas_generation = _mix_generation(atlas_generation, g_quantization_config.quantize_scales ? 1ULL : 0ULL);
	}

	uint64_t instance_generation = 0xbb67ae8584caa73bULL;
	if (director != nullptr) {
		instance_generation = _mix_generation(instance_generation, director->get_instance_generation_for_renderer(p_renderer));
		instance_generation = _mix_generation(instance_generation, director->get_sphere_effector_generation_for_renderer(p_renderer));
	}
	// Mix the renderer-wide grading-defaults counter so resident direct-data
	// grading rows (rows with no per-instance grading ref in director-less
	// direct-data flows) force a republish when the renderer's default
	// ColorGradingResource is swapped or mutated in place. The streaming
	// orchestrator already consumes this atomic in its fingerprint; the
	// resident publisher must do the same or these grading rows stay stale
	// until an unrelated content/topology change lands.
	instance_generation = _mix_generation(instance_generation,
			p_renderer->get_resource_state().instance_grading_defaults_generation.load(std::memory_order_relaxed));
	instance_generation = _mix_generation(instance_generation, uint64_t(p_renderer->get_performance_settings().max_splats));

	const uint64_t source_generation = _mix_generation(atlas_generation, instance_generation);

	{
		const GaussianSplatRenderer::ResourceState &resource_state = p_renderer->get_resource_state();
		const GaussianRenderPipeline::InstancePipelineBuffers &published_buffers = p_renderer->get_instance_pipeline_buffers();
		auto owner_ok = [&](const RID &p_rid) {
			return !p_rid.is_valid() || p_renderer->get_resource_owner(p_rid, rd) == rd;
		};
		if (p_renderer->get_instance_backend_policy() == GaussianRenderPipeline::InstanceBackendPolicy::RESIDENT &&
				p_renderer->has_instance_pipeline_buffers() &&
				p_renderer->has_instance_asset_remap() &&
				resource_state.instance_pipeline_contract_generation == source_generation &&
				resource_state.instance_pipeline_upload_generation == source_generation &&
				GaussianSplatting::InstancePipelineContract::has_atlas_buffers(published_buffers) &&
				GaussianSplatting::InstancePipelineContract::has_cull_buffers(published_buffers) &&
				GaussianSplatting::InstancePipelineContract::has_sort_buffers(published_buffers) &&
				GaussianSplatting::InstancePipelineContract::has_raster_buffers(published_buffers) &&
				owner_ok(resource_state.instance_visible_chunk_buffer) &&
				owner_ok(resource_state.instance_splat_ref_buffer) &&
				owner_ok(resource_state.instance_counter_buffer) &&
				owner_ok(resource_state.instance_chunk_dispatch_buffer) &&
				owner_ok(resource_state.instance_indirect_count_buffer) &&
				owner_ok(resource_state.instance_count_buffer)) {
			return true;
		}
	}

	LocalVector<InstanceDataGPU> instances;
	// Parallel to `instances`: each instance's FULL 64-bit submission asset identity,
	// the collision-free key into the published remap. Threaded into
	// update_instance_buffer() so two assets whose ObjectIDs collide in the low 32 bits
	// resolve to distinct dense atlas slots instead of aliasing.
	LocalVector<uint64_t> instance_submission_asset_ids;
	// Director "owns" this renderer's instance set when there's a world
	// submission or registered placements for it. In that case an empty `instances` result is
	// intentional — e.g. a shadow-filtered pass that legitimately produced
	// no shadow casters, a named tie-layout refusal, or a frame where every instance was visibility-
	// culled — and we must NOT fabricate a primary identity instance.
	// Doing so would draw the entire submission asset into shadow maps or
	// resurrect culled scenes. The bootstrap below is only for standalone
	// direct-data renderers (tests, tools, editor preview that bind raw
	// `set_gaussian_data()` with no world submission).
	const bool director_owns_instance_set = director != nullptr &&
			(director->has_world_submission_for_renderer(p_renderer) || director->get_instance_count_for_renderer(p_renderer) != 0u);
	if (director != nullptr) {
		director->build_instance_buffer_for_renderer(p_renderer, instances, false, &instance_submission_asset_ids);
	}
	if (instances.is_empty() && has_primary_data && !director_owns_instance_set) {
		InstanceDataGPU bootstrap_instance = {};
		bootstrap_instance.rotation[3] = 1.0f;
		bootstrap_instance.inv_rotation[3] = 1.0f;
		bootstrap_instance.translation_scale[3] = 1.0f;
		bootstrap_instance.params[0] = 1.0f;
		bootstrap_instance.params[1] = 1.0f;
		bootstrap_instance.params[2] = 1.0f;
		bootstrap_instance.wind_params[3] = 1.0f;
		bootstrap_instance.effect_params[0] = 1.0f;
		bootstrap_instance.effect_params[1] = 1.0f;
		bootstrap_instance.ids[0] = kPrimaryResidentAssetId;
		bootstrap_instance.ids[1] = GS_INSTANCE_FLAG_ROTATION_IDENTITY |
				GS_INSTANCE_FLAG_SCALE_IDENTITY |
				GS_INSTANCE_FLAG_TRANSLATION_ZERO;
		// No node states the training mode here, and raw data has no HLOD levels (#1173, #1737).
		if (gs_low_pass::compensates(gs::settings::get_antialiasing_compensation_mode(ProjectSettings::get_singleton()),
					gs_low_pass::TRAINING_UNRECORDED, false)) {
			bootstrap_instance.ids[1] |= GS_INSTANCE_FLAG_ANTIALIASED;
		}
		instances.push_back(bootstrap_instance);
		instance_submission_asset_ids.push_back(uint64_t(kPrimaryResidentAssetId));
	}

	if (instances.is_empty()) {
		if (r_reason) {
			*r_reason = "resident_no_instances";
		}
		p_renderer->clear_instance_pipeline_buffers();
		return false;
	}

	GaussianSplatRenderer::ResourceState &resource_state = p_renderer->get_resource_state();

	// Fast path: when atlas content is unchanged we skip the expensive pack_gaussians_range
	// loop and the four atlas storage-buffer uploads, falling through to the cheap per-instance
	// buffer + grading buffer refresh below. This is what makes per-instance churn (visibility
	// flips, transform tweens on interactables, wind animation, opacity changes, color grading
	// edits) cost ~1ms instead of repacking the whole resident atlas (which used to cost
	// hundreds of ms on dense scenes).
	//
	// Atlas buffer ownership must also match the current RenderingDevice. After a device
	// migration/reset the cached atlas RIDs would still pass the generation check but reference
	// freed resources from the previous device, and the contract would publish dead RIDs. The
	// cull/sort/raster buffers below have their own ensure_owner() remediation; the atlas
	// buffers do not, so we force a full repack here when any atlas RID has been re-owned.
	auto atlas_owner_ok = [&](const RID &p_rid) {
		return !p_rid.is_valid() || p_renderer->get_resource_owner(p_rid, rd) == rd;
	};
	const bool atlas_buffers_owned = atlas_owner_ok(resource_state.resident_atlas_gaussian_buffer) &&
			atlas_owner_ok(resource_state.resident_asset_meta_buffer) &&
			atlas_owner_ok(resource_state.resident_chunk_meta_buffer) &&
			atlas_owner_ok(resource_state.resident_asset_chunk_index_buffer);
	const bool atlas_changed = resource_state.instance_pipeline_atlas_generation != atlas_generation ||
			!p_renderer->has_instance_pipeline_buffers() ||
			!atlas_buffers_owned;

	uint32_t atlas_gaussian_count = 0;
	uint32_t atlas_max_chunk_count_per_asset = 0;
	uint32_t atlas_max_chunk_splats = 0;

	if (atlas_changed) {
		// If the atlas RIDs survived a device migration their cached values still pass the size
		// check inside _upload_typed_storage_buffer(), which would then call buffer_update() on
		// a RID that belongs to the old RenderingDevice. Drop our references to any foreign-
		// owned atlas RIDs first so the upload path recreates them on the current device. We do
		// not call free_owned_resource() because the previous device owns them and is responsible
		// for its own teardown -- mirrors the ensure_owner() pattern used for the cull/sort
		// buffers further down.
		if (!atlas_buffers_owned) {
			auto reset_foreign_atlas_rid = [&](RID &r_buffer, uint32_t &r_size) {
				if (r_buffer.is_valid() && p_renderer->get_resource_owner(r_buffer, rd) != rd) {
					r_buffer = RID();
					r_size = 0;
				}
			};
			reset_foreign_atlas_rid(resource_state.resident_atlas_gaussian_buffer,
					resource_state.resident_atlas_gaussian_buffer_size);
			reset_foreign_atlas_rid(resource_state.resident_asset_meta_buffer,
					resource_state.resident_asset_meta_buffer_size);
			reset_foreign_atlas_rid(resource_state.resident_chunk_meta_buffer,
					resource_state.resident_chunk_meta_buffer_size);
			reset_foreign_atlas_rid(resource_state.resident_asset_chunk_index_buffer,
					resource_state.resident_asset_chunk_index_buffer_size);
		}

		// Estimate the total source size, then decide the clamp plan. A default resident
		// GaussianSplatNode3D has no streaming fallback (resident-only by contract), so an
		// over-budget atlas is THINNED to fit rather than rejected -- rejecting would black-frame
		// the node under the #351 single-route invariant. The thinned atlas is hard-capped at
		// target_keep (<= effective cap <= the 2 GB per-buffer staging limit) by the global budget
		// below, so it always fits the upload regardless of source size. We only reject a source
		// beyond a generous COST ceiling: the slow-path pack loop still scans the whole source
		// once (generation-gated), so an absurdly large single resident asset (use streaming for
		// that) is bounded here.
		ResidentAtlasBudget::SubsetPlan subset_plan;
		{
			static constexpr uint64_t kResidentStagingUploadBytes = uint64_t(2) * 1024 * 1024 * 1024;
			static constexpr uint64_t kMaxResidentClampSourceBytes = uint64_t(4) * kResidentStagingUploadBytes;
			uint64_t total_gaussians = 0;
			for (const ResidentAssetDescriptor &asset : assets) {
				if (asset.data.is_valid()) {
					total_gaussians += uint64_t(asset.data->get_count());
				}
			}
			if (total_gaussians * sizeof(PackedGaussian) > kMaxResidentClampSourceBytes) {
				if (r_reason) {
					*r_reason = "resident_dataset_exceeds_clamp_source_limit";
				}
				// Do NOT clear instance pipeline buffers here — the streaming
				// orchestrator may have already published its own atlas/cull
				// buffers.  Clearing them would force MISSING_CULL_INPUTS on
				// every subsequent frame, preventing the streaming path from
				// ever becoming valid.
				return false;
			}
			// Decide whether the atlas fits the device VRAM budget, and if not, the global keep
			// ratio + target for the importance-ordered subset packed per chunk below. A source
			// above the staging limit clamps down to target_keep <= staging limit and renders
			// reduced instead of black-framing. The packed size drives how many splats fit the
			// cap, so the quantized (80 B) atlas must budget at 80 B — otherwise the clamp
			// over-thins it as if it were 144 B and the quantization VRAM win is thrown away.
			const uint32_t packed_atlas_stride = quantize_atlas
					? uint32_t(sizeof(PackedGaussianQuantized))
					: uint32_t(sizeof(PackedGaussian));
			subset_plan = ResidentAtlasBudget::compute_subset_plan(total_gaussians,
					effective_atlas_cap_bytes, packed_atlas_stride);
		}

		Vector<AssetMetaGPU> asset_meta_cpu;
		asset_meta_cpu.resize(next_dense_id);
		Vector<AssetChunkIndexGPU> asset_chunk_index_cpu;
		Vector<ChunkMetaGPU> chunk_meta_cpu;
		Vector<PackedGaussian> atlas_gaussian_cpu;
		// Parallel quantized atlas + per-chunk bounds, populated only when quantize_atlas.
		// The 144-byte atlas_gaussian_cpu stays empty in that case (and vice-versa); exactly
		// one is uploaded, keeping the non-quantized path byte-identical.
		Vector<PackedGaussianQuantized> atlas_gaussian_quantized_cpu;
		Vector<ChunkQuantizationGPU> quantization_gpu_cpu;

		uint32_t max_chunk_count_per_asset = 0;
		uint32_t max_chunk_splats = 0;
		// Hard global budget for the importance-LOD clamp. The per-chunk thinning below keeps
		// at least one splat from each non-empty chunk for coverage, which can overshoot the
		// device VRAM target on datasets with many tiny chunks; capping the cumulative kept
		// count here guarantees the resident atlas never exceeds the budget (Codex #420).
		// UINT32_MAX == unbounded when the atlas is not being thinned.
		uint32_t resident_remaining_budget = subset_plan.reduced
				? uint32_t(MIN<uint64_t>(subset_plan.target_keep, uint64_t(UINT32_MAX)))
				: UINT32_MAX;

		for (uint32_t asset_index = 0; asset_index < assets.size(); asset_index++) {
			const ResidentAssetDescriptor &asset = assets[asset_index];
			asset_meta_cpu.write[asset.dense_asset_id] = AssetMetaGPU();

			if (asset.data.is_null() || asset.data->get_count() <= 0) {
				continue;
			}

			LocalVector<ResidentChunkDescriptor> chunk_descriptors;
			// #794 review: an allocation failure here must NOT be mistaken for "this
			// asset has no chunks". Continuing past it published a successful contract
			// and cached the source generation, leaving the asset with a valid dense id
			// and no atlas chunks -- invisible, and not retried until its generation
			// changed. Fail the whole publish, matching how this function's other
			// allocation limits behave.
			if (!_append_chunk_descriptors_for_asset(asset, chunk_descriptors)) {
				if (r_reason) {
					*r_reason = "resident_chunk_descriptor_allocation_failed";
				}
				// Deliberately not clearing the instance pipeline buffers, for the same
				// reason as the clamp-source-limit branch above: the streaming
				// orchestrator may already have published its own atlas/cull buffers,
				// and clearing them would force MISSING_CULL_INPUTS every later frame.
				return false;
			}
			if (chunk_descriptors.is_empty()) {
				continue;
			}
#ifdef TESTS_ENABLED
			if (std::function<void()> edit = std::move(resource_state.resident_test_before_chunk_copy)) {
				resource_state.resident_test_before_chunk_copy = nullptr;
				edit();
			}
#endif

			AssetMetaGPU asset_meta = {};
			asset_meta.lod_count = 1;
			asset_meta.sh_degree = asset.data->get_sh_degree();
			asset_meta.flags = gs_pack_asset_gpu_flags(asset.data->get_2d_mode(), _resolve_data_dc_encoding(asset.data));
			const AABB asset_bounds = asset.data->get_aabb();
			const Vector3 asset_center = asset_bounds.get_center();
			const Vector3 asset_half = asset_bounds.size * 0.5f;
			asset_meta.bounds_center_local[0] = asset_center.x;
			asset_meta.bounds_center_local[1] = asset_center.y;
			asset_meta.bounds_center_local[2] = asset_center.z;
			asset_meta.bounds_radius_local = asset_half.length();
			asset_meta.chunk_index_base = asset_chunk_index_cpu.size();
			// chunk_index_count / lod_ranges AND max_chunk_count_per_asset are finalized AFTER
			// the chunk loop: importance thinning under the global budget may drop whole chunks
			// (0 kept), so both the asset's chunk count and the dispatch / auxiliary-buffer sizing
			// must reflect the chunks actually emitted, not chunk_descriptors.size().

			// Give this asset a share of the keep budget proportional to its splat count so a
			// later (e.g. currently visible/casting) asset cannot be starved to zero chunks by
			// an earlier large asset in the stable superset. Visibility-independent, so the atlas
			// stays stable across visibility flips (Codex #420).
			uint32_t asset_remaining_budget = resident_remaining_budget;
			if (subset_plan.reduced) {
				asset_remaining_budget = ResidentAtlasBudget::resident_asset_budget(subset_plan.target_keep,
						uint64_t(asset.data->get_count()), subset_plan.source_count, resident_remaining_budget);
			}
			const uint32_t asset_budget_start = asset_remaining_budget;

			for (uint32_t chunk_index = 0; chunk_index < chunk_descriptors.size(); chunk_index++) {
				const ResidentChunkDescriptor &descriptor = chunk_descriptors[chunk_index];
				LocalVector<Gaussian> gaussian_snapshot;
				LocalVector<Vector3> sh_high_order_snapshot;
				uint32_t sh_first_order = 0;
				uint32_t sh_high_order = 0;
				bool captured = false;
				if (descriptor.source_index_remapped) {
					captured = asset.data->capture_indexed_chunk_snapshot(descriptor.source_indices.ptr(), descriptor.count,
							gaussian_snapshot, sh_high_order_snapshot, sh_first_order, sh_high_order);
				} else {
					captured = asset.data->capture_chunk_snapshot(descriptor.start_idx, descriptor.count,
							gaussian_snapshot, sh_high_order_snapshot, sh_first_order, sh_high_order);
				}
				if (!captured || gaussian_snapshot.size() != descriptor.count) {
					if (r_reason) {
						*r_reason = "resident_chunk_snapshot_failed";
					}
					p_renderer->clear_instance_pipeline_buffers();
					return false;
				}

				const AABB chunk_bounds = descriptor.bounds_of(gaussian_snapshot); // Of the whole chunk, before it is thinned.
				// Importance-ordered LOD: when the atlas is over the VRAM budget, keep the top
				// splats of THIS chunk (by the culler's opacity*scale importance) so every
				// spatial region keeps its most important splats -- preserves coverage on
				// real-scan content while the global budget below bounds the total. Compacts the
				// gaussian payload and its parallel high-order SH block in place, so sh_coeffs is
				// taken AFTER compaction.
				uint32_t chunk_pack_count = descriptor.count;
				if (subset_plan.reduced) {
					chunk_pack_count = ResidentAtlasBudget::compact_chunk_by_importance(
							gaussian_snapshot, sh_high_order_snapshot, sh_high_order,
							subset_plan.keep_ratio, asset_remaining_budget);
					if (chunk_pack_count == 0) {
						// Global VRAM budget exhausted (or this chunk's quota rounded to 0):
						// drop the chunk rather than emit a zero-splat ChunkMeta.
						continue;
					}
				}

				SHCompressionMetrics sh_metrics;
				const Vector3 *sh_coeffs = sh_high_order_snapshot.is_empty() ? nullptr : sh_high_order_snapshot.ptr();
				// #1158: a degree-3 asset loses SH coefficients to the atlas slot count; say so
				// once per asset and layout instead of rendering partial bands silently.
				gs_warn_sh_layout_truncation_once(**asset.data, sh_first_order, sh_high_order, quantize_atlas);
				// atlas_base is the SPLAT index into the atlas buffer (the shader indexes
				// gaussians[atlas_base + i]); it advances by chunk in whichever atlas is active.
				uint32_t atlas_base = 0;
				// quant_id: the global chunk index the shader uses to dereference BOTH the
				// quantization buffer and this chunk's ChunkMeta — it is exactly the position
				// this chunk_meta takes in chunk_meta_cpu.
				const uint32_t quant_id = chunk_meta_cpu.size();

				if (quantize_atlas) {
					if (quant_id > 0xFFFFu) {
						// chunk_id is a uint16 field in PackedGaussianQuantized; an atlas with
						// more than 65535 chunks cannot address its per-chunk bounds. Fail the
						// publish (all-or-nothing) so the caller keeps the legacy path.
						if (r_reason) {
							*r_reason = "resident_quantization_chunk_overflow";
						}
						p_renderer->clear_instance_pipeline_buffers();
						return false;
					}
					// Per-chunk bounds MUST be computed on the THINNED snapshot (the exact splats
					// uploaded), not descriptor.count, or the shader would dequantize against
					// bounds that don't match the stored positions.
					// Scale quantization is MANDATORY here: the 80-byte layout has no unquantized
					// scale field, and the shader substitutes scale=vec3(1.0) when scale_bits==0
					// (which renders every splat as a unit blob). g_quantization_config.quantize_scales
					// only chooses the bit depth story for callers that CAN fall back to FP32 scale;
					// the resident quantized atlas cannot, so scales are always quantized.
					// Clamp to the uint16 slot width: position_bits is project-settable up to 24,
					// which the 80-byte layout cannot store (see GS_QUANTIZED_BITS_MAX). The
					// clamped value flows into ChunkQuantizationGPU.position_bits too, so CPU
					// packing and GPU dequantization agree.
					const uint32_t q_position_bits = MIN(g_quantization_config.position_bits, GS_QUANTIZED_BITS_MAX);
					const uint32_t q_scale_bits = MIN(g_quantization_config.scale_bits, GS_QUANTIZED_BITS_MAX);
					ChunkQuantizationInfo chunk_quant;
					chunk_quant.compute_from_gaussians(gaussian_snapshot, 0, chunk_pack_count,
							q_position_bits, q_scale_bits,
							/*quantize_scale=*/true);

					atlas_base = atlas_gaussian_quantized_cpu.size();
					const int prev_size = atlas_gaussian_quantized_cpu.size();
					if (atlas_gaussian_quantized_cpu.resize(prev_size + int(chunk_pack_count)) != OK) {
						if (r_reason) {
							*r_reason = "resident_quantized_atlas_alloc_failed";
						}
						p_renderer->clear_instance_pipeline_buffers();
						return false;
					}
					pack_gaussians_range_quantized(gaussian_snapshot, 0, chunk_pack_count,
							chunk_quant, uint16_t(quant_id),
							atlas_gaussian_quantized_cpu.ptrw() + prev_size, sh_metrics, sh_coeffs,
							sh_first_order, sh_high_order);

					ChunkQuantizationGPU quant_gpu = {};
					quant_gpu.position_min[0] = chunk_quant.position_min.x;
					quant_gpu.position_min[1] = chunk_quant.position_min.y;
					quant_gpu.position_min[2] = chunk_quant.position_min.z;
					quant_gpu.position_bits = chunk_quant.position_bits;
					quant_gpu.position_range[0] = chunk_quant.position_range.x;
					quant_gpu.position_range[1] = chunk_quant.position_range.y;
					quant_gpu.position_range[2] = chunk_quant.position_range.z;
					quant_gpu.scale_bits = chunk_quant.scales_quantized ? chunk_quant.scale_bits : 0u;
					quant_gpu.scale_min[0] = chunk_quant.scale_min.x;
					quant_gpu.scale_min[1] = chunk_quant.scale_min.y;
					quant_gpu.scale_min[2] = chunk_quant.scale_min.z;
					quant_gpu.start_index = atlas_base;
					quant_gpu.scale_range[0] = chunk_quant.scale_range.x;
					quant_gpu.scale_range[1] = chunk_quant.scale_range.y;
					quant_gpu.scale_range[2] = chunk_quant.scale_range.z;
					quant_gpu.count = chunk_pack_count;
					quantization_gpu_cpu.push_back(quant_gpu);
				} else {
					Vector<PackedGaussian> packed_chunk;
					// #787: abort the publish if the chunk could not be packed. Continuing would
					// append zero records while chunk_meta.splat_count below still reports
					// chunk_pack_count, publishing atlas metadata that points at splats which
					// were never written. Mirrors the quantized branch's alloc-failure handling.
					if (!pack_gaussians_range(gaussian_snapshot, 0, chunk_pack_count, packed_chunk, sh_metrics, sh_coeffs,
								sh_first_order, sh_high_order) ||
							(uint32_t)packed_chunk.size() != chunk_pack_count) {
						if (r_reason) {
							*r_reason = "resident_atlas_pack_failed";
						}
						// Drop the previously published contract like every other failure path
						// in this function does. Leaving it live keeps has_instance_pipeline_-
						// buffers() true and the old atlas/cull/sort RIDs allocated while the
						// new contract is rejected, so later frames retry the same pack against
						// the same memory pressure that just failed.
						p_renderer->clear_instance_pipeline_buffers();
						return false;
					}

					atlas_base = atlas_gaussian_cpu.size();
					for (int i = 0; i < packed_chunk.size(); i++) {
						atlas_gaussian_cpu.push_back(packed_chunk[i]);
					}
				}

				ChunkMetaGPU chunk_meta = {};
				chunk_meta.atlas_base = atlas_base;
				chunk_meta.splat_count = chunk_pack_count;
				// Per-chunk quantization: quant_base is the chunk's index into the quantization
				// buffer (== quant_id == this chunk's ChunkMeta index); the shader reads
				// quantization_buffer.chunks[quant_base]. quant_count is 1 (one bounds set/chunk).
				chunk_meta.quant_base = quantize_atlas ? quant_id : 0u;
				chunk_meta.quant_count = quantize_atlas ? 1u : 0u;
				const Vector3 chunk_center = chunk_bounds.get_center();
				const Vector3 chunk_half = chunk_bounds.size * 0.5f;
				chunk_meta.bounds_center_local[0] = chunk_center.x;
				chunk_meta.bounds_center_local[1] = chunk_center.y;
				chunk_meta.bounds_center_local[2] = chunk_center.z;
				chunk_meta.bounds_radius_local = chunk_half.length();
				chunk_meta.asset_id = asset.dense_asset_id;
				chunk_meta.lod_level = 0;
				chunk_meta.flags = asset_meta.flags;
				chunk_meta.sh_limit = CLAMP(asset.data->get_sh_degree(), 0u, 4u);
                chunk_meta.reserved_node_y = chunk_index;
                chunk_meta.reserved_node_z = gs_splat_identity::world_local_bits(gs_chunk::CHUNK_SIZE);
				chunk_meta_cpu.push_back(chunk_meta);

				AssetChunkIndexGPU chunk_index_gpu = {};
				chunk_index_gpu.chunk_id = chunk_meta_cpu.size() - 1;
				asset_chunk_index_cpu.push_back(chunk_index_gpu);
				max_chunk_splats = MAX(max_chunk_splats, chunk_pack_count);
			}

			// Return this asset's unspent budget to the global pool so later assets can use it.
			if (subset_plan.reduced) {
				resident_remaining_budget -= (asset_budget_start - asset_remaining_budget);
			}

			// Finalize the asset's chunk-index range from the chunks actually emitted (some may
			// have been dropped to 0 splats by the importance-LOD budget above), and size
			// Stage-A dispatch + the visible-chunk/splat-ref/sort buffers from that emitted count
			// so the clamp shrinks the auxiliary buffers too, not just the atlas (Codex #420).
			asset_meta.chunk_index_count = asset_chunk_index_cpu.size() - asset_meta.chunk_index_base;
			asset_meta.lod_ranges[0].base = asset_meta.chunk_index_base;
			asset_meta.lod_ranges[0].count = asset_meta.chunk_index_count;
			max_chunk_count_per_asset = MAX<uint32_t>(max_chunk_count_per_asset, asset_meta.chunk_index_count);
			asset_meta_cpu.write[asset.dense_asset_id] = asset_meta;
		}

		const uint32_t atlas_splat_total = quantize_atlas
				? uint32_t(atlas_gaussian_quantized_cpu.size())
				: uint32_t(atlas_gaussian_cpu.size());
		if (atlas_splat_total == 0) {
			if (r_reason) {
				*r_reason = "resident_atlas_empty";
			}
			p_renderer->clear_instance_pipeline_buffers();
			return false;
		}

		// Atlas gaussian buffer: exactly one of the two layouts is uploaded. The quantized
		// path also uploads the per-chunk bounds buffer the shader dereferences by quant_id.
		bool atlas_upload_ok = quantize_atlas
				? _upload_typed_storage_buffer(p_renderer, rd, resource_state.resident_atlas_gaussian_buffer,
						resource_state.resident_atlas_gaussian_buffer_size, "GS_ResidentAtlasGaussians", atlas_gaussian_quantized_cpu)
				: _upload_typed_storage_buffer(p_renderer, rd, resource_state.resident_atlas_gaussian_buffer,
						resource_state.resident_atlas_gaussian_buffer_size, "GS_ResidentAtlasGaussians", atlas_gaussian_cpu);
		if (!atlas_upload_ok ||
				!_upload_typed_storage_buffer(p_renderer, rd, resource_state.resident_asset_meta_buffer,
					resource_state.resident_asset_meta_buffer_size, "GS_ResidentAssetMeta", asset_meta_cpu) ||
				!_upload_typed_storage_buffer(p_renderer, rd, resource_state.resident_chunk_meta_buffer,
					resource_state.resident_chunk_meta_buffer_size, "GS_ResidentChunkMeta", chunk_meta_cpu) ||
				!_upload_typed_storage_buffer(p_renderer, rd, resource_state.resident_asset_chunk_index_buffer,
					resource_state.resident_asset_chunk_index_buffer_size, "GS_ResidentAssetChunkIndex", asset_chunk_index_cpu)) {
			if (r_reason) {
				*r_reason = "resident_dataset_upload_failed";
			}
			p_renderer->clear_instance_pipeline_buffers();
			return false;
		}
		if (quantize_atlas) {
			if (!_upload_typed_storage_buffer(p_renderer, rd, resource_state.resident_quantization_buffer,
						resource_state.resident_quantization_buffer_size, "GS_ResidentQuantization", quantization_gpu_cpu)) {
				if (r_reason) {
					*r_reason = "resident_quantization_upload_failed";
				}
				p_renderer->clear_instance_pipeline_buffers();
				return false;
			}
		} else {
			// Release any stale quantization buffer from a previous quantized publish so the
			// non-quantized contract carries no dangling per-chunk bounds.
			p_renderer->free_owned_resource(rd, resource_state.resident_quantization_buffer);
			resource_state.resident_quantization_buffer_size = 0;
		}

		atlas_gaussian_count = atlas_splat_total;
		atlas_max_chunk_count_per_asset = max_chunk_count_per_asset;
		atlas_max_chunk_splats = max_chunk_splats;

		// Cache derived sizes so the next instance-only update can re-publish the contract
		// without re-running the pack loop.
		resource_state.resident_atlas_gaussian_count = atlas_gaussian_count;
		resource_state.resident_dispatch_chunk_count = atlas_max_chunk_count_per_asset;
		resource_state.resident_max_chunk_splats = atlas_max_chunk_splats;
		resource_state.resident_atlas_pack_count++;
		// VRAM-budget LOD clamp telemetry (observable; never a silent drop). Cached so the
		// fast instance-only path re-surfaces the same values; the packed count is
		// resident_atlas_gaussian_count above.
		resource_state.resident_atlas_reduced = subset_plan.reduced;
		resource_state.resident_atlas_source_count = uint32_t(subset_plan.source_count);
		resource_state.resident_atlas_keep_ratio = subset_plan.reduced ? float(subset_plan.keep_ratio) : 1.0f;
		if (subset_plan.reduced) {
			WARN_PRINT_ONCE(vformat("[ResidentContract] Atlas exceeds the resident VRAM budget; thinned by "
					"importance to fit: %d -> %d splats (keep_ratio=%.3f, cap=%d MB). Reduce the asset's splat "
					"count or render it via GaussianSplatWorld3D streaming for full density.",
					int(subset_plan.source_count), int(atlas_gaussian_count), subset_plan.keep_ratio,
					int(subset_plan.cap_bytes >> 20)));
		}
	} else {
		// Atlas unchanged. Reuse the cached size metrics from the last slow-path publish.
		// Atlas storage buffers (resident_atlas_gaussian_buffer etc.) keep their current
		// contents and RIDs.
		atlas_gaussian_count = resource_state.resident_atlas_gaussian_count;
		atlas_max_chunk_count_per_asset = resource_state.resident_dispatch_chunk_count;
		atlas_max_chunk_splats = resource_state.resident_max_chunk_splats;
	}

	const uint32_t instance_count = instances.size();
	GaussianRenderPipeline::InstancePipelineBuffers buffers;
	buffers.atlas_gaussian_buffer = resource_state.resident_atlas_gaussian_buffer;
	buffers.atlas_gaussian_count = atlas_gaussian_count;
	buffers.asset_meta_buffer = resource_state.resident_asset_meta_buffer;
	buffers.chunk_meta_buffer = resource_state.resident_chunk_meta_buffer;
	buffers.asset_chunk_index_buffer = resource_state.resident_asset_chunk_index_buffer;
	// Derive from the resource-state buffer so the cached instance-only re-publish path
	// (which skips the pack loop) restores the quantized contract too: a quantized publish
	// leaves resident_quantization_buffer valid; a non-quantized one frees it.
	buffers.quantization_required = resource_state.resident_quantization_buffer.is_valid();
	buffers.quantization_buffer = resource_state.resident_quantization_buffer;
	buffers.dispatch_chunk_count = MAX<uint32_t>(1u, atlas_max_chunk_count_per_asset);
	buffers.max_chunk_splats = MAX<uint32_t>(1u, atlas_max_chunk_splats);

	uint64_t max_visible_splats_u64 = atlas_gaussian_count;
	const int configured_max_splats = p_renderer->get_performance_settings().max_splats;
	if (configured_max_splats > 0) {
		max_visible_splats_u64 = MIN<uint64_t>(max_visible_splats_u64, uint64_t(configured_max_splats));
	}
	const uint64_t instance_requirement = uint64_t(instance_count) * uint64_t(buffers.dispatch_chunk_count) *
			uint64_t(buffers.max_chunk_splats);
	max_visible_splats_u64 = MAX<uint64_t>(max_visible_splats_u64, instance_requirement);
	const uint64_t sort_cap = g_gpu_sorting_config.max_sort_elements > 0
			? uint64_t(g_gpu_sorting_config.max_sort_elements)
			: uint64_t(UINT32_MAX);
	buffers.max_visible_splats = uint32_t(MIN<uint64_t>(max_visible_splats_u64, sort_cap));
	uint64_t max_visible_chunks_u64 = uint64_t(instance_count) * uint64_t(buffers.dispatch_chunk_count);
	buffers.max_visible_chunks = uint32_t(MIN<uint64_t>(max_visible_chunks_u64,
			uint64_t(MAX<uint32_t>(1u, buffers.max_visible_splats))));

	auto ensure_owner = [&](RID &r_buffer, uint32_t *r_capacity) {
		if (r_buffer.is_valid() && p_renderer->get_resource_owner(r_buffer, rd) != rd) {
			p_renderer->free_owned_resource(rd, r_buffer);
			if (r_capacity != nullptr) {
				*r_capacity = 0;
			}
		}
	};
	ensure_owner(resource_state.instance_visible_chunk_buffer, &resource_state.instance_visible_chunk_capacity);
	ensure_owner(resource_state.instance_splat_ref_buffer, &resource_state.instance_splat_ref_capacity);
	ensure_owner(resource_state.instance_counter_buffer, nullptr);
	ensure_owner(resource_state.instance_chunk_dispatch_buffer, nullptr);
	ensure_owner(resource_state.instance_indirect_count_buffer, nullptr);
	ensure_owner(resource_state.instance_count_buffer, nullptr);

	if (!resource_state.instance_visible_chunk_buffer.is_valid() ||
			resource_state.instance_visible_chunk_capacity < buffers.max_visible_chunks) {
		p_renderer->free_owned_resource(rd, resource_state.instance_visible_chunk_buffer);
		const uint32_t buffer_size = MAX<uint32_t>(1u, buffers.max_visible_chunks) * sizeof(VisibleChunkRefGPU);
		resource_state.instance_visible_chunk_buffer = rd->storage_buffer_create(buffer_size);
		if (!resource_state.instance_visible_chunk_buffer.is_valid()) {
			if (r_reason) {
				*r_reason = "resident_visible_chunk_buffer_failed";
			}
			p_renderer->clear_instance_pipeline_buffers();
			return false;
		}
		rd->set_resource_name(resource_state.instance_visible_chunk_buffer, "GS_InstanceVisibleChunks");
		p_renderer->track_resource_owner(resource_state.instance_visible_chunk_buffer, rd);
		resource_state.instance_visible_chunk_capacity = MAX<uint32_t>(1u, buffers.max_visible_chunks);
	}
	buffers.visible_chunk_buffer = resource_state.instance_visible_chunk_buffer;

	if (!resource_state.instance_splat_ref_buffer.is_valid() ||
			resource_state.instance_splat_ref_capacity < buffers.max_visible_splats) {
		p_renderer->free_owned_resource(rd, resource_state.instance_splat_ref_buffer);
		const uint32_t buffer_size = MAX<uint32_t>(1u, buffers.max_visible_splats) * sizeof(SplatRefGPU);
		resource_state.instance_splat_ref_buffer = rd->storage_buffer_create(buffer_size);
		if (!resource_state.instance_splat_ref_buffer.is_valid()) {
			if (r_reason) {
				*r_reason = "resident_splat_ref_buffer_failed";
			}
			p_renderer->clear_instance_pipeline_buffers();
			return false;
		}
		rd->set_resource_name(resource_state.instance_splat_ref_buffer, "GS_InstanceSplatRefs");
		p_renderer->track_resource_owner(resource_state.instance_splat_ref_buffer, rd);
		resource_state.instance_splat_ref_capacity = MAX<uint32_t>(1u, buffers.max_visible_splats);
	}
	buffers.splat_ref_buffer = resource_state.instance_splat_ref_buffer;

	if (!resource_state.instance_counter_buffer.is_valid()) {
		// 3 uints: [0]=visible_chunk_count, [1]=overflowed_chunks, [2]=frustum_culled_chunks
		// (M0 telemetry; written only by frustum_cull.glsl, survives the Stage-B counter reuse).
		resource_state.instance_counter_buffer = rd->storage_buffer_create(sizeof(uint32_t) * 3);
		if (!resource_state.instance_counter_buffer.is_valid()) {
			if (r_reason) {
				*r_reason = "resident_counter_buffer_failed";
			}
			p_renderer->clear_instance_pipeline_buffers();
			return false;
		}
		rd->set_resource_name(resource_state.instance_counter_buffer, "GS_InstanceCounters");
		p_renderer->track_resource_owner(resource_state.instance_counter_buffer, rd);
	}
	buffers.counter_buffer = resource_state.instance_counter_buffer;

	if (!resource_state.instance_chunk_dispatch_buffer.is_valid()) {
		resource_state.instance_chunk_dispatch_buffer = rd->storage_buffer_create(
				sizeof(uint32_t) * 3, Vector<uint8_t>(), RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
		if (!resource_state.instance_chunk_dispatch_buffer.is_valid()) {
			if (r_reason) {
				*r_reason = "resident_chunk_dispatch_buffer_failed";
			}
			p_renderer->clear_instance_pipeline_buffers();
			return false;
		}
		rd->set_resource_name(resource_state.instance_chunk_dispatch_buffer, "GS_InstanceChunkDispatch");
		p_renderer->track_resource_owner(resource_state.instance_chunk_dispatch_buffer, rd);
	}
	buffers.chunk_dispatch_buffer = resource_state.instance_chunk_dispatch_buffer;

	if (!resource_state.instance_indirect_count_buffer.is_valid()) {
		resource_state.instance_indirect_count_buffer = rd->storage_buffer_create(
				sizeof(GaussianSplatting::IndirectDispatchLayout), Vector<uint8_t>(),
				RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
		if (!resource_state.instance_indirect_count_buffer.is_valid()) {
			if (r_reason) {
				*r_reason = "resident_indirect_count_buffer_failed";
			}
			p_renderer->clear_instance_pipeline_buffers();
			return false;
		}
		rd->set_resource_name(resource_state.instance_indirect_count_buffer, "GS_InstanceIndirectCount");
		p_renderer->track_resource_owner(resource_state.instance_indirect_count_buffer, rd);
	}
	buffers.indirect_count_buffer = resource_state.instance_indirect_count_buffer;

	if (!resource_state.instance_count_buffer.is_valid()) {
		// Zero-init: the instance-count clamp accumulates a STICKY overflow_flag
		// (C4b/G4, Channel B), so the buffer must start clean and never accumulate
		// onto uninitialized memory.
		Vector<uint8_t> instance_count_init;
		instance_count_init.resize(sizeof(GaussianSplatting::IndirectDispatchLayout));
		instance_count_init.fill(0);
		resource_state.instance_count_buffer = rd->storage_buffer_create(
				instance_count_init.size(), instance_count_init);
		if (!resource_state.instance_count_buffer.is_valid()) {
			if (r_reason) {
				*r_reason = "resident_instance_count_buffer_failed";
			}
			p_renderer->clear_instance_pipeline_buffers();
			return false;
		}
		rd->set_resource_name(resource_state.instance_count_buffer, "GS_InstanceCount");
		p_renderer->track_resource_owner(resource_state.instance_count_buffer, rd);
	}
	buffers.instance_count_buffer = resource_state.instance_count_buffer;

	// Forward the persistent
	// per-renderer instance_grading_buffer RID through the local `buffers`
	// snapshot so it survives publish_instance_pipeline_contract() below. The
	// subsequent update_instance_grading_buffer() call (~line 687) refreshes
	// the GPU contents; this line ensures the RID itself lands in
	// instance_pipeline_buffers even on paths that hit clear-then-republish
	// sequences, so first_raster_violation() doesn't read a stale RID() in
	// the gap before update_instance_grading_buffer() runs.
	buffers.instance_grading_buffer = resource_state.instance_grading_buffer;

	Ref<GPUSortingPipeline> sorting_pipeline = p_renderer->get_subsystem_state().sorting_pipeline;
	if (sorting_pipeline.is_null()) {
		if (r_reason) {
			*r_reason = "resident_sorting_pipeline_unavailable";
		}
		p_renderer->clear_instance_pipeline_buffers();
		return false;
	}
	const uint32_t required_sort_capacity = MAX<uint32_t>(1u, buffers.max_visible_splats);
	if (required_sort_capacity > sorting_pipeline->get_max_elements()) {
		sorting_pipeline->rebuild_sorter(required_sort_capacity);
	}
	sorting_pipeline->ensure_buffers(required_sort_capacity);
	const SortBufferHandles sort_handles = sorting_pipeline->get_buffer_handles();
	if (!sort_handles.valid) {
		if (r_reason) {
			*r_reason = "resident_sort_buffers_unavailable";
		}
		p_renderer->clear_instance_pipeline_buffers();
		return false;
	}
	buffers.sort_key_buffer = sort_handles.keys_buffer;
	buffers.sort_value_buffer = sort_handles.indices_buffer;
	if (sort_handles.capacity > 0 && buffers.max_visible_splats > sort_handles.capacity) {
		buffers.max_visible_splats = sort_handles.capacity;
		buffers.max_visible_chunks = MIN<uint32_t>(buffers.max_visible_chunks, buffers.max_visible_splats);
	}

	GaussianRenderPipeline::PublishedInstanceAssetRemap remap;
	remap.asset_to_dense_id.insert(kPrimaryResidentAssetId, 0u);
	for (const ResidentAssetDescriptor &asset : assets) {
		remap.asset_to_dense_id.insert(asset.submission_asset_id, asset.dense_asset_id);
	}
	remap.generation = source_generation == 0 ? 1u : source_generation;
	remap.valid = true;

	p_renderer->publish_instance_pipeline_contract(buffers, remap,
			GaussianRenderPipeline::InstanceBackendPolicy::RESIDENT, source_generation, "atlas_emulation");
	resource_state.instance_pipeline_contract_generation = source_generation;
	resource_state.instance_pipeline_atlas_generation = atlas_generation;
	resource_state.instance_pipeline_content_generation = source_generation;
	resource_state.instance_pipeline_contract_fingerprint = 0;
	resource_state.instance_pipeline_upload_generation = source_generation;
	resource_state.instance_pipeline_upload_fingerprint = 0;

	if (!p_renderer->update_instance_buffer(instances, remap, &instance_submission_asset_ids)) {
		if (r_reason) {
			*r_reason = "resident_instance_upload_failed";
		}
		p_renderer->clear_instance_pipeline_buffers();
		return false;
	}

	// Upload per-instance color grading. Walks the same director instance list so rows
	// line up 1:1 with SplatRefGPU.instance_id. Must run whenever instance_buffer is
	// re-uploaded because the instance list may have changed rows.
	{
		LocalVector<InstanceGradingGPU> gradings;
		if (director != nullptr) {
			director->build_instance_grading_buffer_for_renderer(p_renderer, gradings);
		}
		if (gradings.is_empty() && !instances.is_empty()) {
			// If director records are absent but the resident direct-data path
			// injected a bootstrap instance above, seed grading rows from the
			// renderer-wide color_grading so direct-data / worldless renderers
			// keep their grading on this path instead of being forced to neutral.
			const Ref<ColorGradingResource> renderer_default = p_renderer->get_color_grading();
			gradings.resize(instances.size());
			for (uint32_t i = 0; i < gradings.size(); ++i) {
				GaussianSplatSceneDirector::fill_instance_grading_entry(renderer_default, gradings[i]);
			}
		}
		// Contract: the grading buffer MUST have the same row count as the
		// instance buffer. Shader indexing (instance_buffer.instances[splat_ref.instance_id]
		// and instance_grading_buffer.gradings[splat_ref.instance_id]) relies on 1:1
		// parity. If the filter logic ever drifts between the two director build
		// steps, early-fail here instead of uploading a short buffer the shader
		// would then read past end-of-array.
		if (gradings.size() != instances.size()) {
			ERR_PRINT_ONCE(vformat(
					"[ResidentContract] grading buffer row count (%d) does not match instance buffer row count (%d). "
					"build_instance_grading_buffer_for_renderer and build_instance_buffer_for_renderer must apply identical filters.",
					int(gradings.size()), int(instances.size())));
			if (r_reason) {
				*r_reason = "resident_grading_instance_row_mismatch";
			}
			p_renderer->clear_instance_pipeline_buffers();
			return false;
		}
		if (!p_renderer->update_instance_grading_buffer(gradings)) {
			if (r_reason) {
				*r_reason = "resident_grading_upload_failed";
			}
			p_renderer->clear_instance_pipeline_buffers();
			return false;
		}
	}

	const GaussianRenderPipeline::InstancePipelineBuffers &published_buffers = p_renderer->get_instance_pipeline_buffers();
	InvariantViolationReason violation_reason = InvariantViolationReason::NONE;
	if (!GaussianSplatting::InstancePipelineContract::has_atlas_buffers(published_buffers)) {
		violation_reason = GaussianSplatting::InstancePipelineContract::first_atlas_violation(published_buffers);
	} else if (!GaussianSplatting::InstancePipelineContract::has_cull_buffers(published_buffers)) {
		violation_reason = GaussianSplatting::InstancePipelineContract::first_cull_violation(published_buffers);
	} else if (!GaussianSplatting::InstancePipelineContract::has_sort_buffers(published_buffers)) {
		violation_reason = GaussianSplatting::InstancePipelineContract::first_sort_violation(published_buffers);
	} else if (!GaussianSplatting::InstancePipelineContract::has_raster_buffers(published_buffers)) {
		violation_reason = GaussianSplatting::InstancePipelineContract::first_raster_violation(published_buffers);
	}
	if (violation_reason != InvariantViolationReason::NONE) {
		if (r_reason) {
			*r_reason = GaussianSplatting::InstancePipelineContract::get_violation_reason_name(violation_reason);
		}
		p_renderer->clear_instance_pipeline_buffers();
		return false;
	}

	return true;
}

} // namespace ResidentInstanceContractPublisher

namespace {
using HlodBundle = GaussianRenderFacadeState::HlodBundle;

// `p_atlas_records` != 0 sizes the atlas for a streamed bundle (node streaming, package D): the atlas holds that
// many splat records, not the whole tree. 0 keeps the whole-tree layout. `p_rows` instance rows (row 0 is the world);
// the ledger itself is gs_hlod_bundle::bundle_bytes (CPU-tested; p_rows == 1 is the single-row ledger exactly). PR1b:
// `p_region` adds the packed node assets (an empty region adds nothing).
// The world part (P0, the world cut) of a bundle. The P0-absent mode (ADR one-route section 12.7, PR-1;
// renderer/hlod_objects_only.h) has no snapshot: zero world nodes and records, and the bundles are identified by the
// renderer's objects-only serial instead of the snapshot's object id. Every bundle helper reads the world through this.
struct HlodWorld {
    const GaussianSplatHlodRuntimeData *data = nullptr; // Null: P0 absent.
    uint64_t generation = 0;
    static HlodWorld of(const Ref<GaussianSplatHlodRuntimeData> &p_data) {
        HlodWorld world;
        world.data = p_data.ptr();
        world.generation = p_data.is_valid() ? uint64_t(p_data->get_instance_id()) : 0u;
        return world;
    }
    static HlodWorld absent(uint64_t p_generation) {
        HlodWorld world;
        world.generation = p_generation;
        return world;
    }
    // The prepared bundle's world: its snapshot, or the objects-only identity.
    static HlodWorld prepared(const GaussianRenderFacadeState::ResourceState &p_state) {
        return p_state.hlod_objects_only ? absent(p_state.hlod_objects_only_generation) : of(p_state.hlod_prepared_snapshot);
    }
    bool present() const { return data != nullptr; }
    uint32_t nodes() const { return data ? uint32_t(data->nodes.size()) : 0u; }
    uint32_t leaves() const { return data ? data->leaf_count : 0u; }
    uint32_t parents() const { return data ? data->parent_count : 0u; }
    bool paged() const { return data && data->is_paged(); }
    bool has_edits() const { return data && data->has_edits(); }
};

uint32_t hlod_max_pages_per_node(const HlodWorld &p_world) {
    uint32_t max_splats = gs_hlod::kMaxNodeSplats;
    if (p_world.data) {
        for (const auto &node : p_world.data->nodes) { max_splats = MAX(max_splats, node.topology.payload_count); }
    }
    return uint32_t((uint64_t(max_splats) + GaussianSplatHlodRuntimeData::DEFAULT_PAGE_SPLATS - 1u) / GaussianSplatHlodRuntimeData::DEFAULT_PAGE_SPLATS);
}
uint32_t hlod_max_pages_per_node(const GaussianSplatHlodRuntimeData &p_data) {
    HlodWorld world;
    world.data = &p_data;
    return hlod_max_pages_per_node(world);
}

// Whether a pool priced with these classes still holds the splat reserve beside the coarsest cut and the object tail.
bool hlod_pool_keeps_reserve(const GaussianRenderFacadeState::ResourceState &p_state, const GaussianSplatHlodRuntimeData &p_data,
        const gs_hlod_budget::Classes &p_classes, uint64_t p_stride, uint32_t p_node_pages) {
    return gs_hlod_budget::pool_holds_splat_reserve(p_classes, p_stride, HlodNodeStreamer::Config().page_splats,
            (uint64_t(p_node_pages) + 1u) * sizeof(uint32_t), hlod_coarsest_pages(p_state, p_data),
            gs::settings::get_uint(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/hlod/object_tail_reservation_percent", 10u));
}

uint64_t hlod_page_table_bytes(const HlodWorld &p_world, uint32_t p_atlas_records) {
    return MAX(uint64_t(1), uint64_t(p_atlas_records) / GaussianSplatHlodRuntimeData::DEFAULT_PAGE_SPLATS *
                    hlod_max_pages_per_node(p_world)) * sizeof(uint32_t);
}
uint64_t hlod_page_table_bytes(const GaussianSplatHlodRuntimeData &p_data, uint32_t p_atlas_records) {
    HlodWorld world;
    world.data = &p_data;
    return hlod_page_table_bytes(world, p_atlas_records);
}

uint64_t hlod_page_owner_bytes(uint32_t p_atlas_records) {
    return MAX(uint64_t(1), uint64_t(p_atlas_records) / GaussianSplatHlodRuntimeData::DEFAULT_PAGE_SPLATS) * sizeof(uint32_t);
}

uint64_t hlod_bundle_bytes(const HlodWorld &p_world, bool p_relative, bool p_quantized, uint32_t p_capacity,
        uint32_t p_rows, const gs_hlod_bundle::InstanceRegion &p_region, uint32_t p_atlas_records = 0) {
    const uint64_t records = p_atlas_records ? uint64_t(p_atlas_records) : uint64_t(p_world.leaves()) + (p_relative ? p_world.parents() : 0);
    return gs_hlod_bundle::bundle_bytes(p_world.nodes(), records, p_relative, p_quantized, p_capacity, p_rows, p_region) +
            (p_relative ? hlod_page_table_bytes(p_world, p_atlas_records) + hlod_page_owner_bytes(p_atlas_records) : 0u);
}
uint64_t hlod_bundle_bytes(const GaussianSplatHlodRuntimeData &p_data, bool p_relative, bool p_quantized, uint32_t p_capacity,
        uint32_t p_rows, const gs_hlod_bundle::InstanceRegion &p_region, uint32_t p_atlas_records = 0) {
    HlodWorld world;
    world.data = &p_data;
    return hlod_bundle_bytes(world, p_relative, p_quantized, p_capacity, p_rows, p_region, p_atlas_records);
}

// The smallest streamed pool of this world with these rows and objects (hlod_root_fits_beside): the coarsest cut's pages, the bundle's
// tables and the per-record scratch, without the fixed scratch. Noted where the region's contract changes: by a streamed attempt
// and by the refresh in place.
void hlod_note_root_pool(GaussianRenderFacadeState::ResourceState &r_state, const GaussianSplatHlodRuntimeData &p_data, bool p_quantized, uint32_t p_capacity,
        uint32_t p_rows, const gs_hlod_bundle::InstanceRegion &p_region) {
    static constexpr uint64_t PAGE = GaussianSplatHlodRuntimeData::DEFAULT_PAGE_SPLATS;
    const uint64_t stride = p_quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
    const uint64_t root_records = hlod_coarsest_pages(r_state, p_data) * PAGE;
    uint64_t scratch_fixed = 0, scratch_per_record = 0;
    TileRenderer::get_hlod_scratch_reservation(p_capacity, scratch_fixed, scratch_per_record);
    r_state.hlod_root_pool_world = uint64_t(p_data.get_instance_id());
    r_state.hlod_root_pool_capacity = p_capacity;
    const uint64_t object_records = p_region.drawn_records();
    r_state.hlod_root_pool_atlas_bytes = (root_records + object_records) * stride;
    // The reserved tail is optional: the smallest pool holds the drawn objects' records only.
    r_state.hlod_root_pool_bytes = hlod_bundle_bytes(p_data, true, p_quantized, p_capacity, p_rows, p_region, uint32_t(root_records)) -
            (MAX(p_region.records, p_region.reserved_records) - object_records) * stride + (root_records + object_records) * scratch_per_record;
}

// PR1b: the node assets of an HLOD bundle, packed once on the CPU (region-local addresses) and placed after the world by
// hlod_build_bundle(). Positions are asset-local in both bundles (the relative frame takes T - camera per draw, the
// canonical frame the row's T), so the same records serve the canonical and the relative bundle.
struct HlodInstancePayload {
    gs_hlod_bundle::InstanceRegion region;
    Vector<PackedGaussian> raw;
    Vector<PackedGaussianQuantized> quantized;
    LocalVector<ChunkMetaGPU> chunk_meta; // atlas_base region-local; quant_base already node_count + chunk.
    LocalVector<ChunkQuantizationGPU> quantization; // start_index region-local.
    LocalVector<AssetMetaGPU> asset_meta; // One per region asset; chunk_index_base region-local.
    // #2048: with splats taken over from the bundle before, raw/quantized hold the new ones alone, from record first_new on.
    struct Move {
        uint64_t from = 0, to = 0, count = 0;
    };
    LocalVector<Move> moves; // Into an atlas of its own. Empty: the old atlas stays and takes the new splats.
    uint64_t first_new = 0;
    bool takes_over = false;
    bool is_new(const ChunkMetaGPU &p_chunk) const { return !takes_over || (p_chunk.atlas_base >= first_new && p_chunk.atlas_base - first_new < uint64_t(raw.size() + quantized.size())); }
};

// #2048: the drawn bundle as the source of a packing, which then packs only what this bundle does not hold.
struct HlodHeldRegion {
    const gs_hlod_bundle::InstanceRegion &region;
    const HlodBundle &bundle;
    uint64_t spare = 0; // So many records may lie unused in the atlas.
    bool may_grow = false; // Into an atlas of its own, beside the old one.
    bool rebuilds = false; // That atlas is built anyway: the world or its pool is replaced.
};

void hlod_warn_tail_overflow(GaussianRenderFacadeState::ResourceState &p_state, uint64_t p_asset_generation) {
    const uint64_t snapshot = p_state.hlod_snapshot.is_valid() ? uint64_t(p_state.hlod_snapshot->get_instance_id()) : 0;
    if (snapshot == p_state.hlod_tail_warned_snapshot && p_asset_generation == p_state.hlod_tail_warned_asset_generation) { return; }
    p_state.hlod_tail_warned_snapshot = snapshot;
    p_state.hlod_tail_warned_asset_generation = p_asset_generation;
    ++p_state.hlod_object_tail_overflow_rebuilds;
    WARN_PRINT("HLOD objects exceed the fixed atlas tail; using the legacy full rebuild.");
}

// Never use last frame's frustum to build the shared atlas. The same complete
// level must be usable by every camera and shadow pass, even for offscreen casters.
static uint64_t object_atlas_limit(const GaussianSplatRenderer *p_renderer, bool p_quantized) {
    // Standalone: only the atlas stores shared object payload. Account for the hard
    // storage limit once per asset. The full route ledger still prices all other bytes.

    const auto &state = p_renderer->get_resource_state();
    RenderingDevice *rd = p_renderer->get_device_state().rd;
    if (rd) {
        const uint32_t override_mb = gs::settings::get_uint(ProjectSettings::get_singleton(),
                "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u);
        const uint64_t limit = MIN(hlod_objects_only_cap_for(hlod_route_limit_of(state, rd)),
                MIN(DeviceVramLedger::atlas_limit_for_device(rd->get_device_memory_budget(), override_mb),
                        device_storage_buffer_binding_limit(state, rd)));
        return limit / (p_quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian));
    }
    return UINT64_MAX;
}

static gs_object_detail::Budget object_detail_budget(const GaussianSplatRenderer *p_renderer,
        uint64_t p_world_key, bool p_quantized) {
    gs_object_detail::Budget budget;
    if (!gs::settings::get_automatic_object_detail(ProjectSettings::get_singleton()) || !p_renderer->get_lod_enabled()) {
        return budget;
    }
    const bool world = p_world_key != 0;
    const uint64_t floor = world ? p_renderer->hlod_world_min_for(true, p_world_key) : gs_hlod_bundle::WORLD_MIN_UNKNOWN;
    budget.rows = gs_hlod_bundle::object_share_splats(p_renderer->get_hlod_view_splat_cap(), world, floor);
    if (!world) { budget.atlas = object_atlas_limit(p_renderer, p_quantized); }
    return budget;
}

static bool object_detail_current(const GaussianSplatRenderer *p_renderer, const gs_hlod_bundle::InstanceRegion &p_region,
        uint64_t p_world_key, bool p_quantized) {
    return p_region.assets.is_empty() || p_region.detail_divisor == gs_object_detail::choose(p_region.assets,
            object_detail_budget(p_renderer, p_world_key, p_quantized));
}

static bool object_detail_plan(const LocalVector<InstanceAssetRegistration> &p_registered, const gs_hlod_bundle::Rows &p_rows,
        gs_object_detail::Budget p_budget, gs_hlod_bundle::InstanceRegion &r_region, LocalVector<const InstanceAssetRegistration *> &r_sources) {
    LocalVector<uint64_t> ids;
    for (uint32_t i = 0; i < p_rows.asset_ids.size(); ++i) {
        if (p_rows.asset_ids[i] != gs_hlod_bundle::WORLD_ASSET_ID) { ids.push_back(p_rows.asset_ids[i]); }
    }
    std::sort(ids.ptr(), ids.ptr() + ids.size());
    for (uint32_t i = 0; i < ids.size(); ++i) {
        if (i > 0 && ids[i] == ids[i - 1]) { continue; }
        const InstanceAssetRegistration *source = nullptr;
        for (const InstanceAssetRegistration &entry : p_registered) {
            if (entry.asset_id == ids[i]) { source = &entry; break; }
        }
        if (!source || source->data.is_null() || source->data->get_count() <= 0) {
            return false;
        }
        gs_hlod_bundle::InstanceAsset asset;
        asset.asset_id = ids[i];
        asset.capture_source(**source->data);
        uint32_t end = i + 1;
        while (end < ids.size() && ids[end] == ids[i]) { ++end; }
        asset.detail_source = { uint32_t(source->data->get_count()), end - i,
            source->allows_object_detail && !source->data->get_2d_mode() };
        r_sources.push_back(source);
        r_region.assets.push_back(asset);
    }
    r_region.detail_divisor = gs_object_detail::choose(r_region.assets, p_budget);
    return true;
}

// #2048: what the prepared atlas is worth for the rows of now.
enum class HlodRegionReuse {
    NONE, // The region is packed as before, without unused assets.
    EXTENDS, // It holds some of the objects: refresh_hlod_instance_region() packs the others alone. Without a world's pages only.
    HOLDS, // It holds all of them: an object that hides, returns, leaves or changes its shadow packs nothing.
};

// r_region: HOLDS, the prepared region with the tallies of these rows.
static HlodRegionReuse hlod_region_reuse(const GaussianSplatRenderer *p_renderer, const GaussianSplatSceneDirector *p_director,
        gs_hlod_bundle::Rows &r_rows, LocalVector<uint64_t> &r_keys, gs_hlod_bundle::InstanceRegion &r_region) {
    const auto &state = p_renderer->get_resource_state();
    if (state.hlod_pending_candidate.active || state.hlod_incoming.packed || state.hlod_incoming.stream.active ||
            state.hlod_frame_over_budget_repricing || state.hlod_frame_over_budget_held ||
            (state.hlod_objects_only && (state.hlod_objects_only_omits_world || state.hlod_snapshot.is_valid() ||
                    !state.hlod_world_producer_reason.is_empty()))) { return HlodRegionReuse::NONE; }
    const HlodWorld world = HlodWorld::prepared(state);
    const uint64_t key = state.hlod_objects_only ? 0 : world.generation;
    const bool quantized = state.hlod_relative.quantized;
    LocalVector<InstanceAssetRegistration> registered;
    LocalVector<const InstanceAssetRegistration *> sources;
    gs_hlod_bundle::InstanceRegion needed;
    p_renderer->hlod_build_admitted_rows(p_director, r_rows.instances, r_rows.grading, r_rows.asset_ids, r_keys, state.hlod_objects_only);
    p_renderer->hlod_collect_admitted_assets(p_director, registered);
    if (!object_detail_plan(registered, r_rows, object_detail_budget(p_renderer, key, quantized), needed, sources)) { return HlodRegionReuse::NONE; }
    const auto partly = !state.hlod_streaming && gs_hlod_bundle::count_held(state.hlod_instance_region, needed) ? HlodRegionReuse::EXTENDS : HlodRegionReuse::NONE;
    if (!gs_hlod_bundle::region_holds(state.hlod_instance_region, needed)) { return partly; }
    r_region = state.hlod_instance_region;
    return gs_hlod_bundle::tally_rows(r_rows, r_region) &&
            (r_region.reserved_records != 0 || gs_hlod_bundle::unused_assets_may_stay(r_region, // A reserved tail is paid for anyway.
                    quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian), hlod_route_limit_of(state, p_renderer->get_device_state().rd))) &&
            p_renderer->hlod_splat_capacity(world.leaves(), key ? key : GaussianSplatRenderer::HLOD_OBJECTS_ONLY_RESERVE_KEY, r_region, world.present()) == state.hlod_relative_capacity ? HlodRegionReuse::HOLDS : partly;
}

// Predict whether to attempt a refresh. The exact merged size can differ (including
// unmergeable chunks). refresh_hlod_instance_region rechecks actual records before writing.
uint64_t hlod_instance_records(GaussianSplatSceneDirector *p_director, const GaussianSplatRenderer *p_renderer, bool p_objects_only = false) {
    gs_hlod_bundle::Rows rows;
    LocalVector<uint64_t> keys;
    LocalVector<InstanceAssetRegistration> registered;
    p_renderer->hlod_build_admitted_rows(p_director, rows.instances, rows.grading, rows.asset_ids, keys, p_objects_only);
    p_renderer->hlod_collect_admitted_assets(p_director, registered);
    const auto &state = p_renderer->get_resource_state();
    const auto budget = object_detail_budget(p_renderer, p_objects_only ? 0 : HlodWorld::prepared(state).generation, state.hlod_relative.quantized);
    gs_hlod_bundle::InstanceRegion plan;
    LocalVector<const InstanceAssetRegistration *> sources;
    if (!object_detail_plan(registered, rows, budget, plan, sources)) { return UINT64_MAX; }
    uint64_t records = 0;
    for (const auto &asset : plan.assets) {
        const auto &source = asset.detail_source;
        records += gs_object_detail::target(source.count, source.eligible ? plan.detail_divisor : 1);
    }
    return records;
}

static bool capture_object_chunk(const Ref<GaussianData> &p_data, const ResidentChunkDescriptor &p_chunk,
        LocalVector<Gaussian> &r_points, LocalVector<Vector3> &r_sh, uint32_t &r_first, uint32_t &r_high) {
    const bool captured = p_chunk.source_index_remapped
            ? p_data->capture_indexed_chunk_snapshot(p_chunk.source_indices.ptr(), p_chunk.count, r_points, r_sh, r_first, r_high)
            : p_data->capture_chunk_snapshot(p_chunk.start_idx, p_chunk.count, r_points, r_sh, r_first, r_high);
    return captured && r_points.size() == p_chunk.count && p_chunk.count != 0;
}

// The chunks of an object for packing. A chunk is a run of the file. Without an order in space every run covers the whole object,
// and merging run by run would be coarser than needed. So an object that is merged is split by place, into chunks of the same sizes.
static bool object_chunks(const Ref<GaussianData> &p_data, bool p_merge, LocalVector<ResidentChunkDescriptor> &r_chunks) {
    ResidentAssetDescriptor asset;
    asset.data = p_data;
    if (!_append_chunk_descriptors_for_asset(asset, r_chunks) || r_chunks.is_empty()) { return false; }
    if (!p_merge || r_chunks.size() == 1) { return true; }
    Vector<Vector3> positions;
    Vector<uint32_t> order;
    uint32_t count = 0;
    if (!gs_resize_or_fail(positions, int64_t(p_data->get_count()), "HLOD instance merge positions")) { return false; }
    for (const ResidentChunkDescriptor &chunk : r_chunks) {
        LocalVector<Gaussian> points;
        LocalVector<Vector3> sh;
        uint32_t first = 0, high = 0;
        if (!capture_object_chunk(p_data, chunk, points, sh, first, high) || points.size() > uint32_t(positions.size()) - count) { return false; }
        Vector3 *to = positions.ptrw();
        for (const Gaussian &g : points) { to[count++] = g.position; }
    }
    if (count != uint32_t(positions.size()) || !gs_object_detail::order_by_place(positions, order)) { return false; }
    for (ResidentChunkDescriptor &chunk : r_chunks) {
        if (!gs_resize_or_fail(chunk.source_indices, int64_t(chunk.count), "HLOD instance merge order")) { return false; }
        memcpy(chunk.source_indices.ptrw(), order.ptr() + chunk.start_idx, size_t(chunk.count) * sizeof(uint32_t));
        chunk.source_index_remapped = true;
    }
    return true;
}

// #2048: the objects of the plan that the drawn bundle holds, with their chunk tables in their old place: a quantized record
// names its table. Hidden objects come along within p_held.spare. False: there is nothing to take over.
static bool hlod_take_held_assets(const HlodHeldRegion &p_held, const LocalVector<InstanceAssetRegistration> &p_registered,
        HlodInstancePayload &r_payload, LocalVector<const InstanceAssetRegistration *> &r_sources) {
    gs_hlod_bundle::InstanceRegion &region = r_payload.region;
    if (p_held.bundle.instance_chunks.size() != p_held.region.chunk_count || !gs_hlod_bundle::count_held(p_held.region, region)) { return false; }
    uint64_t hidden = 0;
    for (const InstanceAssetRegistration &entry : p_registered) {
        gs_hlod_bundle::InstanceAsset asset;
        asset.asset_id = entry.asset_id;
        const int index = p_held.region.find(entry.asset_id);
        if (index < 0 || region.find(entry.asset_id) >= 0 || entry.data.is_null()) { continue; }
        asset.capture_source(**entry.data);
        asset.detail_source = p_held.region.assets[index].detail_source;
        asset.detail_source.copies = 0;
        const uint64_t splats = p_held.region.assets[index].splat_count;
        if (gs_hlod_bundle::find_same_splats(p_held.region, asset) < 0 || splats > p_held.spare - hidden) { continue; }
        hidden += splats;
        uint32_t at = 0;
        while (at < region.assets.size() && region.assets[at].asset_id < asset.asset_id) { ++at; }
        region.assets.insert(at, asset);
        r_sources.insert(at, &entry);
    }
    r_payload.asset_meta.resize(region.assets.size());
    region.chunk_count = p_held.region.chunk_count;
    region.detail_unmerged_chunks = p_held.region.detail_unmerged_chunks;
    r_payload.takes_over = true;
    r_payload.chunk_meta.resize(region.chunk_count);
    r_payload.quantization.resize(p_held.bundle.instance_quantization.size());
    for (ChunkMetaGPU &chunk : r_payload.chunk_meta) { chunk = ChunkMetaGPU{}; }
    for (ChunkQuantizationGPU &chunk : r_payload.quantization) { chunk = ChunkQuantizationGPU{}; }
    for (uint32_t a = 0; a < region.assets.size(); ++a) {
        const int index = gs_hlod_bundle::find_same_splats(p_held.region, region.assets[a]);
        if (index < 0) { continue; }
        const gs_object_detail::Source source = region.assets[a].detail_source;
        region.assets[a] = p_held.region.assets[index];
        region.assets[a].detail_source = source;
        r_payload.asset_meta[a] = p_held.bundle.instance_assets[index];
        for (uint32_t k = region.assets[a].first_chunk; k < region.assets[a].first_chunk + region.assets[a].chunk_count; ++k) {
            r_payload.chunk_meta[k] = p_held.bundle.instance_chunks[k];
            if (k < r_payload.quantization.size()) { r_payload.quantization[k] = p_held.bundle.instance_quantization[k]; }
        }
    }
    return true;
}

// The chunk tables of the next object: a gap that another one left, or behind the last.
static uint32_t hlod_reserve_chunk_tables(HlodInstancePayload &r_payload, uint32_t p_count, bool p_quantized) {
    gs_hlod_bundle::InstanceRegion &region = r_payload.region;
    uint64_t first = UINT64_MAX;
    if (r_payload.takes_over) {
        LocalVector<gs_hlod_bundle::RegionSpan> taken;
        for (const auto &asset : region.assets) { taken.push_back({ asset.first_chunk, asset.chunk_count }); }
        first = gs_hlod_bundle::find_free_place(taken, p_count, region.chunk_count);
    }
    if (first != UINT64_MAX) { return uint32_t(first); }
    region.chunk_count += p_count;
    r_payload.chunk_meta.resize(region.chunk_count);
    if (p_quantized) { r_payload.quantization.resize(region.chunk_count); }
    return region.chunk_count - p_count;
}

// #2048: where the p_new packed records go: into a gap of the drawn atlas, or behind all that stays in an atlas of its own.
// Objects with p_fresh are the new ones. False: neither is possible.
static bool hlod_place_records(const HlodHeldRegion &p_held, const LocalVector<bool> &p_fresh, uint64_t p_new, HlodInstancePayload &r_payload) {
    gs_hlod_bundle::InstanceRegion &region = r_payload.region;
    LocalVector<gs_hlod_bundle::RegionSpan> taken;
    LocalVector<uint64_t> to;
    uint64_t drawn = p_new;
    for (uint32_t a = 0; a < region.assets.size(); ++a) {
        to.push_back(region.assets[a].first_record);
        if (p_fresh[a]) { continue; }
        taken.push_back({ region.assets[a].first_record, region.assets[a].splat_count });
        drawn += region.assets[a].detail_source.copies ? region.assets[a].splat_count : 0;
    }
    const uint64_t end = MAX(p_held.region.records, p_held.region.reserved_records);
    r_payload.first_new = gs_hlod_bundle::find_free_place(taken, p_new, end);
    region.records = p_held.region.records;
    if (p_held.rebuilds || r_payload.first_new == UINT64_MAX || end - drawn > p_held.spare) {
        if (!p_held.may_grow) { return false; }
        uint64_t at = 0;
        std::sort(taken.ptr(), taken.ptr() + taken.size(), [](const auto &a, const auto &b) { return a.first < b.first; });
        for (const auto &span : taken) {
            auto *last = r_payload.moves.is_empty() ? nullptr : &r_payload.moves[r_payload.moves.size() - 1];
            if (last && last->from + last->count == span.first) { last->count += span.count; } else { r_payload.moves.push_back({ span.first, at, span.count }); }
            at += span.count;
        }
        for (uint32_t a = 0; a < to.size(); ++a) {
            for (const auto &move : r_payload.moves) {
                if (!p_fresh[a] && to[a] >= move.from && to[a] - move.from < move.count) { to[a] = move.to + (to[a] - move.from); break; }
            }
        }
        r_payload.first_new = at;
        region.records = at + p_new;
    }
    region.records = MAX(region.records, r_payload.first_new + p_new);
    for (uint32_t a = 0; a < region.assets.size(); ++a) {
        gs_hlod_bundle::InstanceAsset &asset = region.assets[a];
        if (p_fresh[a]) { to[a] += r_payload.first_new; }
        for (uint32_t k = asset.first_chunk; k < asset.first_chunk + asset.chunk_count; ++k) {
            r_payload.chunk_meta[k].atlas_base = uint32_t(r_payload.chunk_meta[k].atlas_base - asset.first_record + to[a]);
            r_payload.chunk_meta[k].asset_id = a + 1u;
            if (k < r_payload.quantization.size()) { r_payload.quantization[k].start_index = r_payload.chunk_meta[k].atlas_base; }
        }
        asset.first_record = to[a];
    }
    return true;
}

// Pack exactly one level per distinct object. Each chunk represents its whole
// source extent. The region, ledger, visibility and caster plans see actual counts.
// #2048: with p_held, what that bundle holds already is taken over instead.
bool hlod_pack_instance_assets(const LocalVector<InstanceAssetRegistration> &p_registered, const gs_hlod_bundle::Rows &p_rows,
        uint32_t p_node_count, bool p_quantized, gs_object_detail::Budget p_budget, HlodInstancePayload &r_payload, String &r_reason,
        const HlodHeldRegion *p_held = nullptr) {
    r_payload = HlodInstancePayload();
    LocalVector<const InstanceAssetRegistration *> sources;
    if (!object_detail_plan(p_registered, p_rows, p_budget, r_payload.region, sources)) {
        r_reason = "hlod_instance_asset_unavailable"; return false;
    }
    const uint32_t position_bits = MIN(g_quantization_config.position_bits, GS_QUANTIZED_BITS_MAX);
    const uint32_t scale_bits = MIN(g_quantization_config.scale_bits, GS_QUANTIZED_BITS_MAX);
    if (p_held && !hlod_take_held_assets(*p_held, p_registered, r_payload, sources)) { r_reason = "hlod_instance_region_holds_nothing"; return false; }
    r_payload.asset_meta.resize(r_payload.region.assets.size());
    LocalVector<bool> fresh;
    uint64_t records = 0; // Packed here so far.
    uint32_t dense_id = 0;
    for (gs_hlod_bundle::InstanceAsset &asset : r_payload.region.assets) {
        fresh.push_back(asset.chunk_count == 0);
        r_payload.region.max_chunk_splats = MAX(r_payload.region.max_chunk_splats, asset.max_chunk_splats);
        if (!fresh[dense_id]) { ++dense_id; continue; }
        const Ref<GaussianData> &data = sources[dense_id]->data;
        ResidentAssetDescriptor descriptor_asset;
        descriptor_asset.submission_asset_id = asset.asset_id;
        descriptor_asset.dense_asset_id = ++dense_id;
        descriptor_asset.data = data;
        LocalVector<ResidentChunkDescriptor> chunks;
        const bool merge = asset.detail_source.eligible && r_payload.region.detail_divisor > 1;
        if (!object_chunks(data, merge, chunks)) {
            r_reason = "hlod_instance_chunk_descriptor_failed"; return false;
        }
        asset.first_chunk = hlod_reserve_chunk_tables(r_payload, chunks.size(), p_quantized);
        asset.first_record = records;
        const AABB bounds = data->get_aabb();
        asset.bounds_center = bounds.get_center();
        asset.bounds_radius = (bounds.size * 0.5f).length();
        AssetMetaGPU meta = {};
        meta.lod_count = 1;
        meta.sh_degree = data->get_sh_degree();
        meta.flags = gs_pack_asset_gpu_flags(data->get_2d_mode(), _resolve_data_dc_encoding(data));
        for (int a = 0; a < 3; ++a) { meta.bounds_center_local[a] = asset.bounds_center[a]; }
        meta.bounds_radius_local = asset.bounds_radius;
        meta.chunk_index_base = asset.first_chunk;
        // Asset-local splat index = chunk << 16 | local; the tile sort's tie spreads the instances by this width.
        const uint32_t index_bits = gs_splat_identity::bits_for_count(
                (uint64_t(chunks.size() - 1) << GS_INSTANCE_SORT_MAX_LOCAL_BITS) + chunks[chunks.size() - 1].count);
        for (const ResidentChunkDescriptor &chunk : chunks) {
            LocalVector<Gaussian> gaussians;
            LocalVector<Vector3> sh;
            uint32_t first_order = 0, high_order = 0;
            if (!capture_object_chunk(data, chunk, gaussians, sh, first_order, high_order)) {
                r_reason = "hlod_instance_chunk_snapshot_failed"; return false;
            }
            const AABB chunk_bounds = _compute_contiguous_chunk_bounds(gaussians, 0, gaussians.size());
            if (merge) {
                const Error merged = gs_object_detail::reduce(gaussians, sh, high_order, chunk_bounds, r_payload.region.detail_divisor);
                if (merged == ERR_OUT_OF_MEMORY) { r_reason = "hlod_instance_payload_allocation_failed"; return false; }
                // A region/encoding floor can prevent a merge. Keep the original
                // complete chunk and let actual admission decide, never truncate it.
                if (merged != OK) { ++r_payload.region.detail_unmerged_chunks; }
            }
            const uint32_t packed_count = gaussians.size();
            // Index into the bundle's chunk tables. PackedGaussianQuantized stores all 32 bits of it (#1413), so a world
            // with more than 65,535 nodes keeps its node instances on the quantized route.
            const uint32_t chunk_index = asset.first_chunk + asset.chunk_count;
            const uint32_t chunk_id = p_node_count + chunk_index;
            const Vector3 *sh_coeffs = sh.is_empty() ? nullptr : sh.ptr();
            gs_warn_sh_layout_truncation_once(**data, first_order, high_order, p_quantized);
            SHCompressionMetrics metrics;
            const uint64_t base = records;
            ChunkMetaGPU chunk_meta = {};
            if (p_quantized) {
                ChunkQuantizationInfo quant;
                quant.compute_from_gaussians(gaussians, 0, packed_count, position_bits, scale_bits, /*quantize_scale=*/true);
                if (!gs_resize_or_fail(r_payload.quantized, int64_t(base + packed_count), "HLOD instance packed quantized")) {
                    r_reason = "hlod_instance_payload_allocation_failed"; return false;
                }
                pack_gaussians_range_quantized(gaussians, 0, packed_count, quant, chunk_id,
                        r_payload.quantized.ptrw() + base, metrics, sh_coeffs, first_order, high_order);
                ChunkQuantizationGPU q = {};
                for (int a = 0; a < 3; ++a) {
                    q.position_min[a] = quant.position_min[a];
                    q.position_range[a] = quant.position_range[a];
                    q.scale_min[a] = quant.scale_min[a];
                    q.scale_range[a] = quant.scale_range[a];
                }
                q.position_bits = quant.position_bits;
                q.scale_bits = quant.scales_quantized ? quant.scale_bits : 0u;
                q.start_index = uint32_t(base);
                q.count = packed_count;
                r_payload.quantization[chunk_index] = q;
                chunk_meta.quant_base = chunk_id;
                chunk_meta.quant_count = 1u;
            } else {
                Vector<PackedGaussian> packed;
                if (!pack_gaussians_range(gaussians, 0, packed_count, packed, metrics, sh_coeffs, first_order, high_order) ||
                        uint32_t(packed.size()) != packed_count ||
                        !gs_resize_or_fail(r_payload.raw, int64_t(base + packed_count), "HLOD instance packed raw")) {
                    r_reason = "hlod_instance_payload_allocation_failed"; return false;
                }
                memcpy(r_payload.raw.ptrw() + base, packed.ptr(), size_t(packed_count) * sizeof(PackedGaussian));
            }
            chunk_meta.atlas_base = uint32_t(base);
            chunk_meta.splat_count = packed_count;
            chunk_meta.reserved_node_y = asset.chunk_count; // Asset-local, independent of other assets' table offsets.
            chunk_meta.reserved_node_z = gs_splat_identity::world_local_bits(gs_chunk::CHUNK_SIZE) |
                    (index_bits << GS_CHUNK_INDEX_BITS_SHIFT);
            const Vector3 chunk_center = chunk_bounds.get_center();
            for (int a = 0; a < 3; ++a) { chunk_meta.bounds_center_local[a] = chunk_center[a]; }
            chunk_meta.bounds_radius_local = (chunk_bounds.size * 0.5f).length();
            if (packed_count < chunk.count) {
                // Moment matching can extend support beyond the source AABB. Bound the
                // actual packed records (including quantization) for both views and lights.
                real_t radius = 0;
                const bool bounded = p_quantized
                        ? gs_shadow_face_cull::quantized_local_support_radius(r_payload.quantized.ptr() + base, packed_count,
                                  r_payload.quantization[chunk_index], chunk_center, radius)
                        : gs_shadow_face_cull::local_support_radius(r_payload.raw.ptr() + base, packed_count, chunk_center, radius);
                if (!bounded) { r_reason = "hlod_instance_footprint_invalid"; return false; }
                chunk_meta.bounds_radius_local = MAX(chunk_meta.bounds_radius_local, float(radius));
                asset.bounds_radius = MAX(asset.bounds_radius, asset.bounds_center.distance_to(chunk_center) + radius);
                meta.bounds_radius_local = asset.bounds_radius;
            }
            chunk_meta.asset_id = descriptor_asset.dense_asset_id;
            chunk_meta.lod_level = 0;
            chunk_meta.flags = meta.flags;
            chunk_meta.sh_limit = CLAMP(data->get_sh_degree(), 0u, 4u);
            r_payload.chunk_meta[chunk_index] = chunk_meta;
            // The record-cost footprint, with the HLOD bake's per-splat rule (36 * s1 * s2, the two largest axes).
            for (const Gaussian &g : gaussians) {
                double s[3] = { std::fabs(double(g.scale.x)), std::fabs(double(g.scale.y)), std::fabs(double(g.scale.z)) };
                std::sort(s, s + 3);
                asset.footprint += 36.0 * s[1] * s[2];
            }
            asset.max_chunk_splats = MAX(asset.max_chunk_splats, packed_count);
            ++asset.chunk_count;
            asset.splat_count += packed_count;
            records += packed_count;
        }
        // Never label a mixture of chunk snapshots with a single revision.
        if (data->get_content_revision() != asset.data_revision) { r_reason = "hlod_instance_chunk_snapshot_failed"; return false; }
        if (!std::isfinite(asset.footprint)) { r_reason = "hlod_instance_footprint_invalid"; return false; }
        meta.chunk_index_count = asset.chunk_count;
        meta.lod_ranges[0].base = asset.first_chunk;
        meta.lod_ranges[0].count = asset.chunk_count;
        r_payload.asset_meta[dense_id - 1u] = meta;
        r_payload.region.max_chunk_splats = MAX(r_payload.region.max_chunk_splats, asset.max_chunk_splats);
    }
    r_payload.region.records = records;
    if (p_held && !hlod_place_records(*p_held, fresh, records, r_payload)) { r_reason = "hlod_instance_region_no_place"; return false; }
    if (!gs_hlod_bundle::tally_rows(p_rows, r_payload.region)) { r_reason = "hlod_bundle_row_asset_not_packed"; return false; }
    return true;
}

bool hlod_create_buffer(GaussianSplatRenderer *p_renderer, RenderingDevice *p_rd, HlodBundle &r_bundle,
        RID &r_rid, uint64_t p_bytes, const void *p_data = nullptr, bool p_indirect = false, bool p_cleared = true) {
    if (p_bytes == 0 || p_bytes > UINT32_MAX || r_bundle.owned_count >= 16) { return false; }
    // Codex F7: every bundle buffer is bound whole as a storage buffer. One above the device's binding range is refused
    // explicitly (hlod_storage_buffer_range_exceeded), never created and bound past what the device can address.
    if (!DeviceVramLedger::binding_fits(p_bytes, device_storage_buffer_binding_limit(p_renderer->get_resource_state(), p_rd))) {
        r_bundle.binding_range_refused = true;
        return false;
    }
#ifdef TESTS_ENABLED
    // Fail after one real allocation, so rollback must release a partial candidate.
    if (r_bundle.owned_count == 1 && p_renderer->test_hlod_publication_refuses(4)) { return false; }
#endif
    // #1466: a buffer without a payload is created empty and zeroed on the device. Building it from a zero-filled host
    // vector held its size twice on the host (the vector, then RenderingDevice's transfer staging buffer): 1.85 GB for
    // the 925.6 MB streamed atlas of T0.
    const uint64_t staged_bytes = gs_hlod_bundle::creation_host_staged_bytes(p_bytes, p_data != nullptr);
    Vector<uint8_t> zeros;
    if (staged_bytes != 0 && !p_data) {
        if (!gs_resize_or_fail(zeros, p_bytes, "HLOD candidate upload")) { return false; }
        zeros.fill(0);
    }
    // The device copies a payload into its own staging memory before this returns.
    r_rid = p_rd->storage_buffer_create(uint32_t(p_bytes), p_data ? Span<uint8_t>(static_cast<const uint8_t *>(p_data), p_bytes) : zeros.span(),
            p_indirect ? RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT : 0);
    if (!r_rid.is_valid()) { return false; }
    p_renderer->track_resource_owner(r_rid, p_rd);
    r_bundle.owned[r_bundle.owned_count++] = r_rid;
    r_bundle.bytes += p_bytes;
    p_renderer->get_resource_state().hlod_bundle_allocated_bytes += p_bytes; // PR-11a-3c3: the bundle source of the route ledger.
    r_bundle.host_staged_bytes += staged_bytes;
    // The buffer is owned before it is cleared: a refused clear leaves undefined content, so the candidate fails and the
    // caller's rollback releases this buffer with the rest (release_hlod_bundle), like any later failure.
    if (staged_bytes == 0 && p_cleared && p_rd->buffer_clear(r_rid, 0, uint32_t(p_bytes)) != OK) { return false; }
    return true;
}

void hlod_invalidate_content_range(void *p_context, uint32_t p_first_record, uint32_t p_record_count) {
    auto *renderer = static_cast<GaussianSplatRenderer *>(p_context);
    if (!renderer) { return; }
#ifdef TESTS_ENABLED
    if (GSSplatIdentityTestControl::disable_cache_invalidation.load()) { return; }
#endif
    Ref<TileRenderer> tile = renderer->get_tile_renderer();
    if (tile.is_valid() && tile->get_active_device() == renderer->get_device_state().rd) {
        tile->invalidate_sh_color_cache_range(p_first_record, p_record_count);
    }
}

// #1752: scratch written by every draw, independent of atlas layout and content. A refinement can borrow it
// without writing it: only the root (new atlas and tables) is primed before commit. Both RIDs stay in the
// drawing bundle's owned list until then, so every partial candidate can still be discarded normally.
struct HlodDrawHandoff {
    RID refs;
    RID entries;
    uint64_t bytes = 0;

    bool prepare(const HlodBundle &p_old, RenderingDevice *p_rd, uint32_t p_capacity) {
        if (p_old.device_id != p_rd->get_device_instance_id() || p_old.buffers.max_visible_splats != p_capacity ||
                !p_rd->buffer_is_valid(p_old.buffers.splat_ref_buffer) || !p_rd->buffer_is_valid(p_old.buffers.hlod_draw_entry_buffer)) { return false; }
        refs = p_old.buffers.splat_ref_buffer;
        entries = p_old.buffers.hlod_draw_entry_buffer;
        uint32_t ref_count = 0, entry_count = 0;
        for (uint32_t i = 0; i < p_old.owned_count; ++i) {
            ref_count += p_old.owned[i] == refs;
            entry_count += p_old.owned[i] == entries;
        }
        bytes = uint64_t(p_capacity) * (sizeof(SplatRefGPU) + sizeof(uint32_t));
        return ref_count == 1 && entry_count == 1 && refs != entries && p_old.bytes >= bytes;
    }

    void commit(HlodBundle &r_old, HlodBundle &r_new) const {
        for (uint32_t i = r_old.owned_count; i > 0; --i) {
            const RID rid = r_old.owned[i - 1];
            if (rid == refs || rid == entries) {
                r_new.owned[r_new.owned_count++] = rid;
                r_old.owned[i - 1] = r_old.owned[--r_old.owned_count];
            }
        }
        r_old.bytes -= bytes;
        r_new.bytes += bytes;
    }
};

bool hlod_build_bundle(GaussianSplatRenderer *p_renderer, RenderingDevice *p_rd,
        const HlodWorld &p_world, bool p_relative, bool p_quantized,
        uint32_t p_capacity, uint32_t p_position_bits, uint32_t p_scale_bits, const gs_hlod_bundle::Rows &p_rows,
        const HlodInstancePayload &p_instances, HlodBundle &r_bundle, bool p_streaming = false, uint32_t p_atlas_records = 0,
        const HlodBundle *p_previous = nullptr, const HlodDrawHandoff *p_handoff = nullptr,
        GaussianRenderFacadeState::ResourceState::HlodIncomingWorld *p_incoming = nullptr, const HlodBundle *p_objects = nullptr) {
    // Package F1: a whole-tree bundle packs payload by base ranges; an edited snapshot is served by the streamer only.
    if (!p_streaming && p_world.has_edits()) { return false; }
    // The P0-absent mode streams nothing: it has no world to page in.
    if (!p_world.present() && p_streaming) { return false; }
    // Instance rows: row 0 is the world, rows 1..N name node assets packed in the instance region (PR1b).
    const gs_hlod_bundle::InstanceRegion &region = p_instances.region;
    if (gs_hlod_bundle::rows_refusal(p_rows, uint64_t(p_world.nodes()), region) != nullptr) { return false; }
    const uint64_t packed_records = p_quantized ? uint64_t(p_instances.quantized.size()) : uint64_t(p_instances.raw.size());
    const bool copies = !p_instances.moves.is_empty(); // #2048: into an atlas of its own, from the one of `held`.
    const HlodBundle *held = p_previous ? p_previous : p_objects;
    if ((p_instances.takes_over ? !held || p_instances.first_new + packed_records > MAX(region.records, region.reserved_records) : packed_records != region.records) ||
            p_instances.chunk_meta.size() != region.chunk_count || p_instances.asset_meta.size() != region.assets.size() ||
            (p_quantized && p_instances.quantization.size() != region.chunk_count)) { return false; }
    const uint32_t row_count = p_rows.count();
    LocalVector<InstanceDataGPU> packed_rows;
    gs_hlod_bundle::pack_instance_rows(p_rows, region, packed_rows);
    if (!p_renderer->prepare_region_override_rows(packed_rows)) { return false; }
    const uint32_t visible_chunks = uint32_t(gs_hlod_bundle::visible_chunk_capacity(p_world.nodes(), p_relative, region));
    auto &b = r_bundle.buffers;
    b.region_override_buffer = p_renderer->get_region_override_buffer();
    const uint32_t node_count = p_world.nodes();
    const uint32_t records = p_streaming ? p_atlas_records : p_world.leaves() + (p_relative ? p_world.parents() : 0);
    // The instance region follows the world: chunk tables [node_count, +chunk_count), atlas [records, +region.records).
    const uint32_t table_count = node_count + region.chunk_count;
    const uint64_t total_records = uint64_t(records) + MAX(region.records, region.reserved_records);
    if (total_records > UINT32_MAX) { return false; }
    Vector<PackedGaussian> raw;
    Vector<PackedGaussianQuantized> quantized;
    Vector<ChunkMetaGPU> metadata;
    Vector<AssetChunkIndexGPU> indices;
    Vector<ChunkQuantizationGPU> quantization;
    // A streamed bundle uploads no world payload up front (the streamer pages it in); its instance tail is written after
    // the buffer exists. A whole-tree bundle uploads world and instance records in one initial copy.
    gs_hlod_pack::Params pack_params;
    pack_params.relative = p_relative;
    pack_params.quantized = p_quantized;
    pack_params.position_bits = p_position_bits;
    pack_params.scale_bits = p_scale_bits;
    // #1933: a world that a worker packed needs no packing here, and one that is uploaded too brings its atlas along.
    const gs_hlod_pack::PackedWorld *packed = !p_streaming && p_incoming && p_incoming->packed &&
            p_incoming->packed->is_for(p_world.data, pack_params) ? p_incoming->packed.get() : nullptr;
    const bool uploaded = packed && p_incoming->can_give_atlas(p_world.data, pack_params, total_records, p_rd->get_device_instance_id());
    // Without a world and a reserve the packed objects are the atlas as they are.
    const bool only_instances = records == 0 && total_records == packed_records;
    const uint32_t initial_records = p_streaming || uploaded || p_previous || only_instances ? 0u : uint32_t(total_records);
    if (!gs_resize_or_fail(metadata, table_count, "HLOD candidate metadata") ||
            !gs_resize_or_fail(indices, table_count, "HLOD candidate indices") ||
            !gs_resize_or_fail(r_bundle.draw_entries, p_relative ? visible_chunks : 0, "HLOD candidate draw list") || // Canonical bundle: the GPU culler writes its list; no CPU copy (DrawnNodeGPU is 4x VisibleChunkRefGPU).
            (p_quantized ? (!gs_resize_or_fail(quantized, initial_records, "HLOD candidate packed quantized") ||
                                   !gs_resize_or_fail(quantization, table_count, "HLOD candidate quantization")) :
                           !gs_resize_or_fail(raw, initial_records, "HLOD candidate packed raw"))) {
        return false;
    }
    if (only_instances) {
        raw = p_instances.raw;
        quantized = p_instances.quantized;
    }
    metadata.fill(ChunkMetaGPU{});
    if (p_quantized) { quantization.fill(ChunkQuantizationGPU{}); }
    uint32_t chunk_count = 0;
    for (uint32_t n = 0; n < node_count; ++n) {
        const auto &node = p_world.data->nodes[n];
        if (!p_relative && !node.topology.is_leaf()) { continue; }
        indices.write[chunk_count++].chunk_id = n;
        b.max_chunk_splats = MAX(b.max_chunk_splats, node.topology.payload_count);
    }
    // A streamed bundle starts with an all-zero node table (splat_count 0): a node that is not resident
    // is invisible to the GPU even if a stale draw record named it. The node streamer writes the metadata
    // together with the payload, when the node becomes resident-ready.
    if (packed) {
        memcpy(metadata.ptrw(), packed->meta.ptr(), size_t(node_count) * sizeof(ChunkMetaGPU));
        if (p_quantized) { memcpy(quantization.ptrw(), packed->quant.ptr(), size_t(node_count) * sizeof(ChunkQuantizationGPU)); }
        if (!uploaded) {
            memcpy(p_quantized ? static_cast<void *>(quantized.ptrw()) : static_cast<void *>(raw.ptrw()), packed->record_bytes(),
                    size_t(records) * packed->record_stride());
        }
    } else if (!p_streaming && !p_previous && p_world.present()) {
        gs_hlod_pack::WorldOutput out;
        out.raw = p_quantized ? nullptr : raw.ptrw();
        out.quantized = p_quantized ? quantized.ptrw() : nullptr;
        out.meta = metadata.ptrw();
        out.quant = p_quantized ? quantization.ptrw() : nullptr;
        if (!gs_hlod_pack::pack_world(*p_world.data, pack_params, out)) { return false; }
    }
    LocalVector<AssetMetaGPU> assets;
    assets.resize(1u + region.assets.size());
    AssetMetaGPU &asset = assets[0];
    asset = AssetMetaGPU{};
    asset.lod_count = 1;
    asset.chunk_index_count = chunk_count;
    asset.quant_chunk_count = p_quantized ? node_count : 0;
    asset.lod_ranges[0].count = chunk_count;
    // P0 absent: asset 0 is an empty asset (no chunk); row 0 names it and nothing draws against it.
    if (p_world.present() && node_count != 0) {
        const GaussianSplatHlodRuntimeData &data = *p_world.data;
        asset.sh_degree = data.sh_degree;
        asset.flags = gs_pack_asset_gpu_flags(data.mode_2d, GaussianDCEncoding(data.nodes[indices[0].chunk_id].dc_encoding));
        for (int a = 0; a < 3; ++a) { asset.bounds_center_local[a] = data.nodes[0].bounds_center[a]; }
        asset.bounds_radius_local = data.nodes[0].topology.radius;
    }
    // PR1b: the instance region, after the world. Its chunk tables sit at [node_count, table_count) and its records after
    // the world's `records`, so the world's tables and atlas are exactly what they were without instances.
    r_bundle.shadow_instance_geometry.resize(region.chunk_count);
    for (uint32_t k = 0; k < region.chunk_count; ++k) {
        const ChunkMetaGPU &meta = p_instances.chunk_meta[k];
        auto &geometry = r_bundle.shadow_instance_geometry[k];
        geometry = gs_shadow_refresh::Geometry();
        if (meta.splat_count == 0) { continue; } // #2048: an object that is gone left this table.
        if (!p_instances.is_new(meta)) { geometry = held->shadow_instance_geometry[k]; continue; }
        const uint64_t first = meta.atlas_base - p_instances.first_new;
        geometry.chunk_key = k - region.assets[meta.asset_id - 1u].first_chunk;
        geometry.splats = meta.splat_count;
        const real_t radius = meta.bounds_radius_local;
        geometry.bounds = AABB(Vector3(meta.bounds_center_local[0], meta.bounds_center_local[1], meta.bounds_center_local[2]) -
                Vector3(radius, radius, radius), Vector3(2 * radius, 2 * radius, 2 * radius));
        // Hash the immutable chunk once at bundle creation. Atlas placement and other chunks never enter its key.
        const uint64_t metadata_hash = gs_shadow_refresh::hash_value(gs_shadow_refresh::HASH_SEED, meta.splat_count);
        geometry.payload = p_quantized
                ? gs_shadow_refresh::hash_payload(metadata_hash, p_instances.quantized.ptr() + first,
                        size_t(meta.splat_count) * sizeof(PackedGaussianQuantized))
                : gs_shadow_refresh::hash_payload(metadata_hash, p_instances.raw.ptr() + first,
                        size_t(meta.splat_count) * sizeof(PackedGaussian));
        geometry.payload = gs_shadow_refresh::hash_value(geometry.payload, meta.flags);
        // Per-view caster lists (hlod_shadow_face_cull.h) bound the chunk by its payload's own three-sigma support.
        // A quantized chunk is bounded over its records as the caster decodes them (A7b, #1593), so it culls exactly as
        // the raw chunk does; a chunk that cannot be bounded stays unbounded (never culled).
        const bool bounded = p_quantized
                ? k < p_instances.quantization.size() &&
                        first + meta.splat_count <= uint64_t(p_instances.quantized.size()) &&
                        gs_shadow_face_cull::quantized_local_support_radius(p_instances.quantized.ptr() + first,
                                meta.splat_count, p_instances.quantization[k], geometry.bounds.get_center(), geometry.support_radius)
                : first + meta.splat_count <= uint64_t(p_instances.raw.size()) &&
                        gs_shadow_face_cull::local_support_radius(p_instances.raw.ptr() + first, meta.splat_count,
                                geometry.bounds.get_center(), geometry.support_radius);
        if (bounded) {
            geometry.support_kind = gs_shadow_face_cull::SUPPORT_LOCAL_SPHERE;
        }
    }
    for (uint32_t k = 0; k < region.chunk_count; ++k) {
        ChunkMetaGPU meta = p_instances.chunk_meta[k];
        meta.atlas_base += records;
        metadata.write[node_count + k] = meta;
        indices.write[node_count + k].chunk_id = node_count + k;
        if (p_quantized) {
            ChunkQuantizationGPU q = p_instances.quantization[k];
            q.start_index += records;
            quantization.write[node_count + k] = q;
        }
    }
    for (uint32_t a = 0; a < region.assets.size(); ++a) {
        AssetMetaGPU meta = p_instances.asset_meta[a];
        meta.chunk_index_base += node_count;
        meta.lod_ranges[0].base += node_count;
        meta.quant_chunk_count = p_quantized ? meta.chunk_index_count : 0;
        assets[1u + a] = meta;
    }
    if (initial_records != 0 && packed_records != 0) {
        if (p_quantized) {
            memcpy(quantized.ptrw() + records + p_instances.first_new, p_instances.quantized.ptr(), size_t(packed_records) * sizeof(PackedGaussianQuantized));
        } else {
            memcpy(raw.ptrw() + records + p_instances.first_new, p_instances.raw.ptr(), size_t(packed_records) * sizeof(PackedGaussian));
        }
    }
    b.max_chunk_splats = MAX(b.max_chunk_splats, region.max_chunk_splats);
    uint32_t max_asset_chunks = chunk_count;
    for (const gs_hlod_bundle::InstanceAsset &instance_asset : region.assets) { max_asset_chunks = MAX(max_asset_chunks, instance_asset.chunk_count); }
    auto create = [&](RID &r_rid, uint64_t p_bytes, const void *p_initial = nullptr, bool p_indirect = false) {
        return hlod_create_buffer(p_renderer, p_rd, r_bundle, r_rid, p_bytes, p_initial, p_indirect);
    };
    Vector<uint32_t> page_table_initial;
    Vector<uint32_t> page_owner_initial;
    if (p_relative) {
        if (!gs_resize_or_fail(page_table_initial, hlod_page_table_bytes(p_world, p_streaming ? p_atlas_records : 0u) / sizeof(uint32_t), "HLOD forward table") ||
                !gs_resize_or_fail(page_owner_initial, hlod_page_owner_bytes(p_streaming ? p_atlas_records : 0u) / sizeof(uint32_t), "HLOD reverse table")) { return false; }
        page_table_initial.fill(gs_hlod_runtime::NodeResidency::FREE_PAGE);
        page_owner_initial.fill(gs_hlod_runtime::NodeResidency::FREE_PAGE);
    }
    const uint64_t record_stride = p_quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
    // A refresh borrows the atlas until commit. Rollback owns/frees only the new tables.
    if (p_previous) {
        if (!p_relative || (!copies && p_previous->buffers.atlas_gaussian_count != total_records)) { return false; }
        if (!copies) { b.atlas_gaussian_buffer = p_previous->buffers.atlas_gaussian_buffer; }
        b.max_chunk_splats = MAX(b.max_chunk_splats, p_previous->buffers.max_chunk_splats);
    }
    if (p_handoff) {
        if (!p_relative || !p_streaming || p_previous) { return false; }
        b.splat_ref_buffer = p_handoff->refs;
        b.hlod_draw_entry_buffer = p_handoff->entries;
    }
    if (!p_previous && !p_streaming) {
        // A rebuilt atlas can reuse cache indices even when its RID changes. Exclude the reserved tail padding.
        hlod_invalidate_content_range(p_renderer, 0, uint32_t(uint64_t(records) + region.records));
    }
    if (uploaded) {
        b.atlas_gaussian_buffer = p_incoming->atlas.owned[0];
        r_bundle.owned[r_bundle.owned_count++] = p_incoming->atlas.owned[0];
        r_bundle.bytes += p_incoming->atlas.bytes;
        p_incoming->atlas = HlodBundle();
    }
    if ((!p_previous && !uploaded && !create(b.atlas_gaussian_buffer, total_records * record_stride,
                p_streaming ? nullptr : (p_quantized ? static_cast<const void *>(quantized.ptr()) : raw.ptr()))) ||
            (p_previous && copies && !hlod_create_buffer(p_renderer, p_rd, r_bundle, b.atlas_gaussian_buffer, total_records * record_stride, nullptr, false, false)) || // Filled whole.
            !create(b.asset_meta_buffer, uint64_t(assets.size()) * sizeof(AssetMetaGPU), assets.ptr()) ||
            !create(b.asset_chunk_index_buffer, uint64_t(table_count) * sizeof(AssetChunkIndexGPU), indices.ptr()) ||
            !create(b.chunk_meta_buffer, uint64_t(table_count) * sizeof(ChunkMetaGPU), metadata.ptr()) ||
            (p_quantized && !create(b.quantization_buffer, uint64_t(table_count) * sizeof(ChunkQuantizationGPU), quantization.ptr())) ||
            !create(b.instance_buffer, uint64_t(row_count) * sizeof(InstanceDataGPU), packed_rows.ptr()) ||
            !create(b.instance_grading_buffer, uint64_t(row_count) * sizeof(InstanceGradingGPU), p_rows.grading.ptr()) ||
            !create(b.visible_chunk_buffer, uint64_t(visible_chunks) * (p_relative ? sizeof(DrawnNodeGPU) : sizeof(VisibleChunkRefGPU))) ||
            (!p_handoff && !create(b.splat_ref_buffer, uint64_t(p_capacity) * sizeof(SplatRefGPU))) ||
            (p_relative && ((!p_handoff && !create(b.hlod_draw_entry_buffer, uint64_t(p_capacity) * sizeof(uint32_t))) ||
                    !create(b.hlod_page_table_buffer, hlod_page_table_bytes(p_world, p_streaming ? p_atlas_records : 0u), page_table_initial.ptr()) ||
                    !create(b.hlod_page_owner_buffer, hlod_page_owner_bytes(p_streaming ? p_atlas_records : 0u), page_owner_initial.ptr()))) ||
            !create(b.counter_buffer, 3 * sizeof(uint32_t)) ||
            !create(b.chunk_dispatch_buffer, 3 * sizeof(uint32_t), nullptr, true) ||
            !create(b.indirect_count_buffer, sizeof(GaussianSplatting::IndirectDispatchLayout), nullptr, true) ||
            !create(b.instance_count_buffer, sizeof(GaussianSplatting::IndirectDispatchLayout))) {
        return false;
    }
    if (p_previous && node_count && (p_rd->buffer_copy(p_previous->buffers.hlod_page_table_buffer, b.hlod_page_table_buffer, 0, 0,
                              uint32_t(hlod_page_table_bytes(p_world, p_streaming ? p_atlas_records : 0u))) != OK ||
                p_rd->buffer_copy(p_previous->buffers.hlod_page_owner_buffer, b.hlod_page_owner_buffer, 0, 0,
                              uint32_t(hlod_page_owner_bytes(p_streaming ? p_atlas_records : 0u))) != OK || p_rd->buffer_copy(p_previous->buffers.chunk_meta_buffer, b.chunk_meta_buffer, 0, 0,
                              node_count * sizeof(ChunkMetaGPU)) != OK ||
                (p_quantized && p_rd->buffer_copy(p_previous->buffers.quantization_buffer, b.quantization_buffer, 0, 0,
                                       node_count * sizeof(ChunkQuantizationGPU)) != OK))) { return false; }
    // #2048: the world and every object that stays. The caller uploads the new ones behind them.
    const auto copy_records = [&](uint64_t p_from, uint64_t p_to, uint64_t p_count) {
        return p_count == 0 || p_rd->buffer_copy(held->buffers.atlas_gaussian_buffer, b.atlas_gaussian_buffer, uint32_t(p_from * record_stride),
                uint32_t(p_to * record_stride), uint32_t(p_count * record_stride)) == OK;
    };
    if (p_previous && copies && !copy_records(0, 0, records)) { return false; }
    for (const HlodInstancePayload::Move &move : p_instances.moves) {
        if (!copy_records(held->instance_base + move.from, records + move.to, move.count)) { return false; }
    }
    if ((p_streaming || uploaded) && !p_previous && packed_records != 0) {
        // The streamed atlas's world pages start empty; the instance tail is resident from the start (the streamer only
        // ever addresses its pages and the world's node-indexed tables, so the two regions are disjoint).
        const void *tail = p_quantized ? static_cast<const void *>(p_instances.quantized.ptr()) : static_cast<const void *>(p_instances.raw.ptr());
        if (p_rd->buffer_update(b.atlas_gaussian_buffer, uint32_t((records + p_instances.first_new) * record_stride), uint32_t(packed_records * record_stride), tail) != OK) {
            return false;
        }
    }
    b.quantization_required = p_quantized;
    b.atlas_gaussian_count = uint32_t(total_records);
    b.instance_count = row_count;
    // Canonical: the GPU culler's per-asset chunk dispatch (the largest asset). Relative: the candidate count it reports.
    b.dispatch_chunk_count = p_relative ? chunk_count + region.chunk_count : max_asset_chunks;
    b.max_visible_chunks = visible_chunks;
    b.max_visible_splats = p_capacity;
    // Both bundles belong to the resident route. Preserve its per-splat
    // frustum/size/distance culling; the streamed-world exception is separate.
    // Relative center reconstruction and draw-list dispatch use hlod_relative.
    b.world_submission_active = false;
    b.hlod_relative = p_relative;
    b.hlod_source_generation = p_world.generation;
    r_bundle.generation = p_world.generation;
    r_bundle.device_id = p_rd->get_device_instance_id();
    r_bundle.quantized = p_quantized;
    r_bundle.instance_chunks = p_instances.chunk_meta;
    r_bundle.instance_quantization = p_instances.quantization;
    r_bundle.instance_assets = p_instances.asset_meta;
    r_bundle.instance_base = records;
    if (p_handoff && r_bundle.owned_count + 2 > std::size(r_bundle.owned)) { return false; }
    return r_bundle.bytes + (p_handoff ? p_handoff->bytes : 0u) == hlod_bundle_bytes(p_world, p_relative, p_quantized, p_capacity, row_count, region, p_streaming ? p_atlas_records : 0) -
            (p_previous && !copies ? total_records * record_stride : 0u);
}
}

// The streamer's content-invalidation hook for the light views' owners (hlod_light_view_world_cut.cpp, one-route PR-5b).
void gs_hlod_light_view_invalidate_content_range(void *p_context, uint32_t p_first_record, uint32_t p_record_count) {
    hlod_invalidate_content_range(p_context, p_first_record, p_record_count);
}

void GaussianSplatRenderer::release_hlod_bundle(GaussianRenderFacadeState::HlodBundle &r_bundle) {
    // Until teardown, retain a conservative charge: RD deferred destruction has no
    // renderer-local completion fence. Never infer disposal from a frame count.
    get_resource_state().hlod_retired_bytes += r_bundle.bytes;
    for (uint32_t i = 0; i < r_bundle.owned_count; ++i) {
        free_owned_resource(get_device_state().rd, r_bundle.owned[i]);
    }
    r_bundle = GaussianRenderFacadeState::HlodBundle();
}

// PR-11a-3c1 (review B1): drops a pending rebuild candidate. Its streamer drains its workers (and returns its page leases)
// before its page store shuts down and its RIDs are freed; the assets it held out are admitted again. p_cancelled counts a
// candidate that never reached its commit.
static void hlod_release_candidate(GaussianSplatRenderer *p_renderer, GaussianRenderFacadeState::ResourceState::HlodPendingCandidate &r_candidate) {
    if (r_candidate.streamer.is_valid()) {
        r_candidate.streamer->shutdown();
        r_candidate.streamer.unref();
    }
    if (r_candidate.page_store) {
        r_candidate.page_store->shutdown();
        r_candidate.page_store.reset();
    }
    p_renderer->release_hlod_bundle(r_candidate.relative);
    r_candidate = GaussianRenderFacadeState::ResourceState::HlodPendingCandidate();
}

static void hlod_drop_pending_candidate(GaussianSplatRenderer *p_renderer, bool p_cancelled) {
    auto &state = p_renderer->get_resource_state();
    if (!state.hlod_pending_candidate.active) { return; }
    hlod_release_candidate(p_renderer, state.hlod_pending_candidate);
    if (p_cancelled) { ++state.hlod_candidate_root_prime_failures; }
}

static HlodNodeStreamer::Buffers hlod_stream_buffers(const GaussianRenderFacadeState::HlodBundle &p_bundle) {
    HlodNodeStreamer::Buffers buffers;
    buffers.atlas = p_bundle.buffers.atlas_gaussian_buffer;
    buffers.page_table = p_bundle.buffers.hlod_page_table_buffer;
    buffers.page_owner = p_bundle.buffers.hlod_page_owner_buffer;
    buffers.chunk_meta = p_bundle.buffers.chunk_meta_buffer;
    buffers.quantization = p_bundle.buffers.quantization_buffer;
    return buffers;
}

static HlodNodeStreamer::Config hlod_stream_config() {
    HlodNodeStreamer::Config config;
    ProjectSettings *settings = ProjectSettings::get_singleton();
    config.staging_upload_clamp_bytes = GSUploadSizing::staging_clamp_bytes(
            gs::settings::get_uint(settings, "rendering/rendering_device/staging_buffer/max_size_mb", 128u),
            MAX<uint32_t>(2u, gs::settings::get_uint(settings, "rendering/rendering_device/vsync/frame_queue_size", 2u)));
    OS *os = OS::get_singleton();
    WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
    config.set_worker_pool(os ? uint32_t(MAX(0, os->get_processor_count())) : 0u, pool ? uint32_t(MAX(0, pool->get_thread_count())) : 0u);
    // Keep HLOD's own 16 jobs / 8 MiB read cap / 32 MiB per frame. Runner
    // defaults give 128 MiB / 2 = 64 MiB staging, above 32 MiB, and a
    // 32-thread runner keeps 16 job slots; no chunk tuning is adopted.
    return config;
}

// Starts the streamer of a pool, and for a paged world the page store it reads with. False: whoever owns both releases them.
static bool hlod_start_streamer(const Ref<GaussianSplatHlodRuntimeData> &p_served, const HlodNodeStreamer::Config &p_config, uint64_t p_world_generation,
        uint64_t p_device, std::unique_ptr<PayloadPageStore> &r_page_store, Ref<HlodNodeStreamer> &r_streamer) {
    r_streamer.instantiate();
    // World generation = the immutable snapshot object, device generation = the device instance.
    if (!p_served->is_paged()) { return r_streamer->init(p_served, p_config, p_world_generation, p_device); }
    r_page_store = std::make_unique<PayloadPageStore>();
    PayloadPageStore::Config store_config;
    // These are HLOD's existing job/read bounds, not chunk-route
    // defaults. The transport cap accommodates its one-node exception;
    // continuous admission remains governed by the streamer envelope.
    store_config.reader_count = p_config.page_store_reader_count();
    store_config.max_bytes_in_flight = MAX(p_config.max_inflight_read_bytes, p_served->paged_source->get_max_record_bytes());
    store_config.max_idle_handles = 0;
    store_config.admission_policy = PayloadPageStore::ADMIT_RETAINED_BYTES;
    // Destroy idle decoder contexts, so their scratch never survives
    // the job's working-set reservation or becomes an uncharged cache.
    store_config.decoder_retention_cap = 0;
    return r_page_store->start(store_config) == OK &&
            r_streamer->init_with_page_store(p_served, p_config, p_world_generation, p_device, *r_page_store) == OK;
}

// How many pages a streamed pool gets, and how much of it the tail for splat objects.
struct HlodPagePrice {
    uint64_t region_records = 0;
    uint64_t record_stride = 0;
    uint32_t page_splats = 0;
    uint64_t node_pages = 0; // Of the whole world.
    uint64_t root_pages = 0;
    uint64_t fixed_bytes = 0; // Of the bundle, whatever the number of pages.
    uint64_t owned_cap = 0;
    uint64_t scratch_fixed = 0;
    uint64_t scratch_per_record = 0;
    uint64_t page_bookkeeping_bytes = 0;
    uint32_t tail_percent = 0;

    uint64_t pages(uint64_t p_limit, uint64_t p_atlas, uint64_t p_live, uint64_t &r_tail, bool *r_tail_overflow = nullptr, bool *r_tail_crowds_root = nullptr) const {
        // PR1b: the instance region's records get their frame scratch too.
        const uint64_t with_objects = ResidentAtlasBudget::hlod_stream_page_budget_with_instances(p_atlas, region_records,
                record_stride, page_splats, node_pages, fixed_bytes, owned_cap, p_limit, p_live, scratch_fixed, scratch_per_record, page_bookkeeping_bytes);
        // Only unused pages inside the same atlas/owned/ledger/scratch envelope are eligible for the tail.
        const uint64_t page_budget = ResidentAtlasBudget::hlod_stream_page_budget(p_atlas, record_stride, page_splats,
                UINT64_MAX, fixed_bytes - region_records * record_stride, owned_cap, p_limit, p_live, scratch_fixed, scratch_per_record, page_bookkeeping_bytes);
        const auto placement = gs_hlod_bundle::place_object_tail(node_pages, page_budget, tail_percent);
        const uint64_t tail_records = placement.tail_pages * page_splats;
        if (placement.tail_pages && region_records <= tail_records && placement.world_pages >= root_pages) {
            r_tail = tail_records;
            return placement.world_pages;
        }
        if (r_tail_overflow) { *r_tail_overflow = region_records > tail_records; }
        if (r_tail_crowds_root) { *r_tail_crowds_root = placement.tail_pages && placement.world_pages < root_pages; }
        return with_objects;
    }
};

static uint64_t hlod_world_pages(const GaussianSplatHlodRuntimeData &p_data, uint32_t p_page_splats) {
    uint64_t pages = 0;
    for (int n = 0; n < p_data.nodes.size(); ++n) { pages += (uint64_t(p_data.nodes[n].topology.payload_count) + p_page_splats - 1u) / p_page_splats; }
    return pages;
}

void GaussianSplatRenderer::release_hlod_resources(bool p_renderer_teardown) {
    auto &state = get_resource_state();
    // A candidate prepared next to the bundle released here has nothing left to replace (the commit takes it out first).
    hlod_drop_pending_candidate(this, true);
    if (p_renderer_teardown) { _drop_incoming_world(); }
    else if (state.hlod_incoming.stream.borrows_outputs) { _restart_incoming_stream(); }
    hlod_world_drawn.store(false, std::memory_order_release);
    const uint64_t refused_frame = p_renderer_teardown ? UINT64_MAX :
            gs_shadow_caster::retained_refusal_frame(hlod_shadow_rows_latched(), hlod_shadow_colour_refused(),
                    state.hlod_shadow_rows_server_frame, state.hlod_shadow_rows_contract_refused_frame);
#ifdef TESTS_ENABLED
    state.hlod_test_sort_count_buffer = RID();
#endif
    if (get_instance_pipeline_buffers().atlas_gaussian_buffer == state.hlod_relative.buffers.atlas_gaussian_buffer) {
        clear_instance_pipeline_buffers();
    }
    if (state.hlod_streamer.is_valid()) {
        const Ref<GaussianSplatHlodRuntimeData> data = state.hlod_streamer->get_data();
        if (state.hlod_streamer->is_active() && data.is_valid() && data->is_stale(0) && data->source_world.is_valid()) {
            state.hlod_streamer->get_base_pages(state.hlod_edited_base_views, state.hlod_edited_base_world);
            state.hlod_edited_base_source = uint64_t(data->source_world->get_instance_id());
        }
        state.hlod_streamer->shutdown(); // Joins packers and returns stored pages/decoder leases before their owner is freed.
        state.hlod_streamer.unref();
    }
    if (state.hlod_page_store) {
        state.hlod_page_store->shutdown();
        state.hlod_page_store.reset();
    }
    release_hlod_bundle(state.hlod_relative);
    state.device_vram_ledger.clear_hlod_reports();
    // The record storage outlives the bundle. What the last view needed of it does not count for the next one. The wait after an
    // exchange that did not last stays: a rebuild must not end it.
    auto &shrink = state.hlod_record_shrink;
    if (p_renderer_teardown || state.hlod_snapshot.is_valid() || state.hlod_prepared_snapshot.is_valid() ||
            state.hlod_objects_only_omits_world) {
        state.hlod_first_overlap_return = {};
    } else {
        state.hlod_first_overlap_return.forget_samples();
    }
    shrink.spare_since = shrink.pool_waits_since = {};
    shrink.target = 0;
    shrink.since_serial = tile_renderer_state.renderer.is_valid() ? tile_renderer_state.renderer->get_frame_serial() + 1u : 0u;
    state.hlod_streaming = false;
    state.hlod_stream_atlas_records = 0;
    state.hlod_stream_atlas_limit_bytes = 0;
    state.hlod_stream_atlas_limit_bound = 0;
    state.hlod_stream_ready_frames = state.hlod_stream_loading_frames = state.hlod_stream_first_ready_frame = 0;
    state.hlod_stream_frames = 0;
    state.hlod_prepared_snapshot.unref();
    state.hlod_objects_only = false;
    state.hlod_objects_only_omits_world = false;
    state.hlod_objects_only_generation = 0;
    state.hlod_cut_telemetry.valid = false;
    state.hlod_active = false;
    state.hlod_frame_active = false;
    state.hlod_drawn_nodes_paged_total = state.hlod_drawn_nodes_contiguous_total = 0;
    state.hlod_selected_nodes = state.hlod_selected_parents = state.hlod_visited_nodes = 0;
    state.hlod_drawn_nodes_paged = state.hlod_drawn_nodes_contiguous = 0;
    state.hlod_selected_splats = 0;
    state.hlod_instance_generation = state.hlod_instance_asset_generation = state.hlod_grading_generation = state.hlod_prepared_owner_key = 0;
    state.hlod_instance_refresh_failed_asset_generation = 0;
    state.hlod_instance_rows = 0;
    state.hlod_shadow_caster_record = gs_shadow_caster::FrameRecord(); // The buffers it names are gone.
    state.hlod_shadow_record_world_drawn = false;
    state.hlod_shadow_content = gs_shadow_refresh::PublishedContent();
    state.hlod_shadow_index = gs_shadow_refresh::ContentIndex();
    state.hlod_shadow_face_cull.clear();
    state.hlod_shadow_light_view.clear();
    state.hlod_shadow_light_record = gs_shadow_caster::FrameRecord();
    state.hlod_shadow_rows_server_frame = UINT64_MAX;
    state.hlod_shadow_rows_bundle_builds = 0;
    state.hlod_shadow_rows_contract_refused_frame = refused_frame;
    state.hlod_shadow_rows_generation = 0;
    state.hlod_shadow_rows_refusal = refused_frame != UINT64_MAX ?
            gs_shadow_caster::Refusal::BUNDLE_CHANGED : gs_shadow_caster::Refusal::ROWS_NOT_CURRENT;
    state.hlod_shadow_rows_entered_this_frame_not_cast = 0;
    state.hlod_instance_region = gs_hlod_bundle::InstanceRegion();
    state.hlod_unused_assets_yield = state.hlod_unused_assets_yield_asked = false;
    state.hlod_instance_row_data = gs_hlod_bundle::Rows();
    state.hlod_instance_row_keys.clear();
    state.hlod_relative_capacity = 0;
    state.hlod_remap_asset_generation = 0;
    state.hlod_world_draw_records = state.hlod_instance_draw_records = 0;
    state.clear_hlod_level_drawn();
    state.hlod_instance_draws.clear();
    frame_context_manager.clear_hlod_views();
    if (!p_renderer_teardown) {
        publish_hlod_shadow_rows_snapshot();
    }
}

// Every HLOD bundle build records why it happened and when (render stats hlod_last_rebuild_reason / _frame).
static void hlod_record_bundle_build(GaussianRenderFacadeState::ResourceState &r_state, gs_hlod_route_clock::RendererFrame p_frame) {
    r_state.hlod_last_rebuild_reason = r_state.hlod_pending_rebuild_reason.is_empty() ? String("no_prepared_bundle")
            : r_state.hlod_pending_rebuild_reason;
    r_state.hlod_pending_rebuild_reason = String();
    r_state.hlod_last_rebuild_frame = p_frame;
}

bool GaussianSplatRenderer::is_hlod_prepared_contract_current() const {
    return hlod_prepared_contract_change().action != gs_hlod_bundle::ContractChangeAction::FULL_REBUILD;
}

// A provisional root is refined once the view has its grid and the old allocations have retired.
// Wait for the grid before asking the shadow pass to give way: during a drag it changes every frame,
// and repeated backoff would keep the coarse root long after the last resize. Without a matching
// admission retain the measured-pressure rule (more than 5% of G).
// Not a contract change: the bundle stays the frame's. Asked at the publication only. As part of the contract it came due in
// the middle of a frame, when the view's grid left the outstanding frame class, and that frame's own bind released the pool
// it was about to draw.
bool GaussianSplatRenderer::hlod_repriced_refinement_due() const {
    const auto &state = get_resource_state();
    RenderingDevice *rd = get_device_state().rd;
    const Ref<GaussianSplatHlodRuntimeData> input = state.hlod_snapshot;
    const auto &tile = tile_renderer_state.renderer;
    if (!rd || input.is_null() || !state.hlod_streaming || state.hlod_objects_only || state.hlod_streamer.is_null() ||
            !state.hlod_prepared_snapshot.is_valid() || !state.hlod_repriced_refine_frame.is_set() || state.hlod_repriced_reserve_bytes == UINT64_MAX) { return false; }
    const uint64_t limit = hlod_route_limit_of(state, rd);
    // A record storage that is about to become smaller goes first: the pool would take the room both sizes need for a moment (#1727).
    const auto &shrink = state.hlod_record_shrink;
    if (shrink.spare_since.is_set() && shrink.spare_usec == gs_hlod_bundle::RECORD_STORAGE_SPARE_USEC && hlod_record_exchange_fits(hlod_record_storage_wanted()) && (!shrink.pool_waits_since.is_set() ||
                gs_hlod_route_clock::WallTime(OS::get_singleton()->get_ticks_usec()).since(shrink.pool_waits_since) < gs_hlod_bundle::RECORD_STORAGE_WAIT_USEC)) { return false; }
    if (state.hlod_repriced_reserve_g != limit || !RouteOwnedLedger::retire_expired(state.hlod_repriced_refine_frame,
                gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame()), MAX(rd->get_frame_delay() + 1u, state.hlod_repriced_refine_wait))) { return false; }
    const uint64_t total = state.hlod_route_ledger.total();
    if (hlod_matching_admission(state, limit)) {
        return state.hlod_attempt_view_need_bytes == 0 && state.hlod_route_ledger.retiring_bytes() == 0;
    }
    if (MAX(state.hlod_repriced_reserve_bytes, gs_hlod_budget::sat_add(total, state.hlod_repriced_refine_retiring_bytes)) <=
            gs_hlod_budget::sat_add(total, limit / 100u * gs_hlod_budget::MARGIN_PERCENT)) { return false; }
    const uint64_t reserved = gs_hlod_budget::sat_add(total, gs_hlod_budget::sat_add(hlod_outstanding_frame_class(state, limit),
            tile.is_valid() ? tile->get_hlod_scratch_fixed_growth_bytes(state.hlod_relative_capacity,
                    hlod_smallest_pool_packs(state, *input.ptr(), pipeline_features_effective.enable_packed_stage_data,
                            state.hlod_streamer->get_residency().config().page_splats, state.hlod_instance_region.drawn_records())) : 0u));
    // A refinement can reuse the drawing bundle's output buffers. Only the exact page price below
    // knows the size that fits next to the still-live atlas and tables.
    return reserved < limit;
}

// Whether the smallest pool fits G next to a view that still allocates `p_view_bytes`, once the present pool is gone and its
// bytes are freed: the price a re-pricing for that view ends at. Asked only while two view sizes share the route: no, and the
// pool is not given up for the view, nor is the other view's pool priced for it. Unknown (no attempt yet): yes.
bool GaussianSplatRenderer::hlod_root_fits_beside(uint64_t p_view_bytes, uint64_t p_released_bytes) const { // `p_released_bytes`: live now, gone by then.
    const auto &state = get_resource_state();
    RenderingDevice *rd = get_device_state().rd;
    const Ref<TileRenderer> &tile = tile_renderer_state.renderer;
    const Ref<GaussianSplatHlodRuntimeData> input = state.hlod_snapshot;
    if (!rd || tile.is_null() || input.is_null() || state.hlod_root_pool_world != uint64_t(input->get_instance_id())) { return true; }
    using gs_hlod_budget::sat_add;
    const uint64_t limit = hlod_route_limit_of(state, rd);
    const uint64_t held = state.hlod_route_ledger.live_bytes(), live = held - MIN(held, p_released_bytes);
    const uint64_t others = sat_add(live - MIN(live, state.hlod_route_ledger.live_bytes(RouteOwnedLedger::BUNDLE)), p_view_bytes);
    const uint64_t outstanding = hlod_outstanding_frame_class(state, limit);
    const uint64_t scratch = tile->get_hlod_scratch_fixed_growth_bytes(state.hlod_root_pool_capacity,
            hlod_smallest_pool_packs(state, *input.ptr(), pipeline_features_effective.enable_packed_stage_data, HlodNodeStreamer::Config().page_splats,
                    state.hlod_instance_region.drawn_records()));
    const uint64_t pool = sat_add(state.hlod_root_pool_bytes, sat_add(scratch, outstanding - MIN(outstanding, p_view_bytes)));
    const auto atlas = hlod_streamed_atlas_limit(rd->get_device_memory_budget(), limit,
            gs::settings::get_uint(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u),
            tile, state.hlod_root_pool_capacity, device_storage_buffer_binding_limit(state, rd), others);
    gs_hlod_budget::PoolChange change; // The question of the pool pricing: does any pool come of it?
    change.coarsest_pages = 1;
    change.later_pages = sat_add(others, pool) <= limit && atlas.bound != DeviceVramLedger::StreamedAtlasBound::NO_LEDGER_SHARE &&
            atlas.bytes >= state.hlod_root_pool_atlas_bytes;
    change.coarsest_bytes = pool;
    change.used_bytes = sat_add(live, p_view_bytes);
    change.limit = limit;
    return gs_hlod_budget::choose_pool(change) != gs_hlod_budget::PoolChoice::WAIT;
}

gs_hlod_bundle::ContractChangeDecision GaussianSplatRenderer::hlod_prepared_contract_change(const char **r_branch) const {
    gs_hlod_bundle::ContractChange change;
    // r_branch names the check that decided a full rebuild (render stat hlod_last_rebuild_reason).
    const auto branch = [&](const char *p_branch) {
        if (r_branch) { *r_branch = p_branch; }
    };
    const auto resources_changed = [&](const char *p_branch) {
        branch(p_branch);
        auto invalid = change;
        invalid.resources_current = false;
        return gs_hlod_bundle::hlod_contract_change_action(invalid);
    };
    const auto &state = get_resource_state();
    const Ref<GaussianSplatHlodRuntimeData> input = state.hlod_prepared_snapshot;
    const HlodWorld world = HlodWorld::prepared(state);
    RenderingDevice *rd = get_device_state().rd;
    auto *director = GaussianSplatSceneDirector::get_singleton();
    if (state.hlod_objects_only) {
        // P0 absent: current while no world can take the world path (a world that gains its cut rebuilds as a world bundle).
        // PR-11a-3b-2: one that omits the world the route cannot serve this frame stays current next to the open world route.
        if (!rd || !director || world.generation == 0 || (hlod_world_route_available() && !state.hlod_objects_only_omits_world)) {
            branch("objects_only_world_route");
            change.world_device_source_current = false;
            return gs_hlod_bundle::hlod_contract_change_action(change);
        }
    } else if (input.is_null() || input != state.hlod_snapshot || !input->is_current() ||
            input->source_data != get_scene_state().gaussian_data || !rd || !director ||
            !director->has_hlod_world_submission(this, state.hlod_owner_key) ||
            state.hlod_prepared_owner_key != state.hlod_owner_key) {
        branch("world_device_or_source");
        change.world_device_source_current = false;
        return gs_hlod_bundle::hlod_contract_change_action(change);
    }
    // While its replacement loads the root, the accepted bundle is judged by its own values, not by the settings of now.
    const bool held = state.hlod_pending_candidate.holds_accepted();
    if (state.hlod_instance_rows == 0 ||
            (!held && state.hlod_grading_generation != state.instance_grading_defaults_generation.load(std::memory_order_relaxed)) ||
            subsystem_state.sorting_pipeline.is_null() || subsystem_state.sorting_pipeline->get_sort_resource_device() != rd) {
        return resources_changed("rows_grading_or_sorter");
    }
    change.prepared_asset_generation = state.hlod_instance_asset_generation;
    change.asset_generation = hlod_admitted_asset_generation(director);
    change.instance_refresh_failed_asset_generation = state.hlod_instance_refresh_failed_asset_generation;
    change.prepared_row_generation = state.hlod_instance_generation;
    change.row_generation = hlod_row_generation(director);
    const bool quantized = held ? state.hlod_relative.quantized : g_quantization_config.per_chunk_quantization;
    if (quantized && !held && (
            state.hlod_position_bits != MIN(g_quantization_config.position_bits, GS_QUANTIZED_BITS_MAX) ||
            state.hlod_scale_bits != MIN(g_quantization_config.scale_bits, GS_QUANTIZED_BITS_MAX) ||
            state.hlod_quantize_scales != g_quantization_config.quantize_scales)) { return resources_changed("quantization"); }
    // PR1b: capacities include the packed node assets. PR-11a-3c2 (M-c2-1 wiring): the capacity is the route's splat reserve
    // K_res (hlod_splat_capacity), not max_splats, so a max_splats change inside the reserve rebuilds nothing; a need above
    // it (a new admission) rebuilds.
    const gs_hlod_bundle::InstanceRegion &region = state.hlod_instance_region;
    if (!held && !object_detail_current(this, region, world.present() ? world.generation : 0, quantized)) {
        return resources_changed("object_detail");
    }
    if (!held && state.hlod_unused_assets_yield) { return resources_changed("unused_objects_yield"); }
    const uint32_t relative_capacity = held ? state.hlod_relative_capacity : hlod_splat_capacity(world.leaves(),
            world.present() ? world.generation : HLOD_OBJECTS_ONLY_RESERVE_KEY, region, world.present());
    if (relative_capacity != state.hlod_relative_capacity) { return resources_changed("capacity"); }
    const bool streaming = state.hlod_streaming;
    const uint32_t sort_capacity = relative_capacity;
    const SortBufferHandles sort = subsystem_state.sorting_pipeline->get_buffer_handles();
    if (!sort.valid || sort.capacity < sort_capacity ||
            !rd->buffer_is_valid(sort.keys_buffer) || !rd->buffer_is_valid(sort.indices_buffer)) { return resources_changed("sort_buffers"); }
    if (streaming && hlod_streaming_unsupported_reason(nullptr) != nullptr) { return resources_changed("streaming_unsupported"); } // Release; republish decides again.
    if (streaming && (state.hlod_streamer.is_null() || !state.hlod_streamer->is_active() || !world.present() ||
            (world.paged() && !state.hlod_page_store) ||
            state.hlod_streamer->get_residency().device_generation() != rd->get_device_instance_id() ||
            state.hlod_streamer->get_residency().world_generation() != world.generation ||
            state.hlod_stream_atlas_records == 0)) { return resources_changed("streamer_state"); }
    {
        // The route's one bundle (PR-11a-1 deleted the canonical whole-tree copy, path (c)).
        const auto &bundle = state.hlod_relative;
        const auto &b = bundle.buffers;
        if (bundle.generation != world.generation || bundle.device_id != rd->get_device_instance_id() ||
                bundle.quantized != quantized || b.quantization_required != quantized || !b.hlod_relative ||
                b.hlod_source_generation != bundle.generation || b.instance_count != state.hlod_instance_rows ||
                uint64_t(b.atlas_gaussian_count) != (streaming ? uint64_t(state.hlod_stream_atlas_records) : uint64_t(world.leaves()) + world.parents()) + MAX(region.records, region.reserved_records) ||
                b.max_visible_splats != relative_capacity ||
                uint64_t(b.max_visible_chunks) != gs_hlod_bundle::visible_chunk_capacity(world.nodes(), true, region) ||
                uint64_t(bundle.draw_entries.size()) != gs_hlod_bundle::visible_chunk_capacity(world.nodes(), true, region) ||
                bundle.owned_count != uint32_t(15 + int(quantized)) ||
                bundle.bytes != hlod_bundle_bytes(world, true, quantized, b.max_visible_splats, state.hlod_instance_rows,
                        region, streaming ? state.hlod_stream_atlas_records : 0)) { return resources_changed("bundle_layout"); }
        for (uint32_t i = 0; i < bundle.owned_count; ++i) {
            if (!bundle.owned[i].is_valid() || get_resource_owner(bundle.owned[i], nullptr) != rd ||
                    !rd->buffer_is_valid(bundle.owned[i])) { return resources_changed("owned_buffer_invalid"); }
        }
        auto ready = b;
        ready.sort_key_buffer = sort.keys_buffer;
        ready.sort_value_buffer = sort.indices_buffer;
        // A prepared relative bundle has no cut content serial until its first
        // publication. Check resources here; the full published-content contract
        // is checked after assigning the real serial in publish_hlod_bundle().
        if (!b.hlod_page_table_buffer.is_valid() || !b.hlod_page_owner_buffer.is_valid() ||
                get_resource_owner(b.hlod_page_table_buffer, nullptr) != rd || !rd->buffer_is_valid(b.hlod_page_table_buffer) ||
                get_resource_owner(b.hlod_page_owner_buffer, nullptr) != rd || !rd->buffer_is_valid(b.hlod_page_owner_buffer) ||
                !b.hlod_draw_entry_buffer.is_valid() ||
                get_resource_owner(b.hlod_draw_entry_buffer, nullptr) != rd ||
                !rd->buffer_is_valid(b.hlod_draw_entry_buffer)) { return resources_changed("page_or_draw_entry_buffer"); }
        if (!GaussianSplatting::InstancePipelineContract::has_atlas_buffers(ready) ||
                !GaussianSplatting::InstancePipelineContract::has_cull_buffers(ready) ||
                GaussianSplatting::InstancePipelineContract::first_sort_violation(ready) != InvariantViolationReason::NONE ||
                GaussianSplatting::InstancePipelineContract::first_raster_violation(ready) != InvariantViolationReason::NONE) { return resources_changed("pipeline_contract"); }
    }
    const uint64_t budget = rd->get_device_memory_budget();
    // PR-11a-3c3: the route's limit G, as the publication prices it (hlod_route_ledger).
    const uint64_t limit = hlod_route_limit_of(state, rd);
    const uint32_t override_mb = gs::settings::get_uint(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u);
    // A streamed atlas is held to the limit its pages were priced against (BV-17), a whole tree to the resident one. Both
    // stay within one bindable storage buffer of the device (Codex F7).
    const uint64_t max_buffer = device_storage_buffer_binding_limit(state, rd);
    const uint64_t atlas_limit = streaming
            ? hlod_streamed_atlas_limit(budget, limit, override_mb, tile_renderer_state.renderer, relative_capacity, max_buffer,
                      hlod_applied_pool_reserve(state, limit)).bytes
            : MIN(DeviceVramLedger::atlas_limit_for_device(budget, override_mb), max_buffer);
    uint64_t bytes = 0;
    const bool fits = ((streaming ? uint64_t(state.hlod_stream_atlas_records) : uint64_t(world.leaves()) + world.parents()) + MAX(region.records, region.reserved_records)) *
                    (quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian)) <= atlas_limit &&
            get_hlod_owned_byte_upper_bound(bytes) &&
            // PR-11a-3c4: the prepared bundle fits by the route's LIVE bytes; bytes it released and the device has not yet
            // freed retire within the frame delay and do not make a current bundle stale (FRAME_OVER_BUDGET holds it).
            // A re-pricing for a refused view's grid growth counts that growth (plan section 2.4): the bundle is rebuilt for it.
            ResidentAtlasBudget::hlod_prepared_fits(state.hlod_relative.bytes, gs_hlod_budget::sat_add(MIN(bytes, state.hlod_route_ledger.live_bytes()),
                    // The same for the textures of the transparent order, which a view waits for.
                    (state.hlod_frame_over_budget_repricing ? state.hlod_frame_over_budget_growth_bytes : 0u) +
                            (streaming ? state.hlod_transparent_order.yield_bytes : 0u)), limit,
                    state.hlod_objects_only ? hlod_objects_only_cap_for(limit) : hlod_owned_cap_for(streaming, limit));
    if (!held && !fits) { return resources_changed("memory_fit"); }
    if (change.prepared_asset_generation != change.asset_generation) {
#ifdef TESTS_ENABLED
        if (GSSplatIdentityTestControl::asset_set_reset.load()) { return resources_changed("test_asset_set_reset"); }
#endif
        gs_hlod_bundle::Rows rows;
        LocalVector<uint64_t> keys;
        gs_hlod_bundle::InstanceRegion kept;
        if (hlod_region_reuse(this, director, rows, keys, kept) != HlodRegionReuse::NONE) { return gs_hlod_bundle::hlod_contract_change_action(change); }
        // Without a world, the entire atlas is the object tail. Only an
        // exact-size replacement can refresh it without moving any storage.
        if (state.hlod_objects_only && !state.hlod_objects_only_omits_world && state.hlod_snapshot.is_null() &&
                state.hlod_world_producer_reason.is_empty() && get_incoming_world_state() == IncomingWorldState::NONE &&
                !state.hlod_pending_candidate.active && !state.hlod_incoming.packed && !state.hlod_incoming.stream.active &&
                !state.hlod_frame_over_budget_repricing && !state.hlod_frame_over_budget_held &&
                region.assets.size() == 1 && region.records && !region.reserved_records && hlod_instance_records(director, this, true) == region.records) {
            return gs_hlod_bundle::hlod_contract_change_action(change);
        }
        if (!streaming || region.reserved_records == 0) { return resources_changed("asset_set_not_streamed"); }
        const uint32_t page = state.hlod_streamer->get_residency().config().page_splats;
        const uint64_t records = hlod_instance_records(director, this);
        change.object_pages = records == UINT64_MAX ? UINT64_MAX : records / page + uint64_t(records % page != 0);
        change.reserved_object_pages = (region.reserved_records + page - 1u) / page; // A root's pool reserves exactly what it holds.
    }
    return gs_hlod_bundle::hlod_contract_change_action(change);
}

// #1630: the signature of a draw list as uploaded, its record count and its bytes (DrawnNodeGPU has no padding). It keys the
// content generation publish_hlod_bundle() derives, so it must change whenever the uploaded list does.
static uint64_t hlod_draw_list_signature(const DrawnNodeGPU *p_records, uint32_t p_count) {
    static_assert(sizeof(DrawnNodeGPU) == 32, "DrawnNodeGPU must stay padding-free for its byte signature");
    uint64_t signature = _mix_generation(0x3c6ef372fe94f82bULL, p_count);
    if (p_count > 0 && p_records) {
        const int bytes = int(uint64_t(p_count) * sizeof(DrawnNodeGPU));
        signature = _mix_generation(signature, hash_murmur3_buffer(p_records, bytes, 0x9747b28cu));
        signature = _mix_generation(signature, hash_murmur3_buffer(p_records, bytes, 0x85ebca6bu));
    }
    return signature;
}

// The bundle of a frame that draws no world splats: the relative bundle with an empty world draw list, plus this view's
// object records when given. Every world kind idles the same way since PR-11a-1 deleted path (c) (the canonical
// GPU-culled whole-tree copy a whole-tree world used to fall back to): a refused view never draws a whole tree.
bool GaussianSplatRenderer::idle_hlod_bundle(bool p_with_instances, uint64_t p_origin_revision) {
    auto &state = get_resource_state();
    const auto change = hlod_prepared_contract_change();
    if (hlod_shadow_colour_refused() || (hlod_shadow_rows_latched() && change.action != gs_hlod_bundle::ContractChangeAction::ROWS_ONLY)) {
        note_hlod_shadow_rows_contract_refusal("idle_streaming_bundle");
        state.hlod_reason = "hlod_shadow_rows_contract_changed_within_frame";
        if (!hlod_shadow_colour_refused()) {
            state.hlod_shadow_rows_contract_refused_frame = state.hlod_shadow_rows_server_frame;
        }
        state.hlod_shadow_rows_refusal = gs_shadow_caster::Refusal::BUNDLE_CHANGED;
        state.hlod_active = state.hlod_frame_active = false;
        clear_instance_pipeline_buffers();
        publish_hlod_shadow_rows_snapshot();
        return false;
    }
    if (change.action == gs_hlod_bundle::ContractChangeAction::FULL_REBUILD) { return publish_hlod_bundle(true); }
    if (change.action == gs_hlod_bundle::ContractChangeAction::INSTANCE_REGION_ONLY) {
        if (!refresh_hlod_instance_region()) { return false; }
        // A refresh clears the selected draws. The caller's caster plan still
        // names the previous list and cannot be published with these tables.
        if (p_with_instances) { state.hlod_reason = "hlod_instance_region_changed_reprepare"; return false; }
    }
    auto &bundle = state.hlod_relative;
    RenderingDevice *rd = get_device_state().rd;
    // A failure keeps a specific cause that is already there, and otherwise names itself (it used to leave last frame's reason).
    auto idle_failed = [&](const char *p_reason) {
        if (state.hlod_reason.is_empty() || state.hlod_reason == "active" || state.hlod_reason == "prepared_awaiting_view_admission" ||
                state.hlod_reason == "hlod_publish_failed") {
            state.hlod_reason = p_reason;
        }
        return false;
    };
    if (!rd || !bundle.buffers.counter_buffer.is_valid() ||
            get_resource_owner(bundle.buffers.counter_buffer, nullptr) != rd) {
        return idle_failed("hlod_idle_bundle_unavailable");
    }
    // The world draws nothing: no world record. ADR 4.4: a loading world never hides the objects, so the view's instance
    // records (formed by prepare_hlod_frame for this view, offsets for `p_origin_revision`) are still drawn when given;
    // otherwise both the CPU draw count the cull stage reads and the GPU counter the sort reads are zero.
    const uint32_t instance_records = p_with_instances ? state.hlod_instance_draws.size() : 0u;
    if (instance_records > uint32_t(bundle.draw_entries.size())) { return idle_failed("hlod_idle_bundle_upload_failed"); }
    const uint32_t counters[3] = { instance_records, 0u, 0u };
    if ((instance_records && rd->buffer_update(bundle.buffers.visible_chunk_buffer, 0, instance_records * sizeof(DrawnNodeGPU),
                 state.hlod_instance_draws.ptr()) != OK) ||
            rd->buffer_update(bundle.buffers.counter_buffer, 0, sizeof(counters), counters) != OK) {
        return idle_failed("hlod_idle_bundle_upload_failed");
    }
    bundle.draw_list_signature = hlod_draw_list_signature(state.hlod_instance_draws.ptr(), instance_records);
    if (instance_records) {
        ++state.hlod_draw_list_uploads; // The draw list now holds the objects alone (a shadow caster record may name it).
    }
    bundle.buffers.hlod_draw_count = instance_records;
    if (instance_records) {
        bundle.buffers.hlod_origin_revision = p_origin_revision;
        state.hlod_origin_revision = p_origin_revision;
    }
    const bool published = publish_hlod_bundle(true);
    if (published) {
        state.hlod_drawn_nodes_paged = 0;
        state.hlod_drawn_nodes_contiguous = instance_records;
        state.hlod_drawn_nodes_contiguous_total += instance_records;
    }
    state.hlod_active = false; // The restore after this frame idles again instead of re-binding a stale list.
    return published;
}

bool GaussianSplatRenderer::publish_hlod_bundle(bool p_relative) {
    auto &state = get_resource_state();
    // This is also the only restore entry. Never bind retained A after current B
    // has fallen back, even if the caller captured its restore intent before B.
    const auto change = hlod_prepared_contract_change();
    if (hlod_shadow_colour_refused() || (hlod_shadow_rows_latched() && change.action != gs_hlod_bundle::ContractChangeAction::ROWS_ONLY)) {
        note_hlod_shadow_rows_contract_refusal("publish_bundle");
        state.hlod_reason = "hlod_shadow_rows_contract_changed_within_frame";
        if (!hlod_shadow_colour_refused()) {
            state.hlod_shadow_rows_contract_refused_frame = state.hlod_shadow_rows_server_frame;
        }
        state.hlod_shadow_rows_refusal = gs_shadow_caster::Refusal::BUNDLE_CHANGED;
        state.hlod_active = state.hlod_frame_active = false;
        clear_instance_pipeline_buffers();
        publish_hlod_shadow_rows_snapshot();
        return false;
    }
    if (change.action == gs_hlod_bundle::ContractChangeAction::INSTANCE_REGION_ONLY) {
        if (!refresh_hlod_instance_region()) { return false; }
        // A cut uploaded before a concurrent asset edit names the old rows/tables.
        // Keep the refreshed world, but require selection before binding a relative list.
        if (p_relative) { state.hlod_reason = "hlod_instance_region_changed_reprepare"; return false; }
    }
    if (change.action == gs_hlod_bundle::ContractChangeAction::FULL_REBUILD) {
        if (change.reason == gs_hlod_bundle::ContractChangeReason::OBJECT_TAIL_OVERFLOW) {
            hlod_warn_tail_overflow(state, GaussianSplatSceneDirector::get_singleton()->get_instance_asset_generation_for_renderer(this));
        }
#ifdef TESTS_ENABLED
        ++state.hlod_test_stale_bundle_bind_refusals;
#endif
        if (state.hlod_objects_only) {
            release_hlod_resources();
            state.hlod_reason = "hlod_objects_only_identity_or_readiness_changed";
        } else if (state.hlod_prepared_snapshot.is_valid()) {
            release_hlod_resources();
            auto *lost_director = GaussianSplatSceneDirector::get_singleton();
            state.hlod_reason = (lost_director && !lost_director->has_hlod_world_submission(this, state.hlod_owner_key))
                    ? "hlod_world_submission_lost" : "hlod_prepared_identity_or_readiness_changed";
        }
        return false;
    }
    // There is no canonical bundle any more (PR-11a-1): the "non-relative" publication of every world is the idle bundle.
    if (!p_relative) { return idle_hlod_bundle(); }
    auto &bundle = state.hlod_relative;
    // Row content moved without the asset set (a transform, parameter or grading edit): re-upload the rows in place.
    // World wind/effector row edits can move the row generation without moving the asset. Refresh them here too.
    if (!refresh_hlod_instance_rows()) {
        release_hlod_resources();
        state.hlod_reason = "hlod_instance_rows_refresh_failed";
        return false;
    }
    if (!instance_asset_remap.valid || instance_asset_remap.generation != bundle.generation ||
            state.hlod_remap_asset_generation != state.hlod_instance_asset_generation) {
        // Every asset the bundle packs, at its dense id: the world at 0, the node assets of the instance region at 1..M.
        instance_asset_remap.asset_to_dense_id.clear();
        instance_asset_remap.asset_to_dense_id.insert(gs_hlod_bundle::WORLD_ASSET_ID, gs_hlod_bundle::WORLD_DENSE_ID);
        for (uint32_t a = 0; a < state.hlod_instance_region.assets.size(); ++a) {
            instance_asset_remap.asset_to_dense_id.insert(state.hlod_instance_region.assets[a].asset_id, a + 1u);
        }
        instance_asset_remap.generation = bundle.generation;
        instance_asset_remap.valid = true;
        state.hlod_remap_asset_generation = state.hlod_instance_asset_generation;
    }
    const SortBufferHandles handles = subsystem_state.sorting_pipeline->get_buffer_handles();
    bundle.buffers.sort_key_buffer = handles.keys_buffer;
    bundle.buffers.sort_value_buffer = handles.indices_buffer;
    bundle.buffers.region_override_buffer = get_region_override_buffer(); // Shared: a bundle built meanwhile may have replaced it.
    // #1630: the content generation is derived from what this publication binds, not counted per publication. A route frame
    // publishes the bundle up to four times (the route entry's idle bundle, the view's idle bundle, its cut, the frame's
    // restore), so a per-publication serial moved by 4 every frame on a static scene and every consumer keyed on it (the tile
    // stage's descriptor caches) treated the content as new each frame. The same list, rows, buffers and budget give the same
    // value; a change to any of them gives another. hlod_content_serial still counts the publications.
    const uint32_t draw_bound = gs_hlod_bundle::draw_splat_bound(bundle.buffers.max_visible_splats,
            state.hlod_objects_only, state.hlod_instance_region.row_splats);
    ++state.hlod_content_serial;
    {
        const auto &b = bundle.buffers;
        uint64_t generation = 0x510e527fade682d1ULL;
        auto mix = [&generation](uint64_t p_value) { generation = _mix_generation(generation, p_value); };
        auto mix_rid = [&mix](const RID &p_rid) { mix(p_rid.is_valid() ? p_rid.get_id() : 0ULL); };
        // The draw list as uploaded, the frame its offsets are in, and the bundle that holds it.
        mix(bundle.draw_list_signature);
        mix(b.hlod_draw_count);
        mix(b.hlod_origin_revision);
        mix(b.hlod_source_generation);
        mix(bundle.generation);
        mix(state.hlod_bundle_builds);
        mix(bundle.quantized ? 1u : 0u);
        // Every buffer the publication binds (a rebuild, a region refresh or a sorter rebuild replaces some of them).
        for (const RID *rid : { &b.hlod_draw_entry_buffer, &b.hlod_page_table_buffer, &b.hlod_page_owner_buffer, &b.instance_buffer,
                     &b.region_override_buffer, &b.instance_grading_buffer, &b.asset_meta_buffer, &b.asset_chunk_index_buffer,
                     &b.chunk_meta_buffer, &b.visible_chunk_buffer, &b.splat_ref_buffer, &b.sort_key_buffer, &b.sort_value_buffer,
                     &b.quantization_buffer, &b.atlas_gaussian_buffer, &b.counter_buffer, &b.chunk_dispatch_buffer,
                     &b.indirect_count_buffer, &b.instance_count_buffer }) {
            mix_rid(*rid);
        }
        mix(b.hlod_relative ? 1u : 0u);
        mix(b.quantization_required ? 1u : 0u);
        mix(b.world_submission_active ? 1u : 0u);
        mix(b.atlas_gaussian_count);
        mix(b.instance_count);
        mix(b.dispatch_chunk_count);
        mix(b.max_visible_chunks);
        mix(draw_bound);
        mix(b.max_chunk_splats);
        // The rows uploaded in place (refresh_hlod_instance_rows() above) and the asset set they name.
        mix(state.hlod_instance_generation);
        mix(state.hlod_instance_asset_generation);
        mix(state.hlod_instance_row_reuploads);
        mix(state.instance_grading_defaults_generation.load(std::memory_order_relaxed));
        // The budget, as the resident publisher's generation carries max_splats: a budget change is a new generation even
        // where it leaves the bundle's capacity unchanged.
        mix(uint64_t(get_performance_settings().max_splats));
        mix(get_hlod_view_splat_cap());
        // 63 bits: the value is read as a non-negative signed integer where it leaves the renderer (Variant, render stats, the
        // runtime proofs), and 0 reads as "incomplete" to every consumer.
        generation &= 0x7fffffffffffffffULL;
        bundle.buffers.hlod_content_generation = generation != 0 ? generation : 1u;
    }
    if (!GaussianSplatting::InstancePipelineContract::has_sort_buffers(bundle.buffers) ||
            !GaussianSplatting::InstancePipelineContract::has_raster_buffers(bundle.buffers)) {
        release_hlod_resources();
        state.hlod_reason = "hlod_published_content_contract_incomplete";
        return false;
    }
    instance_pipeline_buffers = bundle.buffers;
    instance_pipeline_buffers.max_visible_splats = draw_bound;
    instance_backend_policy = InstanceBackendPolicy::RESIDENT;
    instance_contract_source_generation = bundle.buffers.hlod_content_generation;
    instance_contract_shape = "hlod_relative";
    instance_pipeline_buffers_valid = true;
    hlod_world_drawn.store(state.hlod_prepared_snapshot.is_valid() && !state.hlod_objects_only, std::memory_order_release);
    state.hlod_active = true;
    state.instance_pipeline_content_generation = bundle.buffers.hlod_content_generation;
    return true;
}

static uint64_t hlod_route_limit_bytes(GaussianRenderFacadeState::ResourceState &p_state, RenderingDevice *p_rd);

// hlod_pool_reserve_view_pixels of a pool that got less than its share because the one before it still stood: any view that
// lacks pages lets it grow, as a view smaller than the one it was priced for does.
static constexpr uint64_t HLOD_POOL_PRICED_BESIDE = UINT64_MAX;
// PR-11a-3c4 (C-B3): how long a re-priced streamer's root is waited for within its frame (review P-M1: a time bound, not a poll
// count); a root that is not resident by then is counted (hlod_candidate_root_prime_failures) and streams in like any other.
static constexpr uint64_t HLOD_REPRICED_ROOT_MAX_USEC = 50000;

// Include external detail settings, never the transient atlas state or moving transforms.
static gs_hlod_route_policy::Fingerprint hlod_admission_fingerprint(const GaussianSplatRenderer *p_renderer, uint64_t p_asset_generation) {
    gs_hlod_route_policy::Fingerprint fingerprint;
    fingerprint.objects = p_asset_generation;
    ProjectSettings *ps = ProjectSettings::get_singleton();
    if (gs::settings::get_automatic_object_detail(ps) && p_renderer->get_lod_enabled()) {
        fingerprint.detail_cap = p_renderer->get_hlod_view_splat_cap();
        fingerprint.detail_quantized = g_quantization_config.per_chunk_quantization;
        fingerprint.detail_atlas_mb = gs::settings::get_uint(ps, "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u);
        fingerprint.detail_owned_mb = gs::settings::get_uint(ps, "rendering/gaussian_splatting/lod/hlod_whole_tree_vram_budget_mb", 0u);
    }
    return fingerprint;
}

// Whether a bundle packed with these settings is what the settings of now ask for.
static bool hlod_settings_current(const GaussianRenderFacadeState::ResourceState &p_state, uint64_t p_grading, uint64_t p_owner, bool p_quantized,
        uint32_t p_position_bits, uint32_t p_scale_bits, bool p_quantize_scales) {
    const auto &now = g_quantization_config;
    return p_grading == p_state.instance_grading_defaults_generation.load(std::memory_order_relaxed) && p_owner == p_state.hlod_owner_key &&
            p_quantized == now.per_chunk_quantization && (!p_quantized || (p_position_bits == MIN(now.position_bits, GS_QUANTIZED_BITS_MAX) &&
                    p_scale_bits == MIN(now.scale_bits, GS_QUANTIZED_BITS_MAX) && p_quantize_scales == now.quantize_scales));
}

// The assets of p_candidate the prepared bundle does not pack.
static LocalVector<uint64_t> hlod_added_assets(const gs_hlod_bundle::InstanceRegion &p_prepared, const gs_hlod_bundle::InstanceRegion &p_candidate) {
    LocalVector<uint64_t> added;
    for (const auto &asset : p_candidate.assets) {
        if (p_prepared.find(asset.asset_id) < 0) { added.push_back(asset.asset_id); }
    }
    return added;
}

// PR-11a-3c1 (ADR section 13.1): refuses, as whole assets, the assets of p_candidate that the prepared bundle does not pack
// (the ones this registration adds) with p_key, for the director asset generation of now. Their instances are reported by
// get_hlod_instance_refusal(). False when the candidate adds no asset (nothing can be refused; the caller rebuilds).
static bool hlod_refuse_new_objects(GaussianSplatRenderer *p_renderer, const GaussianSplatSceneDirector *p_director,
        const gs_hlod_bundle::InstanceRegion &p_candidate, const LocalVector<uint64_t> &p_row_asset_ids,
        const LocalVector<uint64_t> &p_row_keys, const char *p_key, bool p_waits = false) {
    auto &state = p_renderer->get_resource_state();
    const LocalVector<uint64_t> added = hlod_added_assets(state.hlod_instance_region, p_candidate);
    if (added.is_empty() || p_key == nullptr) { return false; }
    const bool active = p_renderer->hlod_admission_refusal_active(p_director);
    if (!p_waits) {
        p_renderer->hlod_yield_unused_assets(); // A later try finds the room.
        p_renderer->hlod_give_up_transparent_order();
    }
    const uint64_t raw = p_director->get_instance_asset_generation_for_renderer(p_renderer);
    // A refusal of the same generation's retry backs off (review M2); a new generation starts over and warns once.
    const bool retry = !active && !state.hlod_admission_refused_assets.is_empty() && state.hlod_admission_retry.fingerprint() == hlod_admission_fingerprint(p_renderer, raw);
    if (!active) { state.hlod_admission_refused_assets.clear(); }
    for (uint64_t id : added) {
        if (!state.hlod_admission_refused_assets.has(id)) { state.hlod_admission_refused_assets.push_back(id); }
    }
    // Tried again once the device has destroyed the frees of a rebuild (its frame delay: the route's live bytes count them
    // until then), at the earliest, and later after each refused retry.
    RenderingDevice *rd = p_renderer->get_device_state().rd;
    const uint32_t settle = (rd ? rd->get_frame_delay() : 0u) + 1u;
    state.hlod_admission_retry.refused(hlod_admission_fingerprint(p_renderer, raw), 0, state.hlod_route_clock.now(),
            gs_hlod_route_policy::Backoff{ settle, gs_hlod_route_policy::ADMISSION_MAX_WAIT });
    {
        MutexLock lock(state.hlod_instance_refusal_mutex);
        if (!active) { state.hlod_instance_admission_refused_keys.clear(); }
        for (uint32_t row = 0; row < p_row_asset_ids.size() && row < p_row_keys.size(); ++row) {
            if (row != gs_hlod_bundle::WORLD_ROW && added.has(p_row_asset_ids[row]) &&
                    !state.hlod_instance_admission_refused_keys.has(p_row_keys[row])) {
                state.hlod_instance_admission_refused_keys.push_back(p_row_keys[row]);
            }
        }
    }
    if (p_waits) { return true; } // #2048: for bytes that retire within these frames. Nothing is short.
    ++state.hlod_object_admission_refusals;
    state.hlod_last_object_admission_refusal = p_key;
    if (retry) { return true; }
    WARN_PRINT(vformat("[GaussianSplatRenderer] The HLOD route refused %d object asset(s) at registration (%s): old + new do not fit "
                       "the route's memory limit. The objects already drawn and the world keep drawing; the refused objects draw "
                       "nothing and are tried again with a backoff. See the render stats hlod_object_admission_refusals and "
                       "hlod_last_object_admission_refusal, and GaussianSplatRenderer.get_hlod_instance_refusal().",
            int64_t(added.size()), p_key));
    return true;
}

// #2048: the three buffers of a bundle that depend on its rows, for the rows of now. All others stay as they are.
static bool hlod_create_row_tables(GaussianSplatRenderer *p_renderer, RenderingDevice *p_rd, const gs_hlod_bundle::Rows &p_rows,
        const gs_hlod_bundle::InstanceRegion &p_region, uint32_t p_nodes, HlodBundle &r_next) {
    auto &state = p_renderer->get_resource_state();
    const uint32_t rows = p_rows.count();
    const uint64_t visible = gs_hlod_bundle::visible_chunk_capacity(p_nodes, true, p_region);
    const uint64_t bytes = visible * sizeof(DrawnNodeGPU) + uint64_t(rows) * (sizeof(InstanceDataGPU) + sizeof(InstanceGradingGPU));
    LocalVector<InstanceDataGPU> packed;
    uint64_t live = 0;
    if (gs_hlod_bundle::rows_refusal(p_rows, p_nodes, p_region) || !p_renderer->get_hlod_owned_byte_upper_bound(live)) { return false; }
    DeviceVramLedger &ledger = hlod_route_ledger(state, p_rd);
    ledger.observe_device_bytes(live);
    DeviceVramLedger::ScopedReservation reservation(ledger, DeviceVramLedger::VIEW);
    if (!reservation.acquire(bytes)) { return false; }
    gs_hlod_bundle::pack_instance_rows(p_rows, p_region, packed);
    auto &b = r_next.buffers;
    if (!p_renderer->prepare_region_override_rows(packed) || !gs_resize_or_fail(r_next.draw_entries, int64_t(visible), "HLOD kept draw list") ||
            !hlod_create_buffer(p_renderer, p_rd, r_next, b.instance_buffer, uint64_t(rows) * sizeof(InstanceDataGPU), packed.ptr()) ||
            !hlod_create_buffer(p_renderer, p_rd, r_next, b.instance_grading_buffer, uint64_t(rows) * sizeof(InstanceGradingGPU), p_rows.grading.ptr()) ||
            !hlod_create_buffer(p_renderer, p_rd, r_next, b.visible_chunk_buffer, visible * sizeof(DrawnNodeGPU))) { return false; }
    b.instance_count = rows;
    b.max_visible_chunks = uint32_t(visible);
    return true;
}

// r_next gets the old tables, to be released. The draw list names them, so it ends here.
static void hlod_exchange_row_tables(HlodBundle &r_bundle, HlodBundle &r_next) {
    auto &b = r_bundle.buffers;
    auto &n = r_next.buffers;
    const uint64_t old_bytes = uint64_t(b.max_visible_chunks) * sizeof(DrawnNodeGPU) + uint64_t(b.instance_count) * (sizeof(InstanceDataGPU) + sizeof(InstanceGradingGPU));
    for (auto table : { &GaussianRenderPipeline::InstancePipelineBuffers::instance_buffer, &GaussianRenderPipeline::InstancePipelineBuffers::instance_grading_buffer,
                 &GaussianRenderPipeline::InstancePipelineBuffers::visible_chunk_buffer }) {
        for (uint32_t i = 0; i < r_bundle.owned_count; ++i) {
            if (r_bundle.owned[i] != b.*table) { continue; }
            for (uint32_t k = 0; k < r_next.owned_count; ++k) {
                if (r_next.owned[k] == n.*table) { SWAP(r_bundle.owned[i], r_next.owned[k]); break; }
            }
            break;
        }
        SWAP(b.*table, n.*table);
    }
    r_bundle.bytes = r_bundle.bytes - old_bytes + r_next.bytes;
    r_next.bytes = old_bytes;
    r_bundle.draw_entries = r_next.draw_entries;
    r_bundle.draw_list_signature = 0;
    b.instance_count = n.instance_count;
    b.max_visible_chunks = n.max_visible_chunks;
    b.hlod_draw_count = 0;
}

void GaussianSplatRenderer::hlod_adopt_instance_rows(const gs_hlod_bundle::InstanceRegion &p_region, const gs_hlod_bundle::Rows &p_rows,
        const LocalVector<uint64_t> &p_keys, uint64_t p_row_generation, uint64_t p_asset_generation) {
    auto &state = get_resource_state();
    state.hlod_instance_region = p_region;
    if (!p_region.unused_records) { state.hlod_unused_assets_yield = state.hlod_unused_assets_yield_asked = false; }
    state.hlod_instance_row_data = p_rows;
    state.hlod_instance_row_keys = p_keys;
    state.hlod_instance_rows = p_rows.count();
    clear_max_splats_refusal_latch(); // The object set changed: a refused max_splats may fit now.
    state.hlod_instance_generation = p_row_generation;
    state.hlod_instance_asset_generation = p_asset_generation;
    state.hlod_instance_refresh_failed_asset_generation = 0;
    state.hlod_instance_draws.clear();
    state.hlod_active = false;
    instance_asset_remap.asset_to_dense_id.clear();
    instance_asset_remap.asset_to_dense_id.insert(gs_hlod_bundle::WORLD_ASSET_ID, gs_hlod_bundle::WORLD_DENSE_ID);
    for (uint32_t a = 0; a < p_region.assets.size(); ++a) {
        instance_asset_remap.asset_to_dense_id.insert(p_region.assets[a].asset_id, a + 1u);
    }
    instance_asset_remap.generation = state.hlod_relative.generation;
    instance_asset_remap.valid = true;
    state.hlod_remap_asset_generation = p_asset_generation;
}

// #2048: other rows over the same atlas, see hlod_region_reuse(). The first user of a frame does it, and that can be a shadow pass.
bool GaussianSplatRenderer::keep_hlod_instance_region() {
    auto &state = get_resource_state();
    RenderingDevice *rd = get_device_state().rd;
    auto *director = GaussianSplatSceneDirector::get_singleton();
    const uint64_t asset_generation = director ? hlod_admitted_asset_generation(director) : 0;
    if (!rd || !director || asset_generation == state.hlod_instance_asset_generation) { return false; }
    const uint64_t row_generation = hlod_row_generation(director);
    gs_hlod_bundle::Rows rows;
    LocalVector<uint64_t> keys;
    gs_hlod_bundle::InstanceRegion kept;
    if (hlod_region_reuse(this, director, rows, keys, kept) != HlodRegionReuse::HOLDS) { return false; }
    HlodBundle next;
    if (!hlod_create_row_tables(this, rd, rows, kept, HlodWorld::prepared(state).nodes(), next) || row_generation != hlod_row_generation(director) ||
            asset_generation != hlod_admitted_asset_generation(director)) {
        release_hlod_bundle(next);
        state.hlod_instance_refresh_failed_asset_generation = asset_generation;
        return false;
    }
    clear_instance_pipeline_buffers();
    hlod_exchange_row_tables(state.hlod_relative, next);
    release_hlod_bundle(next); // Now the old tables.
    hlod_adopt_instance_rows(kept, rows, keys, row_generation, asset_generation);
    const Ref<GaussianSplatHlodRuntimeData> input = state.hlod_prepared_snapshot;
    if (state.hlod_streaming && input.is_valid()) { hlod_note_root_pool(state, *input.ptr(), state.hlod_relative.quantized, state.hlod_relative_capacity, rows.count(), kept); }
    gs_shadow_caster::carry_record(state.hlod_shadow_caster_record, keys, rows.asset_ids);
    ++state.hlod_instance_region_keeps;
    return true;
}

static TileRenderer::RenderParams hlod_scratch_request(const PipelineFeatureSet &p_features, uint32_t p_capacity, uint32_t p_records,
        const gs_hlod_bundle::InstanceRegion &p_region);

bool GaussianSplatRenderer::refresh_hlod_instance_region() {
    auto &state = get_resource_state();
    RenderingDevice *rd = get_device_state().rd;
    auto *director = GaussianSplatSceneDirector::get_singleton();
    const Ref<GaussianSplatHlodRuntimeData> input = state.hlod_prepared_snapshot;
    const uint64_t asset_generation = director ? hlod_admitted_asset_generation(director) : 0;
    const auto refresh_failed = [&]() {
        // Record the attempted generation, not a concurrently edited replacement.
        if (asset_generation != 0) {
            state.hlod_instance_refresh_failed_asset_generation = asset_generation;
        }
        return false;
    };
    const bool standalone = state.hlod_objects_only;
    const bool whole = !state.hlod_streaming; // All records of the world lie in the atlas, and no tail is reserved.
    const HlodWorld world = HlodWorld::prepared(state);
    if (!rd || !director) { return refresh_failed(); }
    const uint64_t row_generation = hlod_row_generation(director);
    const uint64_t grading_generation = state.instance_grading_defaults_generation.load(std::memory_order_relaxed);
    gs_hlod_bundle::Rows rows;
    LocalVector<uint64_t> keys;
    if (keep_hlod_instance_region()) { return true; }
    if (standalone) {
        if (state.hlod_streaming || state.hlod_stream_atlas_records || input.is_valid()) { return refresh_failed(); }
    } else if (input.is_null() || (!whole && !state.hlod_instance_region.reserved_records)) {
        return refresh_failed();
    }
    LocalVector<InstanceAssetRegistration> registered;
    hlod_build_admitted_rows(director, rows.instances, rows.grading, rows.asset_ids, keys, standalone);
    hlod_collect_admitted_assets(director, registered);
    HlodInstancePayload payload;
    String reason;
    const bool quantized = state.hlod_relative.quantized;
    const uint64_t stride = quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
    // #2048: an atlas that the object before this one replaced still retires, and the next does not fit beside it: the new
    // objects wait these few frames, and the picture stays.
    const auto waits = [&](uint64_t p_bytes) {
        const uint64_t limit = hlod_route_limit_of(state, rd);
        const uint64_t retiring = state.hlod_route_ledger.retiring_bytes();
        uint64_t live = 0;
        if (true || !whole || !retiring || !get_hlod_owned_byte_upper_bound(live) || gs_hlod_budget::sat_add(live, p_bytes) <= limit ||
                gs_hlod_budget::sat_add(live - MIN(live, retiring), p_bytes) > limit) { return false; }
        gs_hlod_bundle::InstanceRegion wanted;
        for (uint64_t id : rows.asset_ids) {
            if (id == gs_hlod_bundle::WORLD_ASSET_ID) { continue; }
            wanted.assets.push_back(gs_hlod_bundle::InstanceAsset());
            wanted.assets[wanted.assets.size() - 1].asset_id = id;
        }
        return hlod_refuse_new_objects(this, director, wanted, rows.asset_ids, keys, gs_hlod_budget::INSTANCE_OVER_ROUTE_BUDGET, true);
    };
    // Nothing else changed: the atlas is as it should be. Otherwise the other changes are taken over now.
    const auto without_new = [&]() { return hlod_prepared_contract_change().action == gs_hlod_bundle::ContractChangeAction::ROWS_ONLY || refresh_hlod_instance_region(); };
    if (waits(state.hlod_relative.bytes)) { return without_new(); }
    const auto detail = object_detail_budget(this, standalone ? 0 : world.generation, quantized);
    const HlodHeldRegion held{ state.hlod_instance_region, state.hlod_relative,
        whole ? hlod_route_limit_of(state, rd) / gs_hlod_bundle::UNUSED_ASSETS_SHARE / stride : UINT64_MAX, whole };
    if (!hlod_pack_instance_assets(registered, rows, world.nodes(), quantized, detail, payload, reason, &held) &&
            ((whole && !standalone) || !hlod_pack_instance_assets(registered, rows, world.nodes(), quantized, detail, payload, reason))) { return refresh_failed(); }
    payload.region.reserved_records = state.hlod_instance_region.reserved_records;
    // Do not change the projection layout or the admitted draw size while
    // replacing a standalone atlas. Rebuild normally for a split or growth.
    if (standalone && !payload.takes_over) {
        if (payload.region.records != state.hlod_instance_region.records || payload.region.assets.size() != 1 ||
                payload.region.row_splats != state.hlod_instance_region.row_splats || rows.count() != state.hlod_instance_rows ||
                keys.size() != rows.count() || keys.size() != state.hlod_instance_row_keys.size()) { return refresh_failed(); }
        for (uint32_t i = 0; i < keys.size(); ++i) {
            if (keys[i] != state.hlod_instance_row_keys[i]) { return refresh_failed(); }
        }
    }
    if ((!whole && payload.region.records > payload.region.reserved_records) ||
            gs_hlod_bundle::rows_refusal(rows, world.nodes(), payload.region)) { return refresh_failed(); }
    // PR-11a-3c2 (M-c2-2 wiring): the reserve, which counts the tail as object splats, so objects the tail takes rebuild nothing.
    const uint64_t reserve_key = standalone ? HLOD_OBJECTS_ONLY_RESERVE_KEY : world.generation;
    const uint32_t capacity = hlod_splat_capacity(world.leaves(), reserve_key, payload.region, !standalone);
    auto &sorter = subsystem_state.sorting_pipeline;
    if (sorter.is_null()) { return refresh_failed(); }
    // PR-11a-3c1 (ADR section 13.1): the object admission, BEFORE the sorter grows or a table is allocated. The old bundle
    // stays where it is, so old + new is checked against the frame route's limit (L, or the test override; G from c3).
    {
        const uint64_t admission_start = OS::get_singleton()->get_ticks_usec();
        gs_hlod_budget::ObjectAdmissionInputs admission_in;
        admission_in.limit = hlod_route_limit_bytes(state, rd);
#ifdef TESTS_ENABLED
        state.hlod_test_priced_limit[GaussianRenderFacadeState::ResourceState::HLOD_PRICING_REGION_REFRESH] = admission_in.limit;
        const uint64_t admission_override = state.hlod_test_object_admission_limit_override.load(std::memory_order_acquire);
        if (admission_override != 0) { admission_in.limit = MIN(admission_in.limit, admission_override); }
#endif
        admission_in.owned_cap = standalone ? hlod_objects_only_cap_for(admission_in.limit) : hlod_owned_cap_for(!whole, admission_in.limit);
        admission_in.candidate_bundle_bytes = hlod_bundle_bytes(world, true, quantized, capacity, rows.count(), payload.region,
                state.hlod_stream_atlas_records);
        admission_in.retained_atlas_bytes = payload.moves.is_empty() ? uint64_t(state.hlod_relative.buffers.atlas_gaussian_count) * stride : 0u;
        const SortBufferHandles current_sort = sorter->get_buffer_handles();
        admission_in.sort_capacity = current_sort.valid ? current_sort.capacity : 0u;
        admission_in.needed_sort_capacity = capacity;
        uint64_t sort_bytes = 0;
        if (sorter->get_allocated_buffer_bytes(sort_bytes)) { admission_in.sort_bytes = sort_bytes; }
        uint64_t scratch_fixed = 0;
        TileRenderer::get_hlod_scratch_reservation(capacity, scratch_fixed, admission_in.scratch_bytes_per_record);
        admission_in.old_region_records = state.hlod_instance_region.records;
        admission_in.new_region_records = payload.region.records;
        uint64_t admission_live = 0;
        const bool measured = get_hlod_owned_byte_upper_bound(admission_live);
        admission_in.live_bytes = admission_live;
        gs_hlod_budget::ObjectAdmission admission = gs_hlod_budget::admit_registered_objects(admission_in);
        if (whole && admission.admitted) {
            // What the first view of more splats allocates has to fit as well, or that view would be refused.
            const uint32_t total = uint32_t(world.leaves() + world.parents() + payload.region.records);
            const uint32_t bound = gs_hlod_bundle::draw_splat_bound(capacity, standalone, payload.region.row_splats);
            const Ref<TileRenderer> &tile = tile_renderer_state.renderer;
            admission.new_bytes = gs_hlod_budget::sat_add(admission.new_bytes, tile.is_valid() ? tile->get_hlod_scratch_outstanding_bytes(hlod_scratch_request(pipeline_features_effective, bound, total, payload.region)) : 0u);
            const uint32_t override_mb = gs::settings::get_uint(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u);
            admission.admitted = gs_hlod_budget::sat_add(admission_live, admission.new_bytes) <= admission_in.limit && uint64_t(total) * stride <=
                    MIN(DeviceVramLedger::atlas_limit_for_device(rd->get_device_memory_budget(), override_mb), device_storage_buffer_binding_limit(state, rd));
#ifdef TESTS_ENABLED
            if (state.hlod_test_failure.load(std::memory_order_acquire) == 3) { admission.admitted = false; } // Seam 3, which the publication then refuses for too.
#endif
        }
        state.hlod_object_admission_usec_last = OS::get_singleton()->get_ticks_usec() - admission_start;
        state.hlod_object_admission_usec_max = MAX(state.hlod_object_admission_usec_max, state.hlod_object_admission_usec_last);
        if (!measured) { return refresh_failed(); }
        if (!admission.admitted) {
            if (waits(admission.new_bytes)) { return without_new(); }
            if (whole) { return refresh_failed(); } // No world pages to keep. Use the existing full rebuild policy.
            if (!hlod_refuse_new_objects(this, director, payload.region, rows.asset_ids, keys, gs_hlod_budget::object_admission_refusal_reason(admission))) {
                return refresh_failed(); // Nothing new to refuse (an asset replaced in place): the full rebuild decides.
            }
            if (gs_hlod_bundle::can_reuse_instance_region(state.hlod_instance_region, payload.region, state.hlod_admission_refused_assets)) {
                // The admitted set is the old bundle's: it stays current under the admitted generation and keeps drawing.
                state.hlod_instance_asset_generation = hlod_admitted_asset_generation(director);
                state.hlod_instance_refresh_failed_asset_generation = 0;
                return true;
            }
            return refresh_hlod_instance_region(); // Other assets changed too: refresh to the admitted set (it adds nothing new).
        }
        if (!hlod_admission_refusal_active(director)) {
            // Admitted with no refusal holding anything out: a refusal retried here has ended, and its backoff with it.
            state.hlod_admission_refused_assets.clear();
            state.hlod_admission_retry.admitted();
            MutexLock lock(state.hlod_instance_refusal_mutex);
            state.hlod_instance_admission_refused_keys.clear();
        }
    }
    // PR-11a-3c2 (c1 review m4): the memory check FIRST, the sort growth after it. This device superset includes the live
    // atlas, old tables and every deferred free; reserve the additional non-atlas bytes plus the sort growth (estimated
    // from the current sorter, GPUSortingPipeline::estimate_buffer_bytes) before anything grows. Inside the reserve K_res
    // the sort does not grow at all.
    auto sort = sorter->get_buffer_handles();
    const bool sort_grows = !sort.valid || sort.capacity < capacity;
    uint64_t sort_growth_bytes = 0;
    if (sort_grows) {
        uint64_t current_sort_bytes = 0, new_sort_bytes = 0;
        if (!sorter->get_allocated_buffer_bytes(current_sort_bytes)) { current_sort_bytes = 0; }
        if (!sorter->estimate_buffer_bytes(capacity, new_sort_bytes)) { return refresh_failed(); }
        // Review MED-1: built next to the old sort (freed only after the frames in flight): old + new, the whole new sort.
        (void)current_sort_bytes;
        sort_growth_bytes = new_sort_bytes;
    }
    auto &old = state.hlod_relative;
    const uint64_t atlas_bytes = payload.moves.is_empty() ? uint64_t(old.buffers.atlas_gaussian_count) * stride : 0u; // Taken over.
    const uint64_t full_bytes = hlod_bundle_bytes(world, true, quantized, capacity, rows.count(), payload.region, state.hlod_stream_atlas_records);
    DeviceVramLedger &ledger = hlod_route_ledger(state, rd);
    uint64_t live_bytes = 0;
    if (full_bytes < atlas_bytes || !get_hlod_owned_byte_upper_bound(live_bytes) ||
            full_bytes > (standalone ? hlod_objects_only_cap_for(ledger.limit()) : hlod_owned_cap_for(!whole, ledger.limit()))) { return refresh_failed(); }
    ledger.observe_device_bytes(live_bytes);
    DeviceVramLedger::ScopedReservation reservation(ledger, DeviceVramLedger::VIEW);
    if (!reservation.acquire(full_bytes - atlas_bytes + sort_growth_bytes)) { return refresh_failed(); }
    if (sort_grows) {
        // Review MED-2 (owner decision 10 for spawn growth too): the new sort is built next to the old one, which keeps
        // sorting until it stands; the contract is republished to it (#980). A failed build refuses the refresh.
        if (sort.valid) {
            if (!rebuild_gpu_sorter_beside(capacity, "hlod region refresh")) { return refresh_failed(); }
        } else {
            if (capacity > sorter->get_max_elements()) { sorter->rebuild_sorter(capacity); }
            sorter->ensure_buffers(capacity);
        }
        sort = sorter->get_buffer_handles();
    }
    if (!sort.valid || sort.capacity < capacity) { return refresh_failed(); }
    HlodBundle candidate;
    auto discard = [&]() { release_hlod_bundle(candidate); };
    if (!hlod_build_bundle(this, rd, world, true, quantized, capacity, state.hlod_position_bits, state.hlod_scale_bits,
                rows, payload, candidate, !whole, state.hlod_stream_atlas_records, &old)) { discard(); return refresh_failed(); }
    uint32_t atlas_owner = old.owned_count;
    for (uint32_t i = 0; i < old.owned_count; ++i) {
        if (old.owned[i] == old.buffers.atlas_gaussian_buffer) { atlas_owner = i; break; }
    }
    uint64_t after_bytes = 0;
    if (atlas_owner == old.owned_count || (payload.moves.is_empty() && candidate.owned_count >= 16) ||
            !get_hlod_owned_byte_upper_bound(after_bytes) || after_bytes > ledger.limit() ||
            input != state.hlod_snapshot || (!standalone && (!input->is_current() || input->source_data != get_scene_state().gaussian_data)) ||
            rd != get_device_state().rd || sorter->get_sort_resource_device() != rd ||
            row_generation != hlod_row_generation(director) ||
            asset_generation != hlod_admitted_asset_generation(director) ||
            grading_generation != state.instance_grading_defaults_generation.load(std::memory_order_relaxed) ||
            hlod_prepared_contract_change().action != gs_hlod_bundle::ContractChangeAction::INSTANCE_REGION_ONLY) {
        discard(); return refresh_failed();
    }
    return gs_hlod_bundle::publish_instance_tail([&]() {
        const uint64_t count = uint64_t(payload.raw.size() + payload.quantized.size());
        const uint64_t records = whole ? uint64_t(world.leaves()) + world.parents() : state.hlod_stream_atlas_records;
        // Objects that moved count as changed too.
        const uint64_t changed = payload.moves.is_empty() ? count : payload.region.records;
        if (changed) { hlod_invalidate_content_range(this, uint32_t(records + (payload.moves.is_empty() ? payload.first_new : 0u)), uint32_t(changed)); }
        if (count == 0) { return true; }
        const void *tail = quantized ? static_cast<const void *>(payload.quantized.ptr()) : static_cast<const void *>(payload.raw.ptr());
        return rd->buffer_update(candidate.buffers.atlas_gaussian_buffer, uint32_t((records + payload.first_new) * stride), uint32_t(count * stride), tail) == OK;
    }, [&]() {
        // Transfer sole atlas ownership before retiring old tables. No world service,
        // request, page run, transition lease or view history is replaced.
        if (payload.moves.is_empty()) {
            candidate.owned[candidate.owned_count++] = old.buffers.atlas_gaussian_buffer;
            candidate.bytes += atlas_bytes;
            old.owned[atlas_owner] = old.owned[--old.owned_count];
            old.bytes -= atlas_bytes;
        }
        clear_instance_pipeline_buffers();
        release_hlod_bundle(old);
        old = std::move(candidate);
        state.hlod_relative_capacity = capacity;
        hlod_adopt_instance_rows(payload.region, rows, keys, row_generation, asset_generation);
        if (payload.takes_over) {
            // The splats the last view drew are still there: this frame's shadows are not lost.
            gs_shadow_caster::carry_record(state.hlod_shadow_caster_record, keys, rows.asset_ids);
            state.hlod_shadow_caster_record.max_chunk_splats = old.buffers.max_chunk_splats;
            ++state.hlod_instance_region_extensions;
        } else {
            state.hlod_shadow_caster_record = gs_shadow_caster::FrameRecord();
            state.hlod_shadow_record_world_drawn = false;
        }
        if (!whole) { hlod_note_root_pool(state, *input.ptr(), quantized, capacity, rows.count(), payload.region); }
        hlod_latch_splat_reserve(capacity, reserve_key); // PR-11a-3c2: a need that outgrew the reserve raises it.
        // The caller publishes buffers/content serial only after this complete commit.
    }, discard, [&]() {
        release_hlod_resources(); // Includes #1476 cancellation-before-join, then store shutdown.
        state.hlod_reason = "hlod_instance_tail_upload_failed";
    });
}

// HLOD rows pack per-row sphere-effector masks (slot indices into the sorted effector payload), so a row is
// current only for BOTH the instance-store generation and the sphere-effector generation. Adding, removing,
// reordering or rescoping effectors must refresh the rows, as the resident publisher's instance generation does.
uint64_t GaussianSplatRenderer::hlod_row_generation(const GaussianSplatSceneDirector *p_director) const {
    return _mix_generation(p_director->get_instance_generation_for_renderer(this),
            p_director->get_sphere_effector_generation_for_renderer(this));
}

// PR-11a-3c1: the director asset ids held out of the route's admitted set. Refused assets (review M2: only until their
// retry is due, hlod_admission_retry) and the assets a pending candidate adds (review B1: while it is prepared next to
// the kept bundle). Both only at the director asset generation they were held out at; any other generation admits them.
static bool hlod_pending_holds_out(const GaussianRenderFacadeState::ResourceState &p_state, uint64_t p_raw) {
    const auto &pending = p_state.hlod_pending_candidate;
    return pending.active && !pending.assets.is_empty() && pending.raw_asset_generation == p_raw;
}

bool GaussianSplatRenderer::hlod_admission_refusal_active(const GaussianSplatSceneDirector *p_director) const {
    const auto &state = get_resource_state();
    return p_director && !state.hlod_admission_refused_assets.is_empty() &&
            state.hlod_admission_retry.fingerprint() == hlod_admission_fingerprint(this, p_director->get_instance_asset_generation_for_renderer(this)) &&
            state.hlod_admission_retry.waiting();
}

static bool hlod_asset_held_out(const GaussianRenderFacadeState::ResourceState &p_state, bool p_refused, bool p_pending, uint64_t p_id) {
    return (p_refused && p_state.hlod_admission_refused_assets.has(p_id)) || (p_pending && p_state.hlod_pending_candidate.assets.has(p_id));
}

uint64_t GaussianSplatRenderer::hlod_admitted_asset_generation(const GaussianSplatSceneDirector *p_director) const {
    if (!p_director) { return 0; }
    const uint64_t raw = p_director->get_instance_asset_generation_for_renderer(this);
    const auto &state = get_resource_state();
    if (state.hlod_pending_candidate.waits()) { return state.hlod_instance_asset_generation; }
    const bool refused = hlod_admission_refusal_active(p_director);
    const bool pending = hlod_pending_holds_out(state, raw);
    if (!refused && !pending) { return raw; }
    // A distinct generation for the admitted set: the contract that packed it is current, the director's full set is not.
    uint64_t generation = _mix_generation(raw, 0x9d2c5680a1e3f4b7ULL);
    if (refused) {
        for (uint64_t id : state.hlod_admission_refused_assets) { generation = _mix_generation(generation, id); }
    }
    if (pending) {
        generation = _mix_generation(generation, 0x51af7c3e2b9d4e61ULL);
        for (uint64_t id : state.hlod_pending_candidate.assets) { generation = _mix_generation(generation, id); }
    }
    return generation != 0 ? generation : 1u;
}

void GaussianSplatRenderer::hlod_build_admitted_rows(const GaussianSplatSceneDirector *p_director, LocalVector<InstanceDataGPU> &r_rows,
        LocalVector<InstanceGradingGPU> &r_grading, LocalVector<uint64_t> &r_asset_ids, LocalVector<uint64_t> &r_keys,
        bool p_empty_world_row) const {
    p_director->build_hlod_instance_rows_for_renderer(this, r_rows, r_grading, r_asset_ids, r_keys, p_empty_world_row);
    const auto &state = get_resource_state();
    const bool refused = hlod_admission_refusal_active(p_director);
    const bool pending = hlod_pending_holds_out(state, p_director->get_instance_asset_generation_for_renderer(this));
    if (!refused && !pending) { return; }
    // Row 0 is the world; a node row whose asset is held out is left out, the order of the others is kept. Review m3: every
    // instance of a refused asset (also one added or first seen after the refusal) reports the refusal's key.
    const bool keyed = r_keys.size() == r_rows.size();
    uint32_t kept = 0;
    for (uint32_t row = 0; row < r_rows.size(); ++row) {
        if (row != gs_hlod_bundle::WORLD_ROW && row < r_asset_ids.size() && hlod_asset_held_out(state, refused, pending, r_asset_ids[row])) {
            if (keyed && refused && state.hlod_admission_refused_assets.has(r_asset_ids[row])) {
                MutexLock lock(state.hlod_instance_refusal_mutex);
                if (!state.hlod_instance_admission_refused_keys.has(r_keys[row])) { state.hlod_instance_admission_refused_keys.push_back(r_keys[row]); }
            }
            continue;
        }
        if (kept != row) {
            r_rows[kept] = r_rows[row];
            if (row < r_grading.size()) { r_grading[kept] = r_grading[row]; }
            if (row < r_asset_ids.size()) { r_asset_ids[kept] = r_asset_ids[row]; }
            if (keyed) { r_keys[kept] = r_keys[row]; }
        }
        ++kept;
    }
    r_rows.resize(kept);
    r_grading.resize(MIN(kept, r_grading.size()));
    r_asset_ids.resize(MIN(kept, r_asset_ids.size()));
    if (keyed) { r_keys.resize(kept); }
}

uint32_t GaussianSplatRenderer::hlod_unprepared_objects_in_view(const Transform3D &p_world_to_camera, const Projection &p_cull_projection) {
    auto &state = get_resource_state();
    const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) { return 0; }
    uint64_t key = _mix_generation(hlod_row_generation(director), hlod_admitted_asset_generation(director));
    key = _mix_generation(key, state.hlod_instance_generation);
    key = _mix_generation(key, state.hlod_instance_asset_generation);
    key = _mix_generation(key, state.hlod_bundle_builds);
    key = _mix_generation(key, state.hlod_instance_row_keys.size());
    if (key == 0) { key = 1; }
    if (key != state.hlod_unprepared_key) {
        director->collect_unprepared_instances_for_renderer(this, state.hlod_instance_row_keys, state.hlod_unprepared_spheres);
        state.hlod_unprepared_key = key;
    }
    if (state.hlod_unprepared_spheres.is_empty()) { return 0; }
    const Transform3D view_to_world = p_world_to_camera.affine_inverse();
    uint32_t visible = 0;
    for (const Plane &sphere : state.hlod_unprepared_spheres) {
        bool inside = true;
        for (uint32_t i = 0; i < 6 && inside; ++i) {
            inside = view_to_world.xform(p_cull_projection.get_projection_plane(Projection::Planes(i))).distance_to(sphere.normal) <= sphere.d;
        }
        visible += inside ? 1u : 0u;
    }
    return visible;
}

void GaussianSplatRenderer::settle_hlod_view_sources(RenderPassKind p_pass_kind) {
    auto &state = get_resource_state();
    if (p_pass_kind == RenderPassKind::MAIN_VIEW && state.hlod_view_counters.main_view_sequence == state.hlod_main_view_sequence) {
        state.hlod_view_counters.settle();
    }
}

void GaussianSplatRenderer::hlod_collect_admitted_assets(const GaussianSplatSceneDirector *p_director,
        LocalVector<InstanceAssetRegistration> &r_assets) const {
    p_director->collect_registered_assets_for_renderer(this, r_assets);
    const auto &state = get_resource_state();
    const bool refused = hlod_admission_refusal_active(p_director);
    const bool pending = hlod_pending_holds_out(state, p_director->get_instance_asset_generation_for_renderer(this));
    if (!refused && !pending) { return; }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < r_assets.size(); ++i) {
        if (hlod_asset_held_out(state, refused, pending, r_assets[i].asset_id)) { continue; }
        if (kept != i) { r_assets[kept] = r_assets[i]; }
        ++kept;
    }
    r_assets.resize(kept);
}

static bool hlod_prepare_instance_rows(GaussianSplatRenderer *p_renderer, const HlodBundle &p_bundle,
        const gs_hlod_bundle::InstanceRegion &p_region, const gs_hlod_bundle::Rows &p_rows, LocalVector<InstanceDataGPU> &r_packed) {
    gs_hlod_bundle::pack_instance_rows(p_rows, p_region, r_packed);
    return p_renderer->prepare_region_override_rows(r_packed) && p_bundle.buffers.instance_count == p_rows.count();
}

// Whether the rows name the instances and assets the prepared bundle was built for, row by row.
static bool hlod_rows_match(const GaussianRenderFacadeState::ResourceState &p_state, const gs_hlod_bundle::Rows &p_rows, const LocalVector<uint64_t> &p_keys) {
    if (p_keys.size() != p_rows.count() || p_rows.asset_ids.size() != p_keys.size() || p_keys.size() != p_state.hlod_instance_row_keys.size() ||
            p_rows.asset_ids.size() != p_state.hlod_instance_row_data.asset_ids.size()) { return false; }
    for (uint32_t row = 0; row < p_keys.size(); ++row) {
        if (p_keys[row] != p_state.hlod_instance_row_keys[row] || p_rows.asset_ids[row] != p_state.hlod_instance_row_data.asset_ids[row]) { return false; }
    }
    return true;
}

bool GaussianSplatRenderer::refresh_hlod_instance_rows(gs_shadow_caster::Refusal *r_shadow_refusal) {
    auto &state = get_resource_state();
#ifdef TESTS_ENABLED
    if (hlod_shadow_rows_latched() && !(GSSplatIdentityTestControl::rows_after_shadow.load() && !r_shadow_refusal)) { return true; }
#else
    if (hlod_shadow_rows_latched()) { return true; } // Colour and idle restores reuse the pre-shadow snapshot.
#endif
    auto refuse = [&](gs_shadow_caster::Refusal p_reason) {
        if (r_shadow_refusal) { *r_shadow_refusal = p_reason; }
        return false;
    };
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    RenderingDevice *rd = get_device_state().rd;
    if (!director || !rd) { return refuse(gs_shadow_caster::Refusal::ROWS_NOT_CURRENT); }
    const uint64_t asset_generation = hlod_admitted_asset_generation(director);
    if (asset_generation != state.hlod_instance_asset_generation) { return refuse(gs_shadow_caster::Refusal::BUNDLE_CHANGED); }
    const uint64_t row_generation = hlod_row_generation(director);
    if (row_generation == state.hlod_instance_generation) { return true; }
    gs_hlod_bundle::Rows rows;
    LocalVector<uint64_t> keys;
    hlod_build_admitted_rows(director, rows.instances, rows.grading, rows.asset_ids, keys, state.hlod_objects_only);
    // A same-size visibility swap can change the meaning of a row index. Never write those rows under an old list.
    const bool current = hlod_rows_match(state, rows, keys);
    if (!current) {
        if (!state.hlod_pending_candidate.waits()) { return refuse(gs_shadow_caster::Refusal::ROWS_MISMATCH); }
        rows = state.hlod_instance_row_data; // Objects that came or went do so in the frame that can take them.
        keys = state.hlod_instance_row_keys;
    }
    if (r_shadow_refusal) {
        const auto refusal = gs_shadow_caster::current_rows_refusal(state.hlod_shadow_caster_record, rows, keys);
        if (refusal != gs_shadow_caster::Refusal::NONE) { return refuse(refusal); }
    }
    // A moving node lands here (PR1b): same asset set, same row count, rows naming the same assets (rows_refusal checks the
    // row tallies against the packed region), so only the rows are re-uploaded; its draw offsets are formed per view.
    if (gs_hlod_bundle::prepared_rows_action(state.hlod_instance_asset_generation, asset_generation, state.hlod_instance_generation,
                row_generation, state.hlod_instance_rows, rows.count()) != gs_hlod_bundle::PreparedRows::REUPLOAD ||
            !state.has_hlod_prepared_bundle() ||
            gs_hlod_bundle::rows_refusal(rows, uint64_t(HlodWorld::prepared(state).nodes()), state.hlod_instance_region) != nullptr) {
        return refuse(gs_shadow_caster::Refusal::ROWS_MISMATCH);
    }
    const auto &b = state.hlod_relative.buffers;
    LocalVector<InstanceDataGPU> packed;
    if (!hlod_prepare_instance_rows(this, state.hlod_relative, state.hlod_instance_region, rows, packed) ||
            rd->buffer_update(b.instance_buffer, 0, rows.count() * sizeof(InstanceDataGPU), packed.ptr()) != OK ||
            rd->buffer_update(b.instance_grading_buffer, 0, rows.count() * sizeof(InstanceGradingGPU), rows.grading.ptr()) != OK) {
        return refuse(gs_shadow_caster::Refusal::ROWS_NOT_CURRENT);
    }
    // The generation read BEFORE the rows were built: a bump in between is re-uploaded next time, never skipped.
    if (current) { state.hlod_instance_generation = row_generation; }
    state.hlod_instance_row_data = rows;
    state.hlod_instance_row_keys = keys;
    ++state.hlod_instance_row_reuploads;
    return true;
}

uint32_t GaussianSplatRenderer::get_hlod_view_splat_cap() const {
    const int max_splats = MAX(1, get_performance_settings().max_splats);
    const auto &state = get_resource_state();
    if (state.hlod_view_splat_cap > 0 && max_splats == state.hlod_view_splat_cap_clamped) {
        return uint32_t(MAX(max_splats, state.hlod_view_splat_cap));
    }
    return uint32_t(max_splats);
}

String GaussianSplatRenderer::get_hlod_instance_refusal(uint64_t p_instance_key) {
    auto &state = get_resource_state();
    MutexLock lock(state.hlod_instance_refusal_mutex);
    // PR-11a-3c1: an object refused at registration draws in no view until a retry admits it.
    if (state.hlod_instance_admission_refused_keys.has(p_instance_key)) { return String(gs_hlod_budget::INSTANCE_OVER_ROUTE_BUDGET); }
    for (uint64_t key : state.hlod_instance_refused_keys) {
        if (key == p_instance_key) { return String(gs_hlod_bundle::INSTANCE_REFUSAL_REASON); }
    }
    return String();
}

gs_hlod_bundle::UndrawnObject GaussianSplatRenderer::get_hlod_undrawn_object(uint64_t p_instance_key) const {
    const auto &state = get_resource_state();
    MutexLock lock(state.hlod_instance_refusal_mutex);
    return state.hlod_undrawn_objects.find(p_instance_key);
}

uint64_t GaussianSplatRenderer::get_hlod_undrawn_serial() const {
    return get_resource_state().hlod_undrawn_serial.load(std::memory_order_acquire);
}

// Needs hlod_instance_refusal_mutex. Render thread.
static void hlod_set_undrawn_objects(GaussianRenderFacadeState::ResourceState &p_state, const gs_hlod_bundle::UndrawnObjects &p_undrawn) {
    if (p_state.hlod_undrawn_objects.same_as(p_undrawn)) { return; }
    static std::atomic<uint64_t> last_serial{ 0 };
    p_state.hlod_undrawn_objects = p_undrawn;
    p_state.hlod_undrawn_serial.store(++last_serial, std::memory_order_release);
}

// Reasons of a view that waits for its own content (a loading cut, a staged edit's replacement): counted like every
// refusal, but routine for a few frames, so they do not warn.
static bool hlod_refusal_is_transient(const String &p_reason) {
    return p_reason == "hlod_stream_loading" || p_reason == "hlod_edit_replacement_loading" || p_reason.begins_with("hlod_test_");
}

// Asks for a packing without the unused assets. p_only_beside: not when the old bundle would have to go first.
void GaussianSplatRenderer::hlod_yield_unused_assets(bool p_only_beside) {
    auto &state = get_resource_state();
    RenderingDevice *rd = get_device_state().rd;
    const gs_hlod_bundle::InstanceRegion &region = state.hlod_instance_region;
    // Bytes that retire are waited for first. A reserved tail frees nothing.
    if (!rd || !region.unused_records || region.reserved_records || state.hlod_frame_over_budget_held || state.hlod_route_ledger.retiring_bytes()) { return; }
    const uint64_t limit = hlod_route_limit_of(state, rd);
    const uint64_t packed = state.hlod_relative.bytes - region.unused_records * (state.hlod_relative.quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian));
    if (p_only_beside && !ResidentAtlasBudget::hlod_candidate_fits(packed, state.hlod_route_ledger.total(), limit, hlod_owned_cap_for(false, limit))) { return; }
    state.hlod_unused_assets_yield_asked = true;
}

void GaussianSplatRenderer::note_hlod_view_refusal(const String &p_reason, bool p_warn) {
    auto &state = get_resource_state();
    if (state.hlod_transparent_order.live_bytes > 0 && p_reason.contains("memory_limit")) { hlod_give_up_transparent_order(); }
    if (p_reason.contains("memory_limit")) { hlod_yield_unused_assets(); }
    state.hlod_last_refusal_reason = p_reason;
    ++state.hlod_refused_views;
    if (uint64_t *count = state.hlod_refused_views_by_reason.getptr(p_reason)) {
        ++*count;
    } else {
        state.hlod_refused_views_by_reason.insert(p_reason, 1u);
    }
    // One warning per world and reason (the set is cleared when another snapshot is installed): a budget or ledger refusal
    // of a whole-tree world used to draw the canonical whole tree (path (c)); since PR-11a-1 it draws no world splat.
    if (!p_warn || hlod_refusal_is_transient(p_reason) || state.hlod_refusal_warned_reasons.has(p_reason)) { return; }
    state.hlod_refusal_warned_reasons.insert(p_reason);
    WARN_PRINT(vformat("[GaussianSplatRenderer] The HLOD route refused a view (%s): the view draws no world splats, only the "
                       "objects it already admitted. Render stats hlod_last_refusal_reason, hlod_refused_views and "
                       "hlod_refused_views_by_reason count these views. Warned once per world and reason.", p_reason));
}

const char *GaussianSplatRenderer::hlod_streaming_unsupported_reason(const InstanceDataGPU *p_instance) const {
    // Conditions under which the HLOD cut can never become active; a streamed bundle would then draw nothing for
    // ever, so these setups keep the whole-tree / legacy resident route (reason keys as in prepare_hlod_frame).
    // LOD off is not one of them (one-route PR-7, OD-3): it is a leaves cut on the relative path (renderer/hlod_lod_off_cut.h).
    // Painterly is no route refusal (PR-11b, OD-4a): the screen-space pass is gone and the renderer refuses the setting
    // renderer-wide with painterly_pending_per_splat_stylisation (renderer/painterly_refusal.h); the world keeps this route.
    // One-route PR-8 (CLN-RT03-1): the world's row places the world (rigid, positive uniform scale). Only a row the
    // camera-relative frame cannot represent is refused; the world node refuses such a transform first, at submission
    // (hlod_world_transform_unsupported), so this is the publisher's own check of what it was handed.
    if (p_instance && !gs_hlod_world_placement::row_supported(*p_instance)) { return "unsupported_instance_transform_domain"; }
    return nullptr;
}

// The route's device-ledger limit exactly as prepare_hlod_frame() derives it (including the test-only override).
// What `p_views` ViewSet views of the HLOD route charge against the route's headroom (snapshot budget physical_bytes):
// each holds one world instance's history (ViewSet::slot_bytes) and its draw records for node_budget = the world's nodes
// (ViewSet::view_cost; the route's ResidencyBudget prices nothing per splat, record or node). UINT64_MAX when unprovable.
static uint64_t hlod_view_reservation_bytes(uint32_t p_world_nodes, uint32_t p_views, bool p_displaced,
        uint32_t p_claim_pages) {
    using gs_hlod_runtime::ViewSet;
    gs_hlod_runtime::Caps caps;
    caps.splat_budget = 1;
    caps.node_budget = MAX<uint32_t>(p_world_nodes, 1u);
    // The final page count is not known at pool pricing. Bound sparse
    // ownership by the hierarchy, tightened to live pages once installed.
    const uint64_t slot = ViewSet::slot_bytes(caps.node_budget, p_displaced);
    if (!slot) { return UINT64_MAX; }
    const uint64_t history = gs_hlod_budget::sat_add(slot, ViewSet::page_claim_bytes(MIN(p_world_nodes, p_claim_pages)));
    uint64_t one = 0;
    if (history == 0 || !ViewSet::view_cost(gs_hlod_runtime::ResidencyBudget(), caps, history, caps.node_budget, one)) { return UINT64_MAX; }
    return one != 0 && p_views > UINT64_MAX / one ? UINT64_MAX : one * p_views;
}

// The HLOD route's limit G (hlod_route_ledger: the setting, L and the test override), for the frame and every publication.
static uint64_t hlod_route_limit_bytes(GaussianRenderFacadeState::ResourceState &p_state, RenderingDevice *p_rd) {
    return hlod_route_ledger(p_state, p_rd).limit();
}

// PR-11a-3c3 (plan section 2.3, owner decision 12 as revised 2026-12-11): the view bytes the frame class F reserves: one tile
// grid (textures and its count/range/prefix/workgroup buffers) and the compositor scratch, at the size the route renders. The
// tile renderer keeps ONE grid that every view resizes; its provisioned size is the view the route draws. Before any view was
// drawn (no grid), the main window's size stands in for it, or the project's window size when no window is reported
// (headless). The screen's size is not read: a screen larger than the view reserves nothing. A view that grows after the
// admission is the resize-growth path's (try_publish_hlod_resident_contract: the pool is re-priced smaller inside G). The
// bytes per pixel are min(estimate, measured) once the live grid and scratch were measured (a grid of at least a quarter of
// the priced size), else HLOD_VIEW_BYTES_PER_PIXEL_ESTIMATE, the safe upper bound.
static constexpr uint64_t HLOD_VIEW_BYTES_PER_PIXEL_ESTIMATE = gs_hlod_budget::VIEW_BYTES_PER_PIXEL_ESTIMATE;
static uint64_t hlod_view_bytes_for_size(const Ref<TileRenderer> &p_tile, const OutputCompositor *p_compositor, RenderingDevice *p_rd,
        const Vector2i &p_size, uint64_t &r_pixels);
static uint64_t hlod_admission_view_bytes(const Ref<TileRenderer> &p_tile, const OutputCompositor *p_compositor, RenderingDevice *p_rd,
        const Vector2i &p_view, uint64_t &r_pixels) {
    Vector2i size = p_view.x > 0 && p_view.y > 0 ? p_view : p_tile.is_valid() ? p_tile->get_provisioned_viewport() : Vector2i();
    if (size.x <= 0 || size.y <= 0) {
        size = Vector2i();
        if (DisplayServer *ds = DisplayServer::get_singleton()) {
            const Size2i window = ds->window_get_size(DisplayServer::MAIN_WINDOW_ID);
            size = Vector2i(window.width, window.height);
        }
    }
    if (size.x <= 0 || size.y <= 0) {
        ProjectSettings *ps = ProjectSettings::get_singleton();
        size = Vector2i(gs::settings::get_int(ps, "display/window/size/viewport_width", 1152),
                gs::settings::get_int(ps, "display/window/size/viewport_height", 648));
    }
    size = Vector2i(gs_hlod_budget::quantize_view_extent(size.x), gs_hlod_budget::quantize_view_extent(size.y));
    return hlod_view_bytes_for_size(p_tile, p_compositor, p_rd, size, r_pixels);
}

static uint64_t hlod_grid_buffer_bytes(const Vector2i &p_size, uint64_t p_tile_size) {
    const uint64_t tiles = ((uint64_t(p_size.x) + p_tile_size - 1u) / p_tile_size) * ((uint64_t(p_size.y) + p_tile_size - 1u) / p_tile_size);
    // Counts A/B, ranges (2 words), the prefix, two workgroup arrays and the list of large splats
    // (TileGlobalSortResources::route_live_bytes).
    return gs_hlod_budget::sat_add(gs_hlod_budget::sat_mul(tiles, sizeof(uint32_t) * 4u),
            2u * sizeof(uint32_t) * (tiles / TileRenderer::BINNING_GROUP_SIZE + 1u) + 64u + TileRenderer::large_splat_bytes(tiles));
}

// The tile size a grid of `p_size` gets, never larger: the price of the large splats' list steps with the number of tiles. A fixed
// grid keeps its tile size unless the view is smaller (TileAdaptiveController::compute_tile_size). An adaptive or rounded layout
// may change, so price its densest grid. No tile renderer: the size the route asks for.
static uint64_t hlod_tile_size_for(const Ref<TileRenderer> &p_tile, const Vector2i &p_size) {
    const auto settings = p_tile.is_valid() ? p_tile->get_adaptive_settings() : TileRenderer::AdaptiveSettings();
    const int held = p_tile.is_valid() && p_tile->get_tile_size() > 0 ? p_tile->get_tile_size() : TileRenderer::DEFAULT_TILE_SIZE;
    const int wanted = settings.enable_adaptive_tile_size || settings.clamp_to_power_of_two ? 1 : MIN(held, MIN(p_size.x, p_size.y));
    return uint64_t(CLAMP(wanted, CLAMP(settings.min_tile_size, 1, TileRenderer::DEFAULT_TILE_SIZE), TileRenderer::DEFAULT_TILE_SIZE));
}

// The view bytes of one view of `p_size` (F's per-view term): min(48, measured) B/px for the grid textures and the compositor
// scratch, and the grid buffers. Review H1 (PR #1677 round 1): also what a grid resize to that size allocates anew.
static uint64_t hlod_view_bytes_for_size(const Ref<TileRenderer> &p_tile, const OutputCompositor *p_compositor, RenderingDevice *p_rd,
        const Vector2i &p_size, uint64_t &r_pixels) {
    const Vector2i size(MAX(p_size.x, 1), MAX(p_size.y, 1));
    const uint64_t pixels = uint64_t(size.x) * uint64_t(size.y);
    r_pixels = pixels;
    uint64_t per_pixel = HLOD_VIEW_BYTES_PER_PIXEL_ESTIMATE;
    if (p_tile.is_valid()) {
        const Vector2i grid = p_tile->get_provisioned_viewport();
        uint64_t textures = 0, scratch = 0;
        // Measured only from a grid of at least a quarter of the priced size: the grid's fixed parts divided by a small
        // grid's pixels would overstate the bytes per pixel (and change F with each resize). Review M1: and only with the
        // compositor scratch measured too (gs_hlod_budget::view_bytes_per_pixel).
        // Review L1: the measurement reconciles the tile renderer's and the compositor's ledgers, which the render thread owns;
        // an admission off it (a world installed on the main thread) prices the safe estimate instead.
        RenderingServer *rs = RenderingServer::get_singleton();
        if (grid.x > 0 && grid.y > 0 && (!rs || rs->is_on_render_thread())) {
            const bool textures_measured = p_tile->get_hlod_texture_byte_upper_bound(textures);
            const bool scratch_measured = p_compositor && p_rd && p_compositor->get_hlod_scratch_byte_upper_bound(p_rd, scratch);
            per_pixel = gs_hlod_budget::view_bytes_per_pixel(textures_measured, textures, scratch_measured, scratch,
                    uint64_t(grid.x) * uint64_t(grid.y), pixels);
        }
    }
    return gs_hlod_budget::sat_add(gs_hlod_budget::sat_mul(pixels, per_pixel), hlod_grid_buffer_bytes(size, hlod_tile_size_for(p_tile, size)));
}

// Only the matching compositor entry saves a new allocation. A second format at
// the same extent remains charged in full by the route ledger.
static uint64_t hlod_held_scratch(const OutputCompositor *p_compositor, RenderingDevice *p_rd,
        const gs_hlod_budget::ViewTextureLayout &p_layout) {
    return p_compositor ? p_compositor->get_hlod_scratch_bytes_for_extent(p_rd, p_layout.extent,
                                  p_layout.destination, p_layout.resolve, p_layout.discardable) : 0u;
}

static void hlod_note_view_cost(GaussianRenderFacadeState::ResourceState &p_state, const Ref<TileRenderer> &p_tile,
        const OutputCompositor *p_compositor, RenderingDevice *p_rd) {
    const auto &layout = p_state.hlod_requested_layout;
    if (!p_rd || !layout.valid() || layout.device != p_rd->get_device_instance_id() || layout.output != p_tile->get_hlod_grid_format()) { return; }
    p_state.hlod_view_texture_costs.record(layout, p_tile->get_hlod_grid_texture_bytes(p_rd, layout.extent),
            hlod_held_scratch(p_compositor, p_rd, layout));
}

// What a grid of exactly this size and layout and its scratch were measured to cost, with room for a new alignment. 0: never measured.
static uint64_t hlod_measured_view_bytes(const GaussianRenderFacadeState::ResourceState &p_state, const Vector2i &p_size) {
    const uint64_t textures = p_state.hlod_requested_layout.extent == p_size ? p_state.hlod_view_texture_costs.outstanding(p_state.hlod_requested_layout, false) : 0u;
    return textures ? gs_hlod_budget::sat_add(gs_hlod_budget::sat_add(gs_hlod_budget::sat_add(textures, p_state.hlod_output_copy_bytes), 2u * gs_hlod_budget::TEXTURE_ALIGNMENT_SLACK_BYTES),
            hlod_grid_buffer_bytes(p_size, hlod_tile_size_for(Ref<TileRenderer>(), p_size))) : 0u;
}

// A view composited after the scene writes to its output image and reads a copy of it (OutputCompositor). That copy is allocated with the
// first picture, after the first pool. 0: the splats go into the internal image, whose copy the view's measurement has, or the copy is
// there already: the ledger counts it, and a pool that follows a lowered budget would leave its room free a second time (#2012).
static uint64_t hlod_output_copy_bytes(const RenderSceneBuffersRD &p_buffers, const OutputCompositor *p_compositor, RenderingDevice *p_rd, RD::DataFormat p_internal) {
    RendererRD::TextureStorage *storage = RendererRD::TextureStorage::get_singleton();
    if (!storage || p_buffers.get_view_count() != 1 || p_buffers.get_internal_size() != p_buffers.get_target_size() ||
            p_buffers.get_scaling_3d_mode() != RS::VIEWPORT_SCALING_3D_MODE_OFF || !p_buffers.get_render_target().is_valid()) { return 0u; }
    const RID output = storage->render_target_get_rd_texture(p_buffers.get_render_target());
    if (!output.is_valid() || !p_rd->texture_is_valid(output)) { return 0u; }
    const RD::TextureFormat format = p_rd->texture_get_format(output);
    if (format.format == p_internal || (p_compositor && p_compositor->get_hlod_scratch_bytes_for_extent(p_rd, Size2i(format.width, format.height),
                                                format.format, format.is_resolve_buffer, format.is_discardable) != 0u)) { return 0u; }
    return gs_hlod_budget::sat_add(gs_hlod_budget::sat_mul(uint64_t(format.width) * format.height,
            RD::get_image_format_pixel_size(format.format)), gs_hlod_budget::TEXTURE_ALIGNMENT_SLACK_BYTES);
}

// #1716, #1760: what a view still has to allocate, while the old grid remains
// charged. A complete measurement at this exact extent and layout includes the
// device's texture alignment. Keep the alignment allowance in both paths.
static uint64_t hlod_view_need(const GaussianRenderFacadeState::ResourceState &p_state, const Ref<TileRenderer> &p_tile,
        const OutputCompositor *p_compositor, RenderingDevice *p_rd, const Vector2i &p_size, bool p_previous = false) {
    using namespace gs_hlod_budget;
    if (p_tile.is_null() || p_size.x <= 0 || p_size.y <= 0 ||
            (p_tile->get_provisioned_viewport() == p_size && p_tile->get_allocated_overlap_capacity() != 0)) { return 0; }
    const auto &layout = p_previous ? p_state.hlod_previous_single_view_layout : p_state.hlod_requested_layout;
    const bool current = p_rd && layout.valid() && layout.extent == p_size && p_tile->get_active_device() == p_rd &&
            layout.device == p_rd->get_device_instance_id() && layout.output == p_tile->get_hlod_grid_format();
    const uint64_t held = current ? hlod_held_scratch(p_compositor, p_rd, layout) : 0u;
    // With no matching world admission the first pool is also the final price:
    // it has no provisional root and cannot depend on whether this cache was warm.
    const bool admitted = current && hlod_matching_admission(p_state, hlod_route_limit_of(p_state, p_rd));
    const uint64_t measured = admitted ? p_state.hlod_view_texture_costs.outstanding(layout, held > 0) : 0u;
    const uint64_t pixels = uint64_t(p_size.x) * uint64_t(p_size.y);
    const uint64_t estimate = sat_mul(pixels, HLOD_VIEW_BYTES_PER_PIXEL_ESTIMATE);
    const uint64_t textures = measured ? measured : estimate - MIN(estimate, held);
    return sat_add(sat_add(textures, hlod_grid_buffer_bytes(p_size, hlod_tile_size_for(p_tile, p_size))), TEXTURE_ALIGNMENT_SLACK_BYTES);
}

// Whether the smallest pool fits beside a grid of `p_drawn` pixels once the held, larger one is gone: that one is not kept at the price of
// the world. By calculation, before anything is released.
bool GaussianSplatRenderer::hlod_root_fits_without_grid(const Vector2i &p_drawn) const {
    const auto &state = get_resource_state();
    const Ref<TileRenderer> &tile = tile_renderer_state.renderer;
    RenderingDevice *rd = get_device_state().rd;
    const Vector2i grid = tile.is_valid() ? tile->get_provisioned_viewport() : Vector2i();
    if (!rd || grid == Vector2i() || grid == p_drawn || p_drawn.x <= 0 || p_drawn.y <= 0) { return false; }
    const OutputCompositor *compositor = subsystem_state.output_compositor.ptr();
    auto layout = state.hlod_requested_layout;
    layout.extent = grid;
    const uint64_t released = gs_hlod_budget::sat_add(gs_hlod_budget::sat_add(tile->get_hlod_grid_texture_bytes(rd, grid),
            hlod_grid_buffer_bytes(grid, MAX(1, tile->get_tile_size()))), hlod_held_scratch(compositor, rd, layout));
    return hlod_root_fits_beside(hlod_view_need(state, tile, compositor, rd, p_drawn), released);
}

// #1727: the size of the record storage the last main view needs under the budget classes of now, if it holds more. Else 0.
uint32_t GaussianSplatRenderer::hlod_record_storage_wanted() const {
    const auto &state = get_resource_state();
    const Ref<TileRenderer> &tile = tile_renderer_state.renderer;
    if (tile.is_null() || state.hlod_record_shrink.target == 0) { return 0u; }
    const uint32_t cap = tile->clamp_hlod_overlap_records(uint32_t(MIN<uint64_t>(UINT32_MAX,
            gs_hlod_budget::overlap_cap_records(state.hlod_budget_classes.g, state.hlod_budget_classes.inputs.overlap_sort))));
    const uint32_t target = MIN(state.hlod_record_shrink.target, cap);
    return tile->get_allocated_overlap_capacity() > target ? target : 0u;
}

// Whether a storage of `p_records` fits beside the present one. If not, nothing waits for an exchange that cannot come.
bool GaussianSplatRenderer::hlod_record_exchange_fits(uint32_t p_records) const {
    const auto &state = get_resource_state();
    RenderingDevice *rd = get_device_state().rd;
    const Ref<TileRenderer> &tile = tile_renderer_state.renderer;
    if (!rd || tile.is_null() || p_records == 0) { return false; }
    return gs_hlod_budget::sat_add(state.hlod_route_ledger.live_bytes(), tile->get_hlod_overlap_storage_bytes(p_records)) <= hlod_route_limit_of(state, rd);
}

// The storage is smaller now: what was measured or asked for with the larger one no longer counts.
void GaussianSplatRenderer::finish_hlod_record_shrink(uint32_t p_world_records) {
    auto &state = get_resource_state();
    const Ref<TileRenderer> &tile = tile_renderer_state.renderer;
    auto &shrink = state.hlod_record_shrink;
    ++shrink.count;
    shrink.spare_since = {};
    shrink.exchanged = gs_hlod_route_clock::WallTime(OS::get_singleton()->get_ticks_usec());
    shrink.left_records = tile->get_allocated_overlap_capacity();
    state.hlod_overlap_world_need.storage_records = tile->get_allocated_overlap_capacity();
    state.hlod_overlap_world_need.world_records = MIN(p_world_records, tile->get_allocated_overlap_capacity());
    state.hlod_world_overlap_demand_records = state.hlod_world_overlap_wish_records = 0;
    state.hlod_overlap_demand_peak_records = 0;
    state.hlod_overlap_readmit_snapshot = 0;
    state.hlod_overlap_readmit_peak_records = 0;
    state.hlod_overlap_readmit_refused = false;
    // The pool is priced with the record share of the admission, which had followed the larger storage.
    const gs_hlod_budget::WorldDecision decision = admit_hlod_world(state.hlod_snapshot, get_max_splats(), state.hlod_budget_g_setting_mb);
    if (decision.kind == state.hlod_world_admission && decision.classes.g == state.hlod_budget_classes.g) {
        state.hlod_budget_classes = decision.classes;
        state.hlod_budget_pool_stride_bytes = decision.pool_stride_bytes;
        state.hlod_budget_pool_scratch_bytes_per_record = decision.pool_scratch_bytes_per_record;
    }
    // A view that lacks pages gets them from the room: the pool is priced again once the old storage has retired.
    const auto &cut = state.hlod_cut_telemetry;
    if (state.hlod_streaming && cut.valid && cut.page_report.page_refused_groups != 0 && !state.hlod_repriced_refine_frame.is_set() &&
            state.hlod_pool_reserve_g == state.hlod_budget_classes.g && state.hlod_pool_reserve_bytes != UINT64_MAX) {
        if (state.hlod_repriced_reserve_g != state.hlod_pool_reserve_g) {
            state.hlod_repriced_reserve_g = state.hlod_pool_reserve_g;
            state.hlod_repriced_reserve_bytes = state.hlod_pool_reserve_bytes;
        }
        state.hlod_repriced_refine_frame = gs_hlod_route_clock::DeviceFrame(get_device_state().rd->get_captured_timestamps_frame());
        state.hlod_repriced_refine_wait = 0;
    }
}

// From here on the view of this frame has a grid of its own size: whatever is priced, now or in the next frame, must not name the larger one.
void GaussianSplatRenderer::hlod_leave_view_grid() {
    auto &state = get_resource_state();
    state.hlod_view_extent.allocated = state.hlod_requested_layout.extent = state.hlod_largest_view_size = state.hlod_largest_view_size_before =
            state.hlod_view_extent.drawn;
}

// Whether the route streams this world under `p_g`, its pool released or not.
static bool hlod_route_streams(const GaussianRenderFacadeState::ResourceState &p_state, uint64_t p_g) {
    return p_state.hlod_snapshot.is_valid() && (p_state.hlod_streaming || p_state.hlod_snapshot->is_paged() ||
            p_state.hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM || p_state.hlod_repriced_reserve_g == p_g);
}

gs_hlod_budget::WorldDecision GaussianSplatRenderer::admit_hlod_world(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, int p_max_splats,
        int64_t p_setting_mb, const Vector2i &p_view, uint64_t p_transparent_order_bytes) {
    using namespace gs_hlod_budget;
    auto &state = get_resource_state();
    if (p_transparent_order_bytes == UINT64_MAX) {
        const uint64_t reserve = state.hlod_transparent_order.reserve_bytes;
        const WorldDecision with = admit_hlod_world(p_snapshot, p_max_splats, p_setting_mb, p_view, reserve);
        if (reserve == 0 || with.kind != WorldAdmission::REFUSED) { return with; }
        WorldDecision without = admit_hlod_world(p_snapshot, p_max_splats, p_setting_mb, p_view, 0u);
        without.drops_transparent_order = without.kind == WorldAdmission::WHOLE || without.kind == WorldAdmission::STREAM;
        return without.drops_transparent_order ? without : with;
    }
    WorldDecision out;
    const uint64_t start = OS::get_singleton()->get_ticks_usec();
    ProjectSettings *ps = ProjectSettings::get_singleton();
    // Read at every admission (c3: a change applies from the next install; c4 re-admits at once). Review K-M1: the admission
    // is pure; the setting, G and the ledger limit change only with apply_hlod_world_admission().
    const int64_t setting_mb = p_setting_mb >= 0 ? p_setting_mb : (ps ? int64_t(gs::settings::get_int(ps, ROUTE_VRAM_BUDGET_SETTING, 0)) : 0);
    if (p_snapshot.is_null()) { return out; }
    RenderingDevice *rd = get_device_state().rd;
    const Ref<TileRenderer> &tile = tile_renderer_state.renderer;
    if (!rd) {
        // C-M16: no RenderingDevice (editor without RD, headless, dummy). The route publishes nothing without one; the snapshot
        // is installed and the admission follows with the first RD frame. Not a load failure.
        out.refusal = WorldRefusal::NO_DEVICE;
        return out;
    }
    // Review K-M2: no tile renderer yet (a fresh renderer's first load) prices the view from the project viewport size.
    const Ref<TileRenderer> no_tile;
    const Ref<TileRenderer> &priced_tile = tile.is_valid() ? tile : no_tile;
    ClassInputs in;
    {
        GaussianRenderFacadeState::ResourceState probe_state;
        probe_state.hlod_budget_g_setting_mb = setting_mb;
#ifdef TESTS_ENABLED
        probe_state.hlod_test_route_limit_override.store(state.hlod_test_route_limit_override.load(std::memory_order_acquire), std::memory_order_release);
#endif
        in.g = hlod_route_limit_of(probe_state, rd);
    }
    const uint64_t device_limit = DeviceVramLedger::gs_limit_for_device(rd->get_device_memory_budget(), GaussianSplatHlodRuntimeData::UNKNOWN_HEAP_GS_BYTE_LIMIT);
    out.g_setting_mb = setting_mb;
    out.g_source = route_budget(setting_mb, device_limit).source;
    const bool quantized = g_quantization_config.per_chunk_quantization;
    const uint64_t stride = quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
    const gs_hlod_bundle::InstanceRegion &region = state.hlod_instance_region;
    const GaussianSplatHlodRuntimeData &data = *p_snapshot.ptr();
    const uint64_t world_records = uint64_t(data.leaf_count) + data.parent_count;
    // O: the objects registered now (the prepared bundle's region and rows).
    price_packed_objects(in, region.drawn_records(), stride, state.hlod_instance_rows, sizeof(InstanceDataGPU));
    // K: the splat reserve K_res this world is installed with (review K-m3): the need from the contract's cap, world and
    // objects (gs_hlod_bundle::reserve_need, as hlod_splat_capacity sizes it), grown by a quarter and padded
    // (gs_hlod_bundle::splat_reserve). The sort, the scratch, the bundle's capacity and the overlap seed are all sized from it.
    const uint64_t view_cap = get_hlod_view_splat_cap();
    const uint64_t world_min = hlod_world_min_for(get_lod_enabled(), uint64_t(p_snapshot->get_instance_id()));
    const uint32_t k = MAX<uint32_t>(gs_hlod_bundle::splat_reserve(gs_hlod_bundle::reserve_need(data.leaf_count, MAX(p_max_splats, 1), view_cap,
                                                 region, true, world_min), view_cap), 1u);
    uint64_t scratch_fixed = 0, scratch_per_record = 0;
    TileRenderer::get_hlod_scratch_reservation(k, scratch_fixed, scratch_per_record);
    in.scratch_bytes_per_record = scratch_per_record;
    in.fixed_scratch_bytes = scratch_fixed;
    if (subsystem_state.sorting_pipeline.is_valid()) {
        subsystem_state.sorting_pipeline->estimate_buffer_bytes(k, in.sort_bytes);
    } else {
        in.sort_bytes = GPUSortingPipeline::first_sort_bytes(rd, k);
    }
    // R_F (review P-m6, plan section 2.3): max(the seed at K_res, the demand the frames of this world measured), clamped to
    // the configured cap and, in budget_classes(), to a quarter of G. Pure: the measured demand is read, record_demand is not.
    const uint64_t overlap_seed = gs_hlod_bundle::world_overlap_seed_records(data.leaf_count, int(MIN<uint32_t>(k, INT32_MAX)));
    const bool peak_measured = state.hlod_overlap_demand_peak_snapshot == uint64_t(p_snapshot->get_instance_id());
    const uint64_t peak = peak_measured ? state.hlod_overlap_demand_peak_records : 0u;
    const auto overlap_records_for = [&](uint64_t p_need) {
        const uint32_t records = uint32_t(MIN<uint64_t>(MAX(overlap_seed, p_need), UINT32_MAX));
        return priced_tile.is_valid() ? priced_tile->clamp_hlod_overlap_records(records) : records;
    };
    // The measured peak with the +10 % the re-admission skips (review P-L2, readmit_hlod_world_for_overlap_demand): a demand
    // within it is not re-admitted, so R_F must hold it, or it is bounded at the bare peak for good with neither a
    // re-admission nor a refusal (GS-COMBINED-1 variant B on PR #1677: the world cut held at the record cap). Where the +10 %
    // does not fit G but the bare peak does, the world is priced at the bare peak below (bounded, counted), never refused.
    const uint32_t bare_overlap_records = overlap_records_for(peak);
    in.overlap_records = overlap_records_for(gs_hlod_budget::sat_add(peak, peak / 10u));
    // Review P-M2 (PR #1677 round 1): the caster's upper bound for this world's bundle (its rows and its relative draw list),
    // not its current bytes: at a load the caster usually holds nothing yet (it allocates with the first splat-shadow
    // light), so F priced 0 for buffers the route allocates later.
    in.shadow_caster_bytes = MAX(splat_shadow_caster ? splat_shadow_caster->get_owned_buffer_bytes() : 0u,
            GsSplatShadowCaster::owned_buffer_bytes_upper_bound(MAX<uint64_t>(state.hlod_instance_rows, 1u),
                    gs_hlod_bundle::visible_chunk_capacity(uint64_t(data.nodes.size()), true, region)));
    in.transparent_order_bytes = p_transparent_order_bytes;
    const uint32_t views = MAX<uint32_t>(frame_context_manager.get_hlod_view_set().view_count(), 1u);
    const uint64_t histories = hlod_view_reservation_bytes(uint32_t(MIN<int64_t>(data.nodes.size(), UINT32_MAX)), views, false, 0u);
    in.cpu_view_bytes = histories == UINT64_MAX ? UINT64_MAX : hlod_mandatory_cpu_reservation_bytes(histories, 0u);
    in.view_bytes = hlod_admission_view_bytes(priced_tile, subsystem_state.output_compositor.ptr(), rd, p_view, in.view_pixels);
    in.splat_reserve = k;
    // Lane G (audit A1-2): R_F is priced at what its sort allocates, at the configuration that sorts it (64-bit keys before
    // a tile renderer exists: the wider, never the cheaper, key), at the workgroup size the device selects (Codex review of
    // #1686: a reduced size allocates larger histograms than the configured preference).
    in.overlap_sort.radix_bits = g_gpu_sorting_config.radix_bits;
    in.overlap_sort.workgroup_size = priced_tile.is_valid() ? priced_tile->get_hlod_overlap_sort_workgroup_size()
                                                            : TileRenderer::hlod_overlap_sort_workgroup_size_on(rd);
    in.overlap_sort.key_bits = priced_tile.is_valid() ? priced_tile->get_hlod_overlap_sort_key_bits() : 64u;
    const Classes classes = budget_classes(in);
    out.pool_stride_bytes = stride;
    out.pool_scratch_bytes_per_record = scratch_per_record;
    // W: the whole tree (without the objects' region, which is O), and the minimal streamer: its fixed tables and the root run.
    WorldInputs world;
    const gs_hlod_bundle::InstanceRegion no_region;
    const uint64_t whole_bundle = hlod_bundle_bytes(data, true, quantized, k, 1u, no_region);
    world.whole_world_bytes = sat_add(whole_bundle, sat_mul(world_records, scratch_per_record));
    const uint32_t override_mb = gs::settings::get_uint(ps, "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u);
    const uint64_t atlas_limit = MIN(DeviceVramLedger::atlas_limit_for_device(rd->get_device_memory_budget(), override_mb),
            device_storage_buffer_binding_limit(state, rd));
    world.whole_possible = !data.is_paged() && sat_mul(world_records, stride) <= atlas_limit &&
            whole_bundle <= hlod_owned_cap_for(false, in.g);
    const uint32_t page_splats = HlodNodeStreamer::Config().page_splats;
    const uint64_t root_records = hlod_coarsest_pages(state, data) * page_splats;
    world.stream_min_world_bytes = sat_add(hlod_bundle_bytes(data, true, quantized, k, 1u, no_region, uint32_t(MIN<uint64_t>(root_records, UINT32_MAX))),
            sat_mul(root_records, scratch_per_record));
    const bool same_world = state.hlod_snapshot == p_snapshot;
    const WorldAdmission installed = same_world ? state.hlod_world_admission : WorldAdmission::UNKNOWN;
    const uint32_t claim_pages = MAX(stream_claim_bound(in.g, stride, page_splats), state.hlod_stream_atlas_records / page_splats);
    const uint64_t claim_bytes = sat_mul(gs_hlod_runtime::ViewSet::page_claim_bytes(uint32_t(MIN<uint64_t>(data.nodes.size(), claim_pages))), views);
    out = admit_with_page_claims(classes, world, installed, claim_bytes);
    if (out.kind == WorldAdmission::REFUSED && bare_overlap_records < in.overlap_records) {
        // Review S2 (PR #1677, final round; game renderer first): the +10 % window is a headroom, not a requirement. A world
        // whose bare measured peak fits G draws, with R_F at that peak (bounded at it, as before P-L2's window), and is counted
        // (hlod_overlap_window_fallbacks); refused only when even the bare peak does not fit.
        in.overlap_records = bare_overlap_records;
        const WorldDecision bare = admit_with_page_claims(budget_classes(in), world, installed, claim_bytes);
        if (bare.kind != WorldAdmission::REFUSED) {
            out = bare;
            ++state.hlod_overlap_window_fallbacks;
        }
    }
    // Give a streamed world the overlap capacity already priced by its page
    // budget. The world, object and mandatory frame shares still have to fit.
    if (out.kind == WorldAdmission::STREAM) {
        const uint32_t seed = overlap_records_for(0u);
        if (hlod_pregrow_overlap(seed)) {
            const uint32_t growth = overlap_records_for(gs_hlod_bundle::world_demand_overlap_growth(seed + 1u));
            if (growth > out.classes.overlap_records) {
                ClassInputs trial = out.classes.inputs;
                trial.overlap_records = growth;
                const WorldDecision grown = admit_world(budget_classes(trial), world, installed);
                if (grown.kind == WorldAdmission::STREAM && grown.classes.overlap_records >= growth) { out = grown; }
            }
            // Treat the first growth as a world estimate.
            // Never substitute a partial step at the cap.
            const uint32_t target = overlap_records_for(gs_hlod_bundle::world_overlap_target(growth));
            // Before the first render thread request neither a project
            // window nor the last provisioned grid can price the next
            // atlas. Reconcile against the request before allocation.
            RenderingServer *rs = RenderingServer::get_singleton();
            const Vector2i view = rs && rs->is_on_render_thread() ? state.hlod_view_extent.allocated : Vector2i();
            if (view.x > 0 && view.y > 0 && target > growth) {
                ClassInputs trial = out.classes.inputs;
                trial.view_bytes = hlod_view_bytes_for_size(Ref<TileRenderer>(), nullptr, nullptr, view, trial.view_pixels);
                trial.overlap_records = target;
                const WorldDecision grown = admit_world(budget_classes(trial), world, installed);
                if (grown.kind == WorldAdmission::STREAM && grown.classes.overlap_records >= target &&
                        hlod_pool_keeps_reserve(state, data, grown.classes, stride, hlod_max_pages_per_node(data))) {
                    // Preserve a larger peak (including objects) under
                    // the very same view price. Never silently trim it.
                    trial.overlap_records = MAX<uint64_t>(target, out.classes.overlap_records);
                    const WorldDecision priced = admit_world(budget_classes(trial), world, installed);
                    if (priced.kind == WorldAdmission::STREAM && priced.classes.overlap_records >= trial.overlap_records) {
                        out = priced;
                        out.classes.streamed_world_target = target;
                    }
                }
            }
            // A budget of the project that does not hold every page beside the records of this view (#1939): both are priced with what
            // the view was measured to cost (#1927), and the storage gets its share before the first pool takes the rest, in one piece.
            // Beside a pool that took everything it could not grow any more. Not measured yet: as before.
            if (view.x > 0 && view.y > 0 && data.is_paged() && route_budget(setting_mb, device_limit).source == BudgetSource::SETTING) {
                ClassInputs shared = out.classes.inputs;
                shared.view_bytes = hlod_view_bytes_for_size(Ref<TileRenderer>(), nullptr, nullptr, view, shared.view_pixels);
                shared.view_measured = false;
                shared.overlap_records = overlap_records_for(gs_hlod_bundle::view_overlap_limit(target, shared.view_pixels,
                        uint32_t(MIN<uint64_t>(overlap_cap_records(in.g, in.overlap_sort), UINT32_MAX))));
                uint64_t world_pages = 0;
                for (int n = 0; n < data.nodes.size(); ++n) { world_pages += (uint64_t(data.nodes[n].topology.payload_count) + page_splats - 1u) / page_splats; }
                world_pages = MIN(world_pages, atlas_limit / (stride * page_splats));
                const auto share = [&]() {
                    return shared_overlap_records(shared, stride, page_splats, (uint64_t(hlod_max_pages_per_node(data)) + 1u) * sizeof(uint32_t),
                            hlod_coarsest_pages(state, data), world_pages, gs::settings::get_uint(ps, "rendering/gaussian_splatting/hlod/object_tail_reservation_percent", 10u),
                            world.stream_min_world_bytes - MIN(world.stream_min_world_bytes, sat_mul(root_records, stride + scratch_per_record)));
                };
                const uint64_t measured = hlod_measured_view_bytes(state, view);
                if (measured != 0 && measured < shared.view_bytes && share() != UINT64_MAX) {
                    shared.view_bytes = measured;
                    shared.view_measured = true;
                    const uint64_t records = MIN<uint64_t>(share(), shared.overlap_records);
                    shared.overlap_records = MAX(records, out.classes.overlap_records); // Never less than without it.
                    const WorldDecision priced = admit_world(budget_classes(shared), world, installed);
                    if (priced.kind == WorldAdmission::STREAM && priced.classes.overlap_records >= shared.overlap_records) {
                        out = priced;
                        out.classes.streamed_world_target = uint32_t(MIN<uint64_t>(shared.overlap_records, UINT32_MAX));
                    }
                }
            }
        }
    }
    out.pool_stride_bytes = stride;
    out.pool_scratch_bytes_per_record = scratch_per_record;
    out.g_setting_mb = setting_mb;
    out.g_source = route_budget(setting_mb, device_limit).source;
    state.hlod_world_admission_usec = OS::get_singleton()->get_ticks_usec() - start;
    state.hlod_world_admission_usec_max = MAX(state.hlod_world_admission_usec_max, state.hlod_world_admission_usec);
    return out;
}

// Lane G (audit Codex-6): what an admission prices besides G and the snapshot: the objects registered now (the prepared
// bundle's asset generation and region, O) and max_splats (the splat reserve K).
static uint64_t hlod_admission_pricing_key(GaussianSplatRenderer *p_renderer) {
    const auto &state = p_renderer->get_resource_state();
    uint64_t key = _mix_generation(state.hlod_instance_asset_generation, state.hlod_instance_region.drawn_records());
    key = _mix_generation(key, uint64_t(state.hlod_instance_rows));
    return _mix_generation(key, uint64_t(uint32_t(p_renderer->get_max_splats())));
}

void GaussianSplatRenderer::apply_hlod_world_admission(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot,
        const gs_hlod_budget::WorldDecision &p_decision) {
    using namespace gs_hlod_budget;
    auto &state = get_resource_state();
    state.hlod_reduction = {};
    state.hlod_world_admission = p_snapshot.is_valid() ? p_decision.kind : WorldAdmission::UNKNOWN;
    state.hlod_transparent_order.stop_waiting();
    if (p_decision.drops_transparent_order) { hlod_give_up_transparent_order(); }
    state.hlod_repriced_reserve_g = 0; // A re-priced reserve belongs to the world it was measured for.
    state.hlod_repriced_refine_frame = gs_hlod_route_clock::DeviceFrame();
    state.hlod_repriced_refine_open = false;
    state.hlod_budget_classes = p_decision.classes;
    state.hlod_budget_pool_stride_bytes = p_decision.pool_stride_bytes;
    state.hlod_budget_pool_scratch_bytes_per_record = p_decision.pool_scratch_bytes_per_record;
    if (p_decision.g_setting_mb >= 0) {
        // Review K-M1: the G a decision was priced under is taken over only with the decision.
        state.hlod_budget_g_setting_mb = p_decision.g_setting_mb;
        state.hlod_budget_g_source = p_decision.g_source;
        state.hlod_budget_g_refused_setting_mb = -1;
        if (RenderingDevice *rd = get_device_state().rd) { hlod_route_ledger(state, rd); }
    }
    const char *reason = world_refusal_reason(p_decision.refusal);
    state.hlod_world_admission_reason = reason ? String(reason) : String();
    const uint64_t previously_refused = state.hlod_world_admission_refused_snapshot;
    state.hlod_world_admission_refused_snapshot = 0;
    publish_hlod_world_admission_reason();
    if (p_snapshot.is_null()) { return; }
    ++state.hlod_world_admissions;
    state.hlod_route_ledger.reset_peak(); // Review (plan section 4): the peak is per installed world.
    if (p_decision.kind == WorldAdmission::REFUSED) {
        state.hlod_world_admission_refused_snapshot = uint64_t(p_snapshot->get_instance_id());
        state.hlod_world_admission_refused_pricing = hlod_admission_pricing_key(this);
        state.hlod_world_admission_last_refusal = state.hlod_world_admission_reason;
        if (previously_refused == state.hlod_world_admission_refused_snapshot) { return; } // Counted and warned once per world.
        ++state.hlod_world_admission_refusals;
        // K5: loud at load. The objects draw (objects-only bundle); the world does not until the snapshot, G, max_splats, the
        // object set or the size of its view changes (readmit_hlod_world_for_budget_change, Lane G). GaussianSplatWorld3D shows the reason as a configuration warning.
        WARN_PRINT(vformat("[GaussianSplatRenderer] The HLOD world does not fit the route budget (%s; G %d MiB, objects %d MiB, frame %d MiB). "
                           "Bake it as a paged world, raise rendering/gaussian_splatting/hlod/route_vram_budget_mb, or raise max_splats.",
                state.hlod_world_admission_reason, int64_t(p_decision.classes.g >> 20), int64_t(p_decision.classes.o >> 20),
                int64_t(p_decision.classes.f >> 20)));
    }
}

// A view of this frame or the one before it filled the grid: a second, smaller view of the same frame does not take it away.
static bool hlod_grid_filled_lately(const GaussianRenderFacadeState::ResourceState &p_state) {
    return p_state.hlod_grid_filled_frame.is_set() && p_state.hlod_requested_view_server_frame.is_set() &&
            p_state.hlod_requested_view_server_frame.since(p_state.hlod_grid_filled_frame) <= 1u;
}

// The largest view of this frame and the last. A refused world is admitted again when what an admission prices for it changes: compared
// in the rounded pixels of the admission, never with those of a view.
static Vector2i hlod_largest_asking_view(const GaussianRenderFacadeState::ResourceState &p_state) {
    Vector2i asking = p_state.hlod_view_extent.allocated;
    for (const Vector2i &size : { p_state.hlod_largest_view_size, p_state.hlod_largest_view_size_before }) {
        if (int64_t(size.x) * size.y > int64_t(asking.x) * asking.y) { asking = size; }
    }
    return asking;
}
// Two views of different size in this frame or the last: the one without room is refused alone (ADR 13.5), never the world for both.
static bool hlod_two_view_sizes(const GaussianRenderFacadeState::ResourceState &p_state) {
    return p_state.hlod_two_view_sizes_frame.is_set() && p_state.hlod_requested_view_server_frame.is_set() &&
            p_state.hlod_requested_view_server_frame.since(p_state.hlod_two_view_sizes_frame) <= 1u;
}
static uint64_t hlod_admission_pixels(const Vector2i &p_view) {
    return uint64_t(gs_hlod_budget::quantize_view_extent(p_view.x)) * uint64_t(gs_hlod_budget::quantize_view_extent(p_view.y));
}

static bool hlod_can_reduce_paged_pool(const GaussianRenderFacadeState::ResourceState &p_state) {
    return p_state.hlod_streaming && !p_state.hlod_objects_only && p_state.hlod_snapshot.is_valid() &&
            p_state.hlod_snapshot->is_paged() && p_state.hlod_committed_edit.is_null() && !p_state.hlod_snapshot->has_edits();
}

// A changed epoch can give the same requested world another snapshot after the
// stream was discarded. Preserve the refusal across recapture, until withdrawal.
static uint64_t hlod_handoff_world_id(const GaussianSplatHlodRuntimeData &p_target) {
    return p_target.source_world.is_valid() ? uint64_t(p_target.source_world->get_instance_id()) : uint64_t(p_target.get_instance_id());
}

void GaussianSplatRenderer::readmit_hlod_world_for_budget_change() {
    using namespace gs_hlod_budget;
    auto &state = get_resource_state();
    RenderingDevice *rd = get_device_state().rd;
    const Ref<GaussianSplatHlodRuntimeData> snapshot = state.hlod_snapshot;
    const bool refused = state.hlod_world_admission == WorldAdmission::REFUSED;
    if (!rd || snapshot.is_null() ||
            (!refused && state.hlod_world_admission != WorldAdmission::WHOLE && state.hlod_world_admission != WorldAdmission::STREAM)) { return; }
    ProjectSettings *ps = ProjectSettings::get_singleton();
    const int64_t setting = ps ? int64_t(gs::settings::get_int(ps, ROUTE_VRAM_BUDGET_SETTING, 0)) : 0;
    auto &reduction = state.hlod_reduction;
    // Only an exchange keeps G_old until the room is there: a next paged world waits, or its draw handoff was refused and not withdrawn yet.
    // Without one a changed G applies at once, and the pool gives way within the margin (ADR 13.5).
    bool next_world = false;
    {
        MutexLock lock(incoming_world_mutex);
        next_world = (incoming_world && incoming_world->data->is_paged()) || (incoming_handoff_world != 0 && incoming_handoff_world != hlod_handoff_world_id(**snapshot));
    }
    if (reduction.target && (!next_world || reduction.target != sat_mul(uint64_t(MAX<int64_t>(0, setting)), MIB))) {
        if (state.hlod_pending_candidate.donor_root) { hlod_drop_pending_candidate(this, false); }
        reduction = {};
    }
    const bool g_changed = setting != state.hlod_budget_g_setting_mb && setting != state.hlod_budget_g_refused_setting_mb;
    // Lane G (audit Codex-6): a world refused at its admission is admitted again when what it was priced with changes, not
    // only G: the objects (removed objects free O for W) or max_splats. Without it a world refused beside objects stayed
    // refused after they were removed, until a reload or a change of G.
    // Only a region that describes the director's object set prices O: between a release and the next bundle the region is
    // empty although objects are registered, and an admission priced then would take a world that does not fit beside them.
    const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    const bool region_current = director && (director->get_instance_count_for_renderer(this) == 0 ||
            (state.has_hlod_prepared_bundle() && state.hlod_instance_asset_generation == hlod_admitted_asset_generation(director)));
    const bool pricing_changed = refused && region_current && hlod_admission_pricing_key(this) != state.hlod_world_admission_refused_pricing;
    // The grid of an earlier, larger view is no reason to refuse a world or a budget the view of now fits in.
    const Vector2i drawn = state.hlod_view_extent.drawn;
    const bool spare_grid = state.hlod_view_extent.allocated != drawn && drawn.x > 0 && drawn.y > 0 && !hlod_grid_filled_lately(state);
    // A world installed before its view is known is priced for the window. Refused, it is admitted again for the view that asks for it,
    // the largest one of this frame and the last, and then only when that size changes (#1934). Of two sizes the smaller one asks too.
    const bool two_sizes = hlod_two_view_sizes(state);
    const Vector2i asking = spare_grid ? drawn : (two_sizes ? state.hlod_view_extent.allocated : hlod_largest_asking_view(state));
    const uint64_t asking_pixels = hlod_admission_pixels(asking), refused_pixels = state.hlod_budget_classes.inputs.view_pixels;
    const bool view_changed = refused && region_current && asking.x > 0 && asking.y > 0 &&
            (two_sizes ? asking_pixels < refused_pixels : asking_pixels != refused_pixels);
    if (!g_changed && !pricing_changed && !view_changed) { return; }
    WorldDecision decision = admit_hlod_world(snapshot, get_max_splats(), setting, refused ? asking : Vector2i());
    if (decision.drops_transparent_order) {
        // The textures go first, with the next publication; the one after it takes the budget.
        hlod_give_up_transparent_order();
        return;
    }
    if (refused) {
        // Review M3 (PR #1677 round 1): a world refused at its admission is admitted again under the changed G; nothing of it is
        // installed on the route, so there is no G_old to keep: the decision applies either way (a world that fits now draws,
        // one that still does not stays refused under the new G, counted and warned once per world).
        if (decision.kind == WorldAdmission::UNKNOWN) { return; }
        if (decision.kind != WorldAdmission::REFUSED && g_changed) { ++state.hlod_budget_readmissions; }
        apply_hlod_world_admission(snapshot, decision);
        return;
    }
    // #2048: priced without the unused objects, which still lie in the atlas. They go first, under the old budget.
    if ((decision.kind == WorldAdmission::WHOLE || decision.kind == WorldAdmission::STREAM) && state.hlod_instance_region.unused_assets &&
            !state.hlod_instance_region.reserved_records && state.hlod_route_ledger.total() > decision.classes.g) {
        hlod_yield_unused_assets();
        return;
    }
    const auto exchange = [&]() {
        SWAP(state.hlod_world_admission, decision.kind);
        SWAP(state.hlod_budget_classes, decision.classes);
        SWAP(state.hlod_budget_pool_stride_bytes, decision.pool_stride_bytes);
        SWAP(state.hlod_budget_pool_scratch_bytes_per_record, decision.pool_scratch_bytes_per_record);
        SWAP(state.hlod_budget_g_setting_mb, decision.g_setting_mb);
        SWAP(state.hlod_budget_g_source, decision.g_source);
        hlod_route_ledger(state, rd);
    };
    bool grid_goes = false;
    if (spare_grid && decision.kind == WorldAdmission::REFUSED) {
        const WorldDecision own = admit_hlod_world(snapshot, get_max_splats(), setting, drawn);
        grid_goes = own.kind == WorldAdmission::WHOLE || own.kind == WorldAdmission::STREAM;
        if (grid_goes) { decision = own; }
        if (own.drops_transparent_order) {
            hlod_give_up_transparent_order();
            return;
        }
    }
    if (decision.kind == WorldAdmission::WHOLE || decision.kind == WorldAdmission::STREAM) {
        const bool can_bridge = decision.kind == WorldAdmission::STREAM && decision.classes.g < state.hlod_budget_g_bytes &&
                hlod_can_reduce_paged_pool(state) && get_lod_enabled() && state.hlod_prepared_snapshot == snapshot &&
                decision.classes.inputs.splat_reserve == state.hlod_relative_capacity;
        uint64_t owned_before = 0;
        if (can_bridge && !get_hlod_owned_byte_upper_bound(owned_before)) { return; }
        exchange();
        // The classes price a fresh route. This one also holds the record storage of its past: a budget the root does not fit
        // beside it would release the pool and never draw the world again.
        const bool lowered = state.hlod_budget_classes.g < decision.classes.g && state.hlod_world_admission == WorldAdmission::STREAM && state.hlod_streaming;
        if (lowered && state.hlod_committed_edit.is_valid()) { // What the views need of an edited world moves with them.
            hlod_note_root_pool(state, *snapshot.ptr(), state.hlod_relative.quantized, state.hlod_relative_capacity, state.hlod_instance_rows, state.hlod_instance_region);
        }
        grid_goes = grid_goes ? hlod_root_fits_without_grid(drawn) : lowered && spare_grid && hlod_grid_in_the_way(drawn);
        if (grid_goes) {
            // Under the old budget first, where the view's own grid fits beside the larger one: this frame allocates it, the next one
            // asks for the new budget again, and nothing is dark. Only a view that draws gets there.
            exchange();
            const uint64_t need = hlod_view_need(state, tile_renderer_state.renderer, subsystem_state.output_compositor.ptr(), rd, drawn);
            const bool draws = state.hlod_world_draw_records > 0;
            const bool beside = draws && gs_hlod_budget::sat_add(state.hlod_route_ledger.total(), need) <= hlod_route_limit_bytes(state, rd);
            // No room beside it: the pool gives way first, to its coarsest one, while the view draws on in the larger grid. The room it
            // leaves is there once its bytes have retired. A pool that cannot give way says so (release_first).
            if (draws && !beside && state.hlod_streaming && state.hlod_resize.release_first != state.hlod_view_extent.allocated) {
                state.hlod_resize.shrink_pool = !state.hlod_pending_candidate.active && state.hlod_route_ledger.retiring_bytes() == 0;
                return;
            }
            hlod_leave_view_grid();
            if (beside) { return; }
            // Otherwise the larger grid goes first. Its bytes retire with the frames after this one; until then the view waits.
            exchange();
            tile_renderer_state.renderer->release_hlod_route_grid(true);
            uint64_t owned = 0;
            get_hlod_owned_byte_upper_bound(owned); // The ledger sees the release.
        } else if (lowered && !hlod_root_fits_beside(0u)) {
            exchange();
            if (state.hlod_transparent_order.live_bytes > 0) {
                hlod_give_up_transparent_order();
                return;
            }
            decision.kind = WorldAdmission::REFUSED;
            decision.refusal = WorldRefusal::COARSEST_CUT_EXCEEDS_WORLD_CLASS;
        } else if (can_bridge && state.hlod_incoming.lower_g == state.hlod_budget_g_bytes) {
            // The prepared world is priced for this limit. Only its checked
            // submission may install it, even after the donor has shrunk.
            exchange();
            return;
        } else if (can_bridge && next_world && owned_before > state.hlod_budget_g_bytes) {
            // A fresh admission can fit although the currently installed pool
            // does not. Keep G_old while its replacement loads and it retires.
            exchange();
            const gs_hlod_route_clock::WallTime now(OS::get_singleton()->get_ticks_usec());
            if (!reduction.since.is_set()) {
                reduction.target = decision.classes.g;
                reduction.since = now;
            }
            if (now.since(reduction.since) < INCOMING_WORLD_MAX_WAIT_USEC) {
                if (state.hlod_pending_candidate.active || state.hlod_route_ledger.retiring_bytes() != 0) { return; }
                if (!reduction.started && state.hlod_stream_atlas_records > hlod_coarsest_pages(state, **snapshot) * HlodNodeStreamer::Config::DEFAULT_PAGE_SPLATS &&
                        _open_paged_stream(true)) { return; }
            }
            if (state.hlod_pending_candidate.donor_root) { hlod_drop_pending_candidate(this, true); }
            decision.kind = WorldAdmission::REFUSED;
            decision.refusal = WorldRefusal::COARSEST_CUT_EXCEEDS_WORLD_CLASS;
        } else if (can_bridge && reduction.started && state.hlod_streamer.is_valid()) {
            // Reprice the provisional pool for the accepted G. Its next
            // refinement uses the newly available room, not G_old's reserve.
            const uint64_t stride = state.hlod_budget_pool_stride_bytes;
            state.hlod_pool_reserve_bytes = frame_class_reserve(state.hlod_budget_classes, sat_mul(state.hlod_instance_region.drawn_records(), stride),
                    stride, state.hlod_streamer->get_residency().config().page_splats, (uint64_t(hlod_max_pages_per_node(**snapshot)) + 1u) * sizeof(uint32_t),
                    0u, hlod_coarsest_pages(state, **snapshot));
            state.hlod_pool_reserve_g = state.hlod_budget_g_bytes;
            state.hlod_pool_budget_lowered = true;
            state.hlod_repriced_reserve_g = state.hlod_pool_reserve_g;
            state.hlod_repriced_reserve_bytes = state.hlod_pool_reserve_bytes;
            state.hlod_repriced_refine_frame = gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame());
        }
    }
    reduction = {};
    if (decision.kind == WorldAdmission::REFUSED || decision.kind == WorldAdmission::UNKNOWN) {
        // Refused: G_old stays the route's limit (the admission changed nothing), and this value is not tried again until
        // the setting changes.
        state.hlod_budget_g_refused_setting_mb = setting;
        ++state.hlod_budget_change_refusals;
        const char *key = budget_change_refusal_reason(decision.refusal);
        state.hlod_budget_change_last_refusal = key ? String(key) : String("hlod_budget_change_refused");
        WARN_PRINT(vformat("[GaussianSplatRenderer] %s = %d MiB refused (%s): the installed world does not fit it. The route keeps G = %d MiB.",
                ROUTE_VRAM_BUDGET_SETTING, setting, state.hlod_budget_change_last_refusal, int64_t(state.hlod_budget_g_bytes >> 20)));
        return;
    }
    ++state.hlod_budget_readmissions;
    state.hlod_budget_g_refused_setting_mb = -1;
    publish_hlod_world_admission_reason();
}

// Review P-m6 (plan section 2.3): R_F is max(the seed at K_res, the demand the frames of this world measured). The admission
// at install only knows the seed; a frame whose overlap demand exceeds R_F re-admits the installed world under the same G with
// the measured peak (admit_hlod_world reads hlod_overlap_demand_peak_records), so a small world seen up close, whose demand
// per leaf exceeds the seed, is not held at a record cap no frontier fits (hlod_bootstrap_infeasible). Only the same kind is
// taken (a whole world never turns into a streamed one under its installed bundle); a refusal keeps R_F, which then bounds
// the storage. One attempt per new peak of the world: a refused peak is not priced again every frame.
bool GaussianSplatRenderer::readmit_hlod_world_for_overlap_demand() {
    using namespace gs_hlod_budget;
    auto &state = get_resource_state();
    RenderingDevice *rd = get_device_state().rd;
    const Ref<GaussianSplatHlodRuntimeData> snapshot = state.hlod_snapshot;
    if (!rd || snapshot.is_null() ||
            (state.hlod_world_admission != WorldAdmission::WHOLE && state.hlod_world_admission != WorldAdmission::STREAM)) { return false; }
    const uint64_t world = uint64_t(snapshot->get_instance_id());
    if (state.hlod_overlap_demand_peak_snapshot != world) { return false; }
    // Review P-L2 (PR #1677 round 1): no re-admission per frame. Lane G (audit Codex-8): the window a peak is not re-admitted
    // in is the overlap capacity the world was actually admitted with (R_F), not +10 % of the last peak: an admission that fell
    // back to the bare peak (hlod_overlap_window_fallbacks) holds no +10 %, and a demand between it and +10 % was bounded at
    // R_F for good although it fit G. A peak that is refused, or admitted below itself, is not priced again within its +10 %.
    if (state.hlod_overlap_readmit_snapshot == world) {
        const uint64_t admitted = state.hlod_budget_classes.overlap_records;
        const uint64_t refused_window = state.hlod_overlap_readmit_refused
                ? gs_hlod_budget::sat_add(state.hlod_overlap_readmit_peak_records, state.hlod_overlap_readmit_peak_records / 10u) : 0u;
        if (state.hlod_overlap_demand_peak_records <= MAX(admitted, refused_window)) { return false; }
    }
    state.hlod_overlap_readmit_snapshot = world;
    state.hlod_overlap_readmit_peak_records = state.hlod_overlap_demand_peak_records;
    const WorldDecision decision = admit_hlod_world(snapshot, get_max_splats(), state.hlod_budget_g_setting_mb);
    if (decision.kind != state.hlod_world_admission || decision.classes.g != state.hlod_budget_classes.g || decision.drops_transparent_order) {
        ++state.hlod_overlap_readmission_refusals;
        state.hlod_overlap_readmit_refused = true;
        return false;
    }
    // Codex review of #1686: an admission whose R_F does not hold the peak (clipped at OVERLAP_MAX_PERCENT of G or at the
    // record cap) is suppressed within the peak's +10 % like a refusal; it would price the same peak again every frame.
    state.hlod_overlap_readmit_refused = decision.classes.overlap_records < state.hlod_overlap_readmit_peak_records;
    ++state.hlod_overlap_readmissions;
    state.hlod_budget_classes = decision.classes;
    state.hlod_budget_pool_stride_bytes = decision.pool_stride_bytes;
    state.hlod_budget_pool_scratch_bytes_per_record = decision.pool_scratch_bytes_per_record;
    return true;
}

// #1859: the textures that sort the splats against transparent objects, as a part of the route's budget.
static void hlod_reconcile_transparent_order(gs_hlod_budget::TransparentOrder &r_order, RenderingDevice *p_rd) {
    for (uint32_t i = r_order.views.size(); i-- > 0;) {
        if (p_rd->texture_is_valid(r_order.views[i].texture)) { continue; } // They live and die together.
        r_order.live_bytes -= r_order.views[i].bytes;
        r_order.freed_bytes += r_order.views[i].bytes;
        r_order.views.remove_at_unordered(i);
    }
}

// The installed world under the same G, with another reserve. Refused, or of another kind (a whole world never turns into a
// streamed one under its bundle): nothing changes.
bool GaussianSplatRenderer::hlod_reserve_transparent_order(uint64_t p_bytes) {
    auto &state = get_resource_state();
    const auto decision = admit_hlod_world(state.hlod_snapshot, get_max_splats(), state.hlod_budget_g_setting_mb, Vector2i(), p_bytes);
    if (decision.kind != state.hlod_world_admission || decision.classes.g != state.hlod_budget_classes.g) { return false; }
    state.hlod_transparent_order.reserve_bytes = p_bytes;
    state.hlod_budget_classes = decision.classes;
    state.hlod_budget_pool_stride_bytes = decision.pool_stride_bytes;
    state.hlod_budget_pool_scratch_bytes_per_record = decision.pool_scratch_bytes_per_record;
    return true;
}

bool GaussianSplatRenderer::admit_transparent_order(const RenderSceneBuffersRD *p_buffers, uint64_t p_new_bytes,
        gs_transparent_order::Fallback &r_fallback) {
    using namespace gs_hlod_budget;
    auto &state = get_resource_state();
    auto &order = state.hlod_transparent_order;
    RenderingDevice *rd = get_device_state().rd;
    if (!p_buffers || !rd || rd != RenderingDevice::get_singleton()) { return true; } // Not the device of the route.
    const uint64_t now = OS::get_singleton()->get_ticks_msec();
    order.asked_msec = now;
    hlod_reconcile_transparent_order(order, rd);
    const auto draw = [&]() {
        order.stop_waiting();
        order.used_server_frame = live_server_frame();
        return true;
    };
    r_fallback = gs_transparent_order::FALLBACK_BUDGET;
    if (order.release) { return false; }
    if (p_new_bytes == 0) { return draw(); }

    const Ref<GaussianSplatHlodRuntimeData> world = state.hlod_snapshot;
    const uint64_t limit = hlod_route_limit_bytes(state, rd);
    const uint64_t wanted = sat_add(order.live_bytes, p_new_bytes);
    uint64_t price = _mix_generation(_mix_generation(0x1859u, wanted), limit);
    price = _mix_generation(price, world.is_valid() ? uint64_t(world->get_instance_id()) : 0u);
    const bool settling = state.hlod_route_ledger.retiring_bytes() != 0 || state.hlod_pending_candidate.active ||
            (state.hlod_streaming && state.hlod_streamer.is_valid() && !state.hlod_streamer->is_base_resident());
    // Given up for the first pool: that one comes first, or it would not fit again.
    if (!settling && state.hlod_relative.bytes != 0 && !(world.is_valid() && state.hlod_objects_only)) { order.settled(now); }
    if (!order.may_ask(price, now)) { return false; }
    const auto refuse = [&]() {
        order.refuse(price, now);
        return false;
    };
    const auto wait = [&]() {
        r_fallback = gs_transparent_order::FALLBACK_BUDGET_WAITS;
        ++order.waits;
        return false;
    };
    if (world.is_valid() && state.hlod_world_admission == WorldAdmission::UNKNOWN) { return wait(); } // Admitted later in this frame.
    const bool admitted = world.is_valid() && hlod_matching_admission(state, limit);
    if (admitted && state.hlod_budget_classes.inputs.transparent_order_bytes < wanted && !hlod_reserve_transparent_order(wanted)) { return refuse(); }

    // Then the bytes that the device holds now, and what this frame has to allocate besides.
    TransparentOrderRequest ask;
    const Ref<TileRenderer> &tile = tile_renderer_state.renderer;
    if (tile.is_null() || !get_hlod_owned_byte_upper_bound(ask.held_bytes)) { return draw(); } // The route holds nothing yet.
    ask.limit = limit;
    ask.needed_bytes = p_new_bytes;
    uint64_t scratch = 0;
    if (world.is_valid()) {
        ask.needed_bytes = sat_add(ask.needed_bytes, hlod_view_need(state, tile, subsystem_state.output_compositor.ptr(), rd, p_buffers->get_internal_size()));
        if (admitted) { ask.needed_bytes = sat_add(ask.needed_bytes, state.hlod_budget_classes.inputs.cpu_view_bytes); }
        if (state.hlod_relative_capacity != 0) {
            scratch = tile->get_hlod_scratch_fixed_growth_bytes(state.hlod_relative_capacity,
                    hlod_smallest_pool_packs(state, *world.ptr(), pipeline_features_effective.enable_packed_stage_data,
                            HlodNodeStreamer::Config().page_splats, state.hlod_instance_region.drawn_records()));
            ask.needed_bytes = sat_add(ask.needed_bytes, scratch);
        }
    }
    ask.settling = settling;
    ask.gave_way = order.gave_way;
    if (admitted && state.hlod_streaming && !state.hlod_objects_only && state.hlod_streamer.is_valid() && state.hlod_streamer->is_base_resident() &&
            state.hlod_root_pool_world == uint64_t(world->get_instance_id())) {
        ask.pool_bytes = state.hlod_relative.bytes;
        ask.smallest_pool_bytes = sat_add(state.hlod_root_pool_bytes, scratch);
    }
    switch (transparent_order_step(ask)) {
        case TransparentOrderStep::DRAW:
            return draw();
        case TransparentOrderStep::WAIT:
            return wait();
        case TransparentOrderStep::SHRINK_POOL:
            // The prepared bundle does not fit beside these bytes any more: the publication builds a smaller one beside it.
            order.pool_yields += order.yield_bytes == 0 ? 1u : 0u;
            order.yield_bytes = ask.needed_bytes;
            return wait();
        case TransparentOrderStep::REFUSE:
            break;
    }
    return refuse();
}

void GaussianSplatRenderer::note_transparent_order(const RenderSceneBuffersRD *p_buffers, const StringName &p_scope, RID p_texture, uint64_t p_bytes) {
    auto &order = get_resource_state().hlod_transparent_order;
    RenderingDevice *rd = get_device_state().rd;
    if (!p_buffers || p_bytes == 0 || !rd || rd != RenderingDevice::get_singleton()) { return; }
    order.live_bytes += p_bytes;
    const uint64_t buffers = uint64_t(p_buffers->get_instance_id());
    for (auto &view : order.views) {
        if (view.buffers == buffers && view.texture == p_texture) {
            view.bytes += p_bytes;
            return;
        }
    }
    order.views.push_back({ buffers, p_scope, p_texture, p_bytes });
}

void GaussianSplatRenderer::hlod_give_up_transparent_order() {
    auto &state = get_resource_state();
    auto &order = state.hlod_transparent_order;
    if (order.live_bytes == 0 && order.reserve_bytes == 0) { return; }
    order.give_up(state.hlod_route_ledger.retiring_bytes() != 0, OS::get_singleton()->get_ticks_msec());
    order.reserve_bytes = 0;
    order.release = order.live_bytes > 0;
}

// Render thread, before the publication prices anything.
void GaussianSplatRenderer::hlod_tend_transparent_order() {
    auto &state = get_resource_state();
    auto &order = state.hlod_transparent_order;
    RenderingDevice *rd = get_device_state().rd;
    if (!rd || rd != RenderingDevice::get_singleton()) { return; }
    hlod_reconcile_transparent_order(order, rd);
    // Not while the view of this frame draws with them.
    if (order.release && order.used_server_frame != live_server_frame()) {
        for (const auto &view : order.views) {
            if (RenderSceneBuffersRD *buffers = Object::cast_to<RenderSceneBuffersRD>(ObjectDB::get_instance(ObjectID(view.buffers)))) {
                buffers->clear_context(view.scope);
            }
        }
        order.release = false;
        ++order.releases;
        hlod_reconcile_transparent_order(order, rd);
    }
    if (!order.reserve_expired(OS::get_singleton()->get_ticks_msec())) { return; }
    order.gave_way = false;
    if (state.hlod_snapshot.is_null() || !hlod_matching_admission(state, hlod_route_limit_of(state, rd)) ||
            !hlod_reserve_transparent_order(order.live_bytes)) { order.reserve_bytes = order.live_bytes; }
}

String GaussianSplatRenderer::get_hlod_world_admission_reason() const {
    MutexLock lock(hlod_admission_reason_mutex);
    return hlod_admission_reason_published;
}

void GaussianSplatRenderer::publish_hlod_world_admission_reason() {
    const auto &state = get_resource_state();
    const String reason = state.hlod_world_admission == gs_hlod_budget::WorldAdmission::REFUSED ? state.hlod_world_admission_reason : String();
    MutexLock lock(hlod_admission_reason_mutex);
    hlod_admission_reason_published = reason;
}

// PR-11a-3c2 (plan section 2.2): max_splats on the HLOD route. See gaussian_splat_renderer.h for the contracts.

// The view cap C a max_splats value of `p_count` gives (get_hlod_view_splat_cap() with that value).
static uint64_t hlod_view_cap_for(const GaussianRenderFacadeState::ResourceState &p_state, int p_count) {
    const int count = MAX(1, p_count);
    if (p_state.hlod_view_splat_cap > 0 && count == p_state.hlod_view_splat_cap_clamped) {
        return uint64_t(MAX(count, p_state.hlod_view_splat_cap));
    }
    return uint64_t(count);
}

uint32_t GaussianSplatRenderer::hlod_route_splat_reserve() const {
    const auto &state = get_resource_state();
    if (state.hlod_route_splat_reserve == 0 || !state.has_hlod_prepared_bundle()) { return 0; }
    const uint64_t key = state.hlod_objects_only ? HLOD_OBJECTS_ONLY_RESERVE_KEY :
            (state.hlod_prepared_snapshot.is_valid() ? uint64_t(state.hlod_prepared_snapshot->get_instance_id()) : 0u);
    return key != 0 && key == state.hlod_route_splat_reserve_key ? state.hlod_route_splat_reserve : 0u;
}

bool GaussianSplatRenderer::hlod_sort_growth_fits(uint32_t p_capacity) {
    // PR-11a-3c2 (c1 review m4): a sort growth is priced against the publication's limit BEFORE it is allocated (the
    // candidate's own memory check comes after the sort exists). Unpriceable or over the limit: the sort does not grow and
    // the caller's sort-allocation refusal names it.
    auto &state = get_resource_state();
    RenderingDevice *rd = get_device_state().rd;
    const Ref<GPUSortingPipeline> &sorter = subsystem_state.sorting_pipeline;
    uint64_t wanted = 0, live = 0;
    if (!rd || sorter.is_null() || !sorter->estimate_buffer_bytes(p_capacity, wanted) || !get_hlod_owned_byte_upper_bound(live)) {
        return false;
    }
    // Review MED-1: the new sort is built next to the old one, which the live bytes still hold until its deferred free, so
    // the peak is old + new: the whole new sort is charged on top of the live bytes, against the route's limit L.
    const uint64_t limit = hlod_route_limit_bytes(state, rd);
    return live <= limit && wanted <= limit - live;
}

int GaussianSplatRenderer::hlod_overlap_seed_budget(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot) const {
    // PR-11a-3c2 (plan section 2.2): the overlap seed follows the splat reserve K_res, not max_splats, so a max_splats change
    // inside the reserve does not move the seed either. Before the reserve is fixed: what its admission will fix.
    uint32_t budget = hlod_route_splat_reserve();
    if (budget == 0 && p_snapshot.is_valid()) {
        budget = hlod_splat_capacity(p_snapshot->leaf_count, uint64_t(p_snapshot->get_instance_id()), get_resource_state().hlod_instance_region, true);
    }
    return budget > 0 ? int(MIN<uint32_t>(budget, uint32_t(INT32_MAX))) : MAX(1, get_performance_settings().max_splats);
}

uint64_t GaussianSplatRenderer::hlod_world_min_validated(bool p_lod_enabled) const {
    const auto &state = get_resource_state();
    const Ref<GaussianSplatHlodRuntimeData> served = get_hlod_served_snapshot();
    const Ref<GaussianSplatHlodRuntimeData> data = served.is_valid() ? served : state.hlod_snapshot;
    const auto &slot = state.hlod_world_min[p_lod_enabled ? 1 : 0];
    if (data.is_null() || slot.snapshot != uint64_t(data->get_instance_id())) { return gs_hlod_bundle::WORLD_MIN_UNKNOWN; }
    return slot.splats;
}

uint64_t GaussianSplatRenderer::hlod_prepared_reserve_key() const {
    const auto &state = get_resource_state();
    if (state.hlod_objects_only) { return HLOD_OBJECTS_ONLY_RESERVE_KEY; }
    return state.hlod_prepared_snapshot.is_valid() ? uint64_t(state.hlod_prepared_snapshot->get_instance_id()) : 0u;
}

uint64_t GaussianSplatRenderer::hlod_world_min_for(bool p_lod_enabled, uint64_t p_world_key) const {
    // Review M2: the floor the reserve of p_world_key was fixed with is never undercut for that reserve (a smaller one would
    // grow the objects' share past it); a larger validated one (LOD off: every leaf) raises it. A reserve fixed before any
    // validation keeps the half floor until its next admission. Final review M-A: only the reserve of THIS world key counts
    // (another world's or the objects-only bundle's latched floor says nothing about this world).
    const auto &state = get_resource_state();
    const uint64_t current = hlod_world_min_validated(p_lod_enabled);
    if (state.hlod_route_splat_reserve == 0 || p_world_key == 0 || p_world_key == HLOD_OBJECTS_ONLY_RESERVE_KEY ||
            state.hlod_route_splat_reserve_key != p_world_key) {
        return current;
    }
    const uint64_t latched = state.hlod_route_splat_reserve_world_min;
    if (latched == gs_hlod_bundle::WORLD_MIN_UNKNOWN) { return gs_hlod_bundle::WORLD_MIN_UNKNOWN; }
    return current == gs_hlod_bundle::WORLD_MIN_UNKNOWN ? latched : MAX(latched, current);
}

uint64_t GaussianSplatRenderer::hlod_world_min_splats() const {
    return hlod_world_min_for(get_lod_enabled(), hlod_prepared_reserve_key());
}

uint32_t GaussianSplatRenderer::hlod_splat_capacity(uint32_t p_leaf_count, uint64_t p_world_key, const gs_hlod_bundle::InstanceRegion &p_region,
        bool p_world_present) const {
    const auto &state = get_resource_state();
    const uint64_t view_cap = get_hlod_view_splat_cap();
    // The floor this world's reserve is sized with (hlod_latch_splat_reserve latches the same one).
    const uint64_t world_min = p_world_present ? hlod_world_min_for(get_lod_enabled(), p_world_key) : gs_hlod_bundle::WORLD_MIN_UNKNOWN;
    const uint32_t need = gs_hlod_bundle::reserve_need(p_leaf_count, get_performance_settings().max_splats, view_cap, p_region,
            p_world_present, world_min);
    if (state.hlod_route_splat_reserve != 0 && state.hlod_route_splat_reserve_key == p_world_key &&
            state.hlod_reserve_detail_divisor == p_region.detail_divisor && need <= state.hlod_route_splat_reserve) {
        return state.hlod_route_splat_reserve; // Inside the reserve: the bundle and the sort stay as they are.
    }
    return gs_hlod_bundle::route_splat_reserve(need, view_cap, p_world_present); // What the admission of this world fixes.
}

void GaussianSplatRenderer::hlod_latch_splat_reserve(uint32_t p_reserve, uint64_t p_world_key) {
    auto &state = get_resource_state();
    const bool same_level = state.hlod_reserve_detail_divisor == state.hlod_instance_region.detail_divisor;
    if (p_reserve == 0 || (same_level && state.hlod_route_splat_reserve_key == p_world_key && state.hlod_route_splat_reserve >= p_reserve)) {
        return; // A newly admitted representation may lower the reserve. Ordinary cap changes cannot.
    }
    // Final review M-A: the floor the capacity was sized with (hlod_splat_capacity -> hlod_world_min_for for this key),
    // read before the reserve fields move, so the frame's share and the reserve agree.
    const uint64_t sizing_floor = p_world_key == HLOD_OBJECTS_ONLY_RESERVE_KEY ? gs_hlod_bundle::WORLD_MIN_UNKNOWN
                                                                              : hlod_world_min_for(get_lod_enabled(), p_world_key);
    if (same_level && state.hlod_route_splat_reserve_key == p_world_key && state.hlod_route_splat_reserve != 0) {
        ++state.hlod_route_splat_reserve_regrowths;
    } else {
        ++state.hlod_route_splat_reserve_admissions;
    }
    state.hlod_reserve_detail_divisor = state.hlod_instance_region.detail_divisor;
    state.hlod_route_splat_reserve = p_reserve;
    state.hlod_route_splat_reserve_key = p_world_key;
    state.hlod_route_splat_reserve_world_min = sizing_floor;
    clear_max_splats_refusal_latch(); // A value refused against the old reserve may fit the new one.
}

bool GaussianSplatRenderer::hlod_validation_input(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, Ref<GaussianSplatHlodRuntimeData> &r_data,
        Vector<uint8_t> &r_resident, uint64_t &r_residency_key, bool p_read_streamer) const {
    const auto &state = get_resource_state();
    r_data = p_snapshot;
    r_resident.clear();
    r_residency_key = 0; // Everything resident (a whole-tree world).
    if (p_snapshot.is_null()) { return false; }
    if (p_read_streamer && state.hlod_streaming && state.hlod_streamer.is_valid() && state.hlod_streamer->is_active() && state.hlod_prepared_snapshot == p_snapshot) {
        // The streamed route: the snapshot it serves (a committed edit included) and what is resident now, as the frame's
        // selector sees it (form_hlod_world_snapshot_asset).
        const Ref<GaussianSplatHlodRuntimeData> served = state.hlod_streamer->get_data();
        if (served.is_valid()) { r_data = served; }
        r_resident = state.hlod_streamer->resident_mask();
        uint64_t hash = 0xcbf29ce484222325ULL;
        for (int i = 0; i < r_resident.size(); ++i) { hash = (hash ^ r_resident[i]) * 0x100000001b3ULL; }
        r_residency_key = (hash << 2) | 2u;
    } else if (p_snapshot->is_paged()) {
        // A paged world the route does not stream yet: only its root is guaranteed resident once it does (the root run).
        if (r_resident.resize(p_snapshot->nodes.size()) != OK) { return false; }
        r_resident.fill(0);
        if (!r_resident.is_empty()) { r_resident.write[0] = 1; }
        r_residency_key = 1;
    }
    return true;
}

bool GaussianSplatRenderer::hlod_validate_splat_budget_on(const Ref<GaussianSplatHlodRuntimeData> &p_data, const Vector<uint8_t> &p_resident,
        uint64_t p_residency_key, uint64_t p_splats, bool p_lod_enabled, String &r_reason, uint64_t &r_selected_splats) {
    auto &state = get_resource_state();
    r_reason = String();
    r_selected_splats = 0;
    if (p_data.is_null() || p_data->nodes.is_empty()) { return true; } // No world cut to hold: nothing to refuse.
    const uint64_t snapshot = uint64_t(p_data->get_instance_id());
    auto &cache = state.hlod_splat_validation;
    if (cache.valid && cache.snapshot == snapshot && cache.residency == p_residency_key && cache.splats == p_splats &&
            cache.lod_enabled == p_lod_enabled) {
        ++state.hlod_budget_validation_cache_hits;
        r_reason = cache.reason;
        r_selected_splats = cache.selected_splats;
        return cache.result;
    }
    const uint64_t start = OS::get_singleton()->get_ticks_usec();
    const uint32_t nodes = uint32_t(p_data->nodes.size());
    auto &history = state.hlod_validation_history;
    bool reserved = state.hlod_validation_history_nodes == nodes;
    if (!reserved) {
        reserved = history.reserve(nodes);
        state.hlod_validation_history_nodes = reserved ? nodes : 0u;
    }
    gs_hlod_runtime::CutHistory::Result result;
    if (reserved && (p_resident.is_empty() || uint32_t(p_resident.size()) == nodes)) {
        history.invalidate();
        // The frame's selector, with every node visible (frustum off: the worst case of any view) and no refinement wish
        // (a vanishing focal length), so it keeps the coarsest cut that fits the budget: the root when it fits, else the
        // bootstrap's complete child frontier (ADR 14.2). Only the splat cap binds; the record cap is the overlap storage's
        // business (it grows), the node cap is the tree. LOD off: the leaves policy of the frame (hlod_lod_off_cut.h).
        gs_hlod_runtime::CutRequest request;
        request.camera = Vector3();
        request.frustum_enabled = false;
        request.focal_pixels = p_lod_enabled ? 1.0e-9 : 1.0;
        request.tau_pixels = 1.0;
        request.record_budget = 1.0e300;
        request.splat_budget = p_splats;
        request.node_budget = nodes;
        if (!p_resident.is_empty()) {
            request.resident = p_resident.ptr();
            request.resident_count = nodes;
        }
        if (!p_lod_enabled) { gs_hlod_lod_off::apply_leaves_policy(request); }
        result = history.select(*p_data.ptr(), request);
    }
    using Status = gs_hlod_runtime::CutHistory::SelectStatus;
    bool valid = false;
    if (result.status == Status::COMPLETE || result.status == Status::EMPTY) {
        // LOD off holds only the complete leaves cut (every leaf splat); a coarser cut is the frame's NOT_ADMITTED.
        valid = p_lod_enabled || result.status == Status::EMPTY || result.selected_splats >= uint64_t(p_data->leaf_count);
        r_selected_splats = result.selected_splats;
    }
    if (!valid) {
        using gs_hlod_budget::MaxSplatsRefusal;
        r_reason = gs_hlod_budget::max_splats_refusal_reason(
                (result.status == Status::BOOTSTRAP_MISSING_RESIDENCY || result.status == Status::UNAVAILABLE)
                        ? MaxSplatsRefusal::BELOW_COARSEST_CUT_MISSING_RESIDENCY
                        : MaxSplatsRefusal::BELOW_COARSEST_CUT);
        r_selected_splats = 0;
    }
    state.hlod_budget_validation_usec_last = OS::get_singleton()->get_ticks_usec() - start;
    state.hlod_budget_validation_usec_max = MAX(state.hlod_budget_validation_usec_max, state.hlod_budget_validation_usec_last);
    ++state.hlod_budget_validations;
    cache.valid = true;
    cache.snapshot = snapshot;
    cache.residency = p_residency_key;
    cache.splats = p_splats;
    cache.lod_enabled = p_lod_enabled;
    cache.result = valid;
    cache.selected_splats = r_selected_splats;
    cache.reason = r_reason;
    if (valid) {
        // The coarsest cut of this snapshot and LOD mode, whatever budget asked (the selector at focal ~0 refines nothing).
        auto &slot = state.hlod_world_min[p_lod_enabled ? 1 : 0];
        slot.snapshot = snapshot;
        slot.splats = r_selected_splats;
    }
    return valid;
}

bool GaussianSplatRenderer::hlod_validate_splat_budget(uint64_t p_splats, bool p_lod_enabled, String &r_reason, uint64_t *r_selected_splats) {
    r_reason = String();
    if (r_selected_splats) { *r_selected_splats = gs_hlod_bundle::WORLD_MIN_UNKNOWN; }
    if (!hlod_world_route_available()) { return true; } // No world on the route (objects alone fill the cap).
    Ref<GaussianSplatHlodRuntimeData> data;
    Vector<uint8_t> resident;
    uint64_t residency = 0;
    if (!hlod_validation_input(get_resource_state().hlod_snapshot, data, resident, residency, true)) { return true; }
    uint64_t selected = 0;
    const bool valid = hlod_validate_splat_budget_on(data, resident, residency, MAX<uint64_t>(1u, p_splats), p_lod_enabled, r_reason, selected);
    if (r_selected_splats) { *r_selected_splats = valid ? selected : gs_hlod_bundle::WORLD_MIN_UNKNOWN; }
    return valid;
}

bool GaussianSplatRenderer::hlod_validate_contract_splat_budget(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, int p_max_splats,
        bool p_lod_enabled, String &r_reason) {
    r_reason = String();
    if (p_snapshot.is_null()) { return true; }
    const auto &state = get_resource_state();
    if (p_snapshot == state.hlod_snapshot && MAX(1, p_max_splats) == get_performance_settings().max_splats && p_lod_enabled == get_lod_enabled()) {
        return true; // The installed pair again (a resubmission): it was validated when it was installed or set.
    }
    // Off the render thread (the contract is installed by the scene director): the streamer is not read; a world being
    // installed has only its root resident (a paged world) or everything (a whole-tree world), which is what is checked.
    Ref<GaussianSplatHlodRuntimeData> data;
    Vector<uint8_t> resident;
    uint64_t residency = 0;
    if (!hlod_validation_input(p_snapshot, data, resident, residency, false)) { return true; }
    uint64_t selected = 0;
    return hlod_validate_splat_budget_on(data, resident, residency, uint64_t(MAX(1, p_max_splats)), p_lod_enabled, r_reason, selected);
}

// A retained bundle can change resolution without growing its sort reserve.
// Rehearse a reduced-to-reduced transition on one source chunk at a time:
// counting the full source would veto a perfectly valid smaller atlas, while
// counting only the requested target would miss unmergeable region groups.
// The preflight never replaces the live region or allocates GPU storage.
static bool detail_replacement(const GaussianSplatRenderer *p_renderer, const gs_hlod_bundle::InstanceRegion &p_region,
        uint64_t p_view_cap, bool p_world, uint64_t p_world_min, bool p_lod, gs_hlod_bundle::InstanceRegion &r_candidate) {
    r_candidate.row_splats = p_region.row_splats;
    if (p_region.detail_divisor == 1) { return true; }
    gs_object_detail::Budget budget;
    if (p_lod && gs::settings::get_automatic_object_detail(ProjectSettings::get_singleton())) {
        budget.rows = gs_hlod_bundle::object_share_splats(p_view_cap, p_world, p_world_min);
        if (!p_world) { budget.atlas = object_atlas_limit(p_renderer, p_renderer->get_resource_state().hlod_relative.quantized); }
    }
    const uint32_t divisor = gs_object_detail::choose(p_region.assets, budget);
    if (divisor == p_region.detail_divisor) { return true; }
    r_candidate = p_region;
    r_candidate.detail_divisor = divisor;
    r_candidate.records = 0;
    r_candidate.row_splats = 0;
    LocalVector<InstanceAssetRegistration> registered;
    if (divisor > 1) {
        auto *director = GaussianSplatSceneDirector::get_singleton();
        if (!director) { return false; }
        director->collect_registered_assets_for_renderer(p_renderer, registered);
    }
    for (auto &asset : r_candidate.assets) {
        const auto &source = asset.detail_source;
        if (!source.copies) { asset.splat_count = 0; continue; } // Unused: packed no more.
        uint64_t count = source.count;
        if (divisor > 1 && source.eligible) {
            ResidentAssetDescriptor descriptor;
            for (const auto &entry : registered) {
                if (entry.asset_id == asset.asset_id) { descriptor.data = entry.data; break; }
            }
            const Ref<GaussianData> &data = descriptor.data;
            if (data.is_null() || uint64_t(data->get_instance_id()) != asset.data_id ||
                    data->get_content_revision() != asset.data_revision || uint32_t(data->get_count()) != source.count) { return false; }
            LocalVector<ResidentChunkDescriptor> chunks;
            if (!object_chunks(data, true, chunks) || chunks.size() != asset.chunk_count) { return false; }
            count = 0;
            for (const ResidentChunkDescriptor &chunk : chunks) {
                LocalVector<Gaussian> points;
                LocalVector<Vector3> sh;
                uint32_t first = 0, high = 0;
                if (!capture_object_chunk(data, chunk, points, sh, first, high)) { return false; }
                const Error merged = gs_object_detail::reduce(points, sh, high, _compute_contiguous_chunk_bounds(points, 0, points.size()), divisor);
                if (merged == ERR_OUT_OF_MEMORY) { return false; }
                // Same fallback as packing: a failed reduction keeps its entire source chunk.
                count += points.size();
            }
            if (data->get_content_revision() != asset.data_revision) { return false; }
        }
        asset.splat_count = count;
        r_candidate.records += count;
        r_candidate.row_splats += count * source.copies;
    }
    // More splats than the limit is no reason to refuse it: as with the setting off, the objects that do not fit are left out.
    // hlod_reserve_growth_fits() checks the memory.
    return true;
}

bool GaussianSplatRenderer::hlod_reserve_growth_fits(uint32_t p_capacity, uint64_t *r_required, const gs_hlod_bundle::InstanceRegion &p_candidate) {
    auto &state = get_resource_state();
    if (r_required) { *r_required = 0; }
    RenderingDevice *rd = get_device_state().rd;
    const Ref<GPUSortingPipeline> &sorter = subsystem_state.sorting_pipeline;
    if (!rd || sorter.is_null()) { return false; }
    // The candidate is built next to the old bundle and the new sort next to the old one (owner decision 10): both olds stay
    // live (in the measurement) until the new ones stand, so old + new is checked, as the object admission does (c1).
    gs_hlod_budget::ObjectAdmissionInputs in;
    in.limit = hlod_route_limit_bytes(state, rd);
    in.owned_cap = hlod_owned_cap_for(true, in.limit);
    const bool quantized = state.hlod_relative.quantized;
    const uint64_t stride = quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
    const bool replacing = !p_candidate.assets.is_empty();
    if (replacing) {
        const auto &candidate = p_candidate;
        const HlodWorld world = HlodWorld::prepared(state);
        const uint64_t world_records = state.hlod_streaming ? uint64_t(state.hlod_stream_atlas_records) :
                uint64_t(world.leaves()) + world.parents();
        const uint64_t total_records = world_records + MAX(candidate.records, candidate.reserved_records);
        const uint32_t override_mb = gs::settings::get_uint(ProjectSettings::get_singleton(),
                "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u);
        const uint64_t binding = device_storage_buffer_binding_limit(state, rd);
        const uint64_t atlas = state.hlod_streaming
                ? hlod_streamed_atlas_limit(rd->get_device_memory_budget(), in.limit, override_mb, tile_renderer_state.renderer,
                          p_capacity, binding, hlod_applied_pool_reserve(state, in.limit)).bytes
                : MIN(DeviceVramLedger::atlas_limit_for_device(rd->get_device_memory_budget(), override_mb), binding);
        if (total_records > atlas / stride) { return false; }
        in.owned_cap = state.hlod_objects_only ? hlod_objects_only_cap_for(in.limit) : hlod_owned_cap_for(state.hlod_streaming, in.limit);
        in.candidate_bundle_bytes = hlod_bundle_bytes(HlodWorld::prepared(state), true, quantized, p_capacity,
                state.hlod_instance_rows, candidate, state.hlod_stream_atlas_records);
        in.retained_atlas_bytes = 0;
    } else if (!state.hlod_objects_only && state.hlod_prepared_snapshot.is_valid()) {
        in.candidate_bundle_bytes = hlod_bundle_bytes(*state.hlod_prepared_snapshot.ptr(), true, quantized, p_capacity, state.hlod_instance_rows,
                state.hlod_instance_region, state.hlod_stream_atlas_records);
        in.retained_atlas_bytes = MIN<uint64_t>(uint64_t(state.hlod_relative.buffers.atlas_gaussian_count) * stride, in.candidate_bundle_bytes);
    } else {
        // The objects-only bundle: the tables that scale with the capacity (the region's records are kept).
        in.candidate_bundle_bytes = uint64_t(p_capacity) * (sizeof(SplatRefGPU) + sizeof(uint32_t));
        in.retained_atlas_bytes = 0;
    }
    // The whole new sort (GPUSortingPipeline::estimate_buffer_bytes, scaled from what is allocated now): the old one is freed
    // only after the frames in flight, so it is charged on top of the live bytes, which still hold the old one.
    uint64_t new_sort_bytes = 0;
    if ((!replacing || p_capacity > hlod_route_splat_reserve()) && !sorter->estimate_buffer_bytes(p_capacity, new_sort_bytes)) { return false; }
    // The frame scratch is sized from the capacity too (TileRenderer::get_hlod_scratch_reservation): its growth.
    uint64_t scratch_new = 0, scratch_old = 0, per_record = 0;
    TileRenderer::get_hlod_scratch_reservation(p_capacity, scratch_new, per_record);
    TileRenderer::get_hlod_scratch_reservation(MAX<uint32_t>(state.hlod_relative_capacity, 1u), scratch_old, per_record);
    uint64_t live = 0;
    if (!get_hlod_owned_byte_upper_bound(live)) { return false; }
    in.live_bytes = live;
    const gs_hlod_budget::ObjectAdmission priced = gs_hlod_budget::admit_registered_objects(in);
    const uint64_t scratch_growth = scratch_new > scratch_old ? scratch_new - scratch_old : 0u;
    if (priced.required_bytes == UINT64_MAX || scratch_growth > UINT64_MAX - priced.required_bytes ||
            new_sort_bytes > UINT64_MAX - priced.required_bytes - scratch_growth) { return false; }
    const uint64_t required = priced.required_bytes + new_sort_bytes + scratch_growth;
    if (r_required) { *r_required = required; }
    return required <= in.limit;
}

bool GaussianSplatRenderer::hlod_reserve_need_for(int p_count, bool p_lod_enabled, uint64_t &r_world_min, uint32_t &r_new_reserve,
        uint32_t &r_need, gs_hlod_bundle::InstanceRegion &r_candidate) const {
    const auto &state = get_resource_state();
    const int count = MAX(1, p_count);
    const bool world_present = !state.hlod_objects_only && state.hlod_prepared_snapshot.is_valid();
    const uint64_t view_cap = hlod_view_cap_for(state, count);
    // The floor the frame will use for this LOD mode (never below the one the reserve was fixed with), so a value accepted
    // here is one the publication's capacity (hlod_splat_capacity) also holds inside the reserve.
    r_world_min = world_present ? hlod_world_min_for(p_lod_enabled, hlod_prepared_reserve_key()) : gs_hlod_bundle::WORLD_MIN_UNKNOWN;
    if (!detail_replacement(this, state.hlod_instance_region, view_cap, world_present, r_world_min, p_lod_enabled, r_candidate)) { return false; }
    r_need = gs_hlod_bundle::reserve_need(world_present ? state.hlod_prepared_snapshot->leaf_count : 0u, count, view_cap,
            r_candidate, world_present, r_world_min);
    r_new_reserve = gs_hlod_bundle::route_splat_reserve(r_need, view_cap, world_present);
    return true;
}

GaussianSplatRenderer::MaxSplatsAdmission GaussianSplatRenderer::hlod_admit_max_splats(int p_count, bool p_lod_enabled, String &r_reason) {
    auto &state = get_resource_state();
    r_reason = String();
    const int count = MAX(1, p_count);
    // A contract install validated its max_splats and LOD mode as one pair before installing anything (K5).
    if (!state.hlod_budget_applying_contract && !hlod_validate_splat_budget(uint64_t(count), p_lod_enabled, r_reason)) {
        return MaxSplatsAdmission::REFUSED;
    }
    const uint32_t reserve = hlod_route_splat_reserve();
    if (reserve == 0) { return MaxSplatsAdmission::OFF_ROUTE; }
    const bool world_present = !state.hlod_objects_only && state.hlod_prepared_snapshot.is_valid();
    uint64_t world_min = gs_hlod_bundle::WORLD_MIN_UNKNOWN;
    uint32_t new_reserve = 0;
    uint32_t need = 0;
    gs_hlod_bundle::InstanceRegion candidate;
    if (!hlod_reserve_need_for(count, p_lod_enabled, world_min, new_reserve, need, candidate)) {
        r_reason = gs_hlod_budget::max_splats_refusal_reason(gs_hlod_budget::MaxSplatsRefusal::ABOVE_ROUTE_RESERVE);
        return MaxSplatsAdmission::REFUSED;
    }
    if (need <= reserve && (candidate.assets.is_empty() || hlod_reserve_growth_fits(reserve, nullptr, candidate))) {
        return MaxSplatsAdmission::WITHIN_RESERVE;
    }
    // Owner decision 10: above the reserve, the new reserve's sort is built next to the old one when it fits the route's limit
    // (L, or the test override; G from c3) together with the bundle the next publication builds at the new reserve, both
    // next to the old ones (review D1). The old sort sorts until the new one stands. Otherwise refused, keyed.
    if (need <= reserve || !hlod_reserve_growth_fits(new_reserve, nullptr, candidate) || !rebuild_gpu_sorter_beside(new_reserve, "set_max_splats(route reserve)")) {
        r_reason = gs_hlod_budget::max_splats_refusal_reason(gs_hlod_budget::MaxSplatsRefusal::ABOVE_ROUTE_RESERVE);
        return MaxSplatsAdmission::REFUSED;
    }
    state.hlod_route_splat_reserve = new_reserve;
    if (world_present) { state.hlod_route_splat_reserve_world_min = world_min; } // The floor the new reserve was sized with.
    ++state.hlod_route_splat_reserve_beside_builds;
    return MaxSplatsAdmission::REGROWN;
}

bool GaussianSplatRenderer::hlod_admit_contract_max_splats(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, int p_max_splats,
        bool p_lod_enabled, int p_view_max_splats, String &r_reason) {
    const auto &state = get_resource_state();
    r_reason = String();
    // A new world releases the old bundle: its reserve is fixed by its own first publication. Only the bundle kept for the same
    // snapshot is priced here, with the contract's own view cap, before any setter runs (review M3). The contract is installed
    // off the render thread, so this only prices (as the validation before it reads, m1); the sort next to the old one is built
    // by the contract's set_max_splats on the render thread, which admits the same value against the same view cap.
    // Two empty snapshots can retain the same objects-only atlas too.
    if (p_snapshot != state.hlod_snapshot || (p_snapshot.is_null() &&
            (!state.hlod_objects_only || state.hlod_instance_region.detail_divisor == 1))) { return true; }
    const uint32_t reserve = hlod_route_splat_reserve();
    if (reserve == 0) { return true; }
    const int count = MAX(1, p_max_splats);
    const uint64_t view_cap = p_view_max_splats > 0 ? uint64_t(MAX(count, p_view_max_splats)) : uint64_t(count);
    const bool world_present = !state.hlod_objects_only && state.hlod_prepared_snapshot.is_valid();
    const uint64_t world_min = world_present ? hlod_world_min_for(p_lod_enabled, hlod_prepared_reserve_key()) : gs_hlod_bundle::WORLD_MIN_UNKNOWN;
    gs_hlod_bundle::InstanceRegion candidate;
    if (detail_replacement(this, state.hlod_instance_region, view_cap, world_present, world_min, p_lod_enabled, candidate)) {
        const uint32_t need = gs_hlod_bundle::reserve_need(world_present ? state.hlod_prepared_snapshot->leaf_count : 0u, count, view_cap,
                candidate, world_present, world_min);
        if (need <= reserve ? candidate.assets.is_empty() || hlod_reserve_growth_fits(reserve, nullptr, candidate)
                            : hlod_reserve_growth_fits(gs_hlod_bundle::route_splat_reserve(need, view_cap, world_present), nullptr, candidate)) { return true; }
    }
    r_reason = gs_hlod_budget::max_splats_refusal_reason(gs_hlod_budget::MaxSplatsRefusal::ABOVE_ROUTE_RESERVE);
    return false;
}

void GaussianSplatRenderer::hlod_arm_refusal_latch(bool p_lod_enabled) {
    auto &state = get_resource_state();
    Ref<GaussianSplatHlodRuntimeData> data;
    Vector<uint8_t> resident;
    uint64_t residency = 0;
    if (!hlod_validation_input(state.hlod_snapshot, data, resident, residency, true)) { residency = 0; }
    state.max_splats_latch_detail = hlod_admission_fingerprint(this, 0);
    state.max_splats_latch_lod_enabled = p_lod_enabled;
    state.max_splats_latch_residency = residency;
}

void GaussianSplatRenderer::hlod_release_stale_refusal_latch() {
    if (last_refused_max_splats.load(std::memory_order_acquire) == 0 && !last_refused_lod_off.load(std::memory_order_acquire)) { return; }
    const auto &state = get_resource_state();
    Ref<GaussianSplatHlodRuntimeData> data;
    Vector<uint8_t> resident;
    uint64_t residency = 0;
    if (!hlod_validation_input(state.hlod_snapshot, data, resident, residency, true)) { residency = 0; }
    if (residency != state.max_splats_latch_residency || get_lod_enabled() != state.max_splats_latch_lod_enabled ||
            state.max_splats_latch_detail != hlod_admission_fingerprint(this, 0)) {
        clear_max_splats_refusal_latch(); // What was refused may hold now: the next set asks the render thread again.
    }
}

void GaussianSplatRenderer::note_max_splats_refusal(int64_t p_value, const String &p_reason) {
    auto &state = get_resource_state();
    ++state.max_splats_refusals;
    state.max_splats_last_refusal = p_reason;
    if (state.max_splats_last_printed_refusal != p_value) {
        state.max_splats_last_printed_refusal = p_value;
        ERR_PRINT(vformat("[GaussianSplatRenderer] max_splats %d refused on the HLOD route (%s); the previous value %d stays. "
                          "See render stats max_splats_refusals and max_splats_last_refusal.",
                p_value, p_reason, get_performance_settings().max_splats));
    }
}

void GaussianSplatRenderer::clear_max_splats_refusal_latch() {
    last_refused_max_splats.store(0, std::memory_order_release);
    last_refused_lod_off.store(false, std::memory_order_release);
    get_resource_state().max_splats_last_printed_refusal = -1;
}

#ifdef TESTS_ENABLED
uint64_t GaussianSplatRenderer::test_hlod_reserve_growth_required(int p_max_splats, uint32_t &r_new_reserve) {
    uint64_t world_min = 0, required = 0;
    uint32_t need = 0;
    gs_hlod_bundle::InstanceRegion candidate;
    if (!hlod_reserve_need_for(p_max_splats, get_lod_enabled(), world_min, r_new_reserve, need, candidate)) { return UINT64_MAX; }
    hlod_reserve_growth_fits(r_new_reserve, &required, candidate);
    return required;
}

bool GaussianSplatRenderer::test_hlod_validate_splat_budget(int64_t p_splats, String &r_reason, uint64_t *r_selected_splats) {
    return hlod_validate_splat_budget(uint64_t(MAX<int64_t>(1, p_splats)), get_lod_enabled(), r_reason, r_selected_splats);
}
#endif

// The category split of the measured device bytes, once the frame is admitted. It only explains the measurement: what it
// misses stays unattributed, and no admission reads it. The sort, the tile buffers and the textures are the live bytes the
// route's own ledger (RouteOwnedLedger) observed for this frame: an estimate per record left out the sorter's internal
// buffers and the compositor scratch (GS-COMBINED-1 B1: 18.3 MB of 200.2 MB).
static void report_hlod_ledger_categories(GaussianRenderFacadeState::ResourceState &p_state, uint32_t p_leaf_count, uint32_t p_parent_count,
        const TileRenderer &p_tile, uint64_t p_shadow_caster_bytes) {
    DeviceVramLedger &ledger = p_state.device_vram_ledger;
    const uint64_t stride = g_quantization_config.per_chunk_quantization ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
    const uint64_t relative_world_records = p_state.hlod_streaming ? uint64_t(p_state.hlod_stream_atlas_records) :
            uint64_t(p_leaf_count) + p_parent_count;
    const uint64_t pool_bytes = relative_world_records * stride;
    const uint64_t region_bytes = MAX(p_state.hlod_instance_region.records, p_state.hlod_instance_region.reserved_records) * stride;
    const uint64_t bundle_bytes = p_state.hlod_relative.bytes;
    const uint64_t atlas_bytes = pool_bytes + region_bytes;
    const RouteOwnedLedger &owned = p_state.hlod_route_ledger;
    ledger.report(DeviceVramLedger::POOL, pool_bytes);
    ledger.report(DeviceVramLedger::INSTANCE_REGION, region_bytes);
    ledger.report(DeviceVramLedger::VIEW, (bundle_bytes > atlas_bytes ? bundle_bytes - atlas_bytes : 0u) +
            p_state.region_override_buffer.bytes() + p_tile.get_region_override_neutral_bytes());
    ledger.report(DeviceVramLedger::OVERLAP, owned.live_bytes(RouteOwnedLedger::TILE_BUFFERS));
    ledger.report(DeviceVramLedger::SORT, owned.live_bytes(RouteOwnedLedger::SORT));
    ledger.report(DeviceVramLedger::HLOD_SCRATCH, p_tile.get_hlod_scratch_live_bytes());
    ledger.report(DeviceVramLedger::TARGET_TEXTURES, owned.live_bytes(RouteOwnedLedger::TARGET_TEXTURES) + owned.live_bytes(RouteOwnedLedger::COMPOSITOR) +
            owned.live_bytes(RouteOwnedLedger::TRANSPARENT_ORDER));
    ledger.report(DeviceVramLedger::OBJECT_ATLAS, p_state.resident_atlas_gaussian_buffer_size);
    ledger.report(DeviceVramLedger::SHADOW_CASTER, p_shadow_caster_bytes);
}

bool GaussianSplatRenderer::provision_hlod_route_frame(RenderSceneBuffersRD *p_render_buffers, String &r_reason, bool p_internal_composite) {
    auto &state = get_resource_state();
    auto &resize = state.hlod_resize;
    const uint64_t previous_viewport = resize.viewport;
    resize.viewport = 0;
    resize.eligible = resize.shrink_pool = resize.composite = false;
    resize.raster = Vector2i();
    const auto previous_layout = state.hlod_requested_layout;
    state.hlod_requested_layout = {};
    // Review P-H2: the view size this frame asks for, a key of the backoff latch (try_publish_hlod_resident_contract).
    if (p_render_buffers) {
        // Review H2 (PR #1677 round 1, scope): F prices one route view (hlod_budget_classes.h). A second route view of another
        // size in the same frame is not priced: counted and warned by name, never silent. Multi-view pricing is a follow-up.
        // The frame is the RenderingServer frame: the compositor's frame number, advanced once per RenderingServer draw
        // (RendererCompositorRD::begin_frame, render thread; never by a device flush or readback), the key the shadow-row
        // latch already uses. It is read as an identity only (which views share one drawn frame), never as frame pacing: the
        // engine's frame counters are not read here, and frame pacing is measured in one place (#1084,
        // check_shipped_project_scripts). Not the RenderingDevice frame index: a flush within a frame begins a device frame
        // again and writes the next index early, so two consecutive frames could share it (PR #1677 GPU CI, run 49033485641).
        // Without a live server (host tests) the frame is unknown and no view is compared.
        RendererCompositor *frame_compositor = RenderingServer::get_singleton() ? RSG::rasterizer : nullptr;
        const gs_hlod_route_clock::ServerFrame server_frame = frame_compositor
                ? gs_hlod_route_clock::ServerFrame(frame_compositor->get_frame_number()) : gs_hlod_route_clock::ServerFrame();
        finish_hlod_resize(server_frame);
        // The one place that decides which grid a view gets, and when a larger one is given back (gives_grid_back).
        const Vector2i requested = p_render_buffers->get_internal_size();
        // Only a grid that the last view was given counts as held. The tile renderer starts with one that no view asked for, and a grid
        // that the last view has left is on its way out: neither is kept for a smaller view.
        const Vector2i grid = tile_renderer_state.renderer.is_valid() ? tile_renderer_state.renderer->get_provisioned_viewport() : Vector2i();
        const Vector2i held = grid == state.hlod_view_extent.allocated ? grid : Vector2i();
        // One view fills a grid in both directions. Of several, each may need another one of them.
        const bool one_view = server_frame != state.hlod_requested_view_server_frame && state.hlod_single_view_this_frame;
        const bool wide = requested.x >= held.x, high = requested.y >= held.y;
        const gs_hlod_route_clock::WallTime now(OS::get_singleton()->get_ticks_usec());
        if (!state.hlod_grid_filled_frame.is_set() || (one_view ? wide && high : wide || high)) {
            state.hlod_grid_filled_frame = server_frame;
            state.hlod_grid_filled_time = now;
            resize.gave_way = Vector2i();
        }
        const bool filled_lately = !server_frame.is_set() || server_frame.since(state.hlod_grid_filled_frame) <= 1u;
        const uint64_t unfilled_usec = now.since(state.hlod_grid_filled_time);
        const auto fits_beside = [&]() {
            RenderingDevice *device = get_device_state().rd;
            return device && gs_hlod_budget::sat_add(state.hlod_route_ledger.total(), hlod_view_need(state, tile_renderer_state.renderer,
                    subsystem_state.output_compositor.ptr(), device, requested)) <= hlod_route_limit_bytes(state, device);
        };
        const auto &cut = state.hlod_cut_telemetry;
        const bool lacks_pages = state.hlod_streaming && cut.valid && cut.page_report.page_refused_groups != 0;
        const bool in_the_way = !filled_lately && hlod_grid_in_the_way(requested);
        const bool late = !filled_lately && unfilled_usec > gs_hlod_budget::GRID_KEEP_USEC, beside = late && fits_beside();
        // The view's own grid does not fit beside the larger one: the pool gives way first, to its coarsest one, while the view draws on
        // in the larger grid, as for a lowered budget. A pool that cannot give way says so (release_first); then the grid goes first. So it
        // does where the bytes of a pool that gave way have retired and there is still no room: never a second time.
        const bool gave_way = held != Vector2i() && resize.gave_way == held;
        const bool settled = !state.hlod_pending_candidate.active && state.hlod_route_ledger.retiring_bytes() == 0;
        resize.pool_first = late && !beside && !in_the_way && state.hlod_world_draw_records > 0 && resize.release_first != held && (gave_way ? !settled : lacks_pages);
        resize.shrink_pool = resize.pool_first && !gave_way && settled;
        bool give_back = gs_hlod_budget::gives_grid_back(filled_lately, unfilled_usec, beside || ((lacks_pages || gave_way) && !resize.pool_first), in_the_way);
#ifdef TESTS_ENABLED
        give_back = give_back || state.hlod_test_own_view_grids.load(std::memory_order_acquire);
#endif
        const auto extent = gs_hlod_budget::view_extent(requested, held, give_back);
        if (server_frame.is_set() && server_frame != state.hlod_requested_view_server_frame) {
            // With the last light disabled, prepare_hlod_light_views no longer
            // runs. Retire only bindings idle across the full grace period.
            // Residency drops their leases on its ordinary owner transition.
            auto &lights = state.hlod_light_view_stats;
            if (lights.server_frame.is_set() && lights.server_frame != server_frame) {
                lights.clear_frame();
                state.hlod_light_view_cuts.clear();
            }
            LocalVector<uint64_t> retired;
            lights.total_retired += frame_context_manager.retire_idle_light_views(server_frame, retired);
            if (state.hlod_streamer.is_valid()) {
                for (uint64_t key : retired) { state.hlod_streamer->unregister_view(key); }
            }
        }
        const bool second = server_frame.is_set() && server_frame == state.hlod_requested_view_server_frame;
        // Two views that share the larger one's grid take no memory from each other.
        if (second && extent.allocated != state.hlod_view_extent.allocated) { state.hlod_two_view_sizes_frame = server_frame; }
        if (second && requested != state.hlod_view_extent.drawn) {
            ++state.hlod_route_multi_view_frames;
            state.hlod_views_differ_frame = server_frame;
            WARN_PRINT_ONCE("[GaussianSplatRenderer] hlod_route_multi_view_unpriced: a second HLOD route view of another size draws in the same "
                            "frame. The route budget G prices one view (multi-view pricing is a follow-up); the views share one tile grid and "
                            "may hold or re-price each other. See the render stat hlod_route_multi_view_frames.");
        }
        const auto larger = [](const Vector2i &p_a, const Vector2i &p_b) { return int64_t(p_a.x) * p_a.y > int64_t(p_b.x) * p_b.y ? p_a : p_b; };
        if (server_frame.is_set() && server_frame == state.hlod_requested_view_server_frame) {
            state.hlod_single_view_this_frame = false;
            state.hlod_largest_view_size = larger(state.hlod_largest_view_size, extent.allocated);
        } else {
            const bool next = server_frame.is_set() && state.hlod_requested_view_server_frame.is_set() && server_frame.since(state.hlod_requested_view_server_frame) == 1u;
            // The previous view is priced beside this one during a resize.
            // If several views shared the frame even equal extents might have
            // different destinations. Never credit an ambiguous scratch.
            state.hlod_previous_single_view_layout = next && state.hlod_single_view_this_frame
                    ? previous_layout : gs_hlod_budget::ViewTextureLayout();
            state.hlod_single_view_this_frame = server_frame.is_set();
            state.hlod_largest_view_size_before = next ? state.hlod_largest_view_size : Vector2i();
            state.hlod_largest_view_size = extent.allocated;
        }
        state.hlod_requested_view_server_frame = server_frame;
        state.hlod_view_extent = extent;
    } else {
        state.hlod_view_extent.drawn = Vector2i(); // No frame may take the grid of an older one; the latch key stays.
    }
    const Ref<GaussianSplatHlodRuntimeData> input = state.hlod_snapshot;
    // PR-11a-3b-1: every frame the route can own is provisioned before its publication, not only a paged world's (E1):
    // without the compositor scratch the route's byte ledger does not exist, and a whole-tree world or an objects-only
    // bundle could not be admitted on its first frame. A paged world keeps its own keys and field (hlod_paged_*).
    const bool paged = input.is_valid() && input->is_paged();
    auto refuse = [&](const char *p_paged_key, const char *p_key) {
        r_reason = paged ? p_paged_key : p_key;
        if (paged) {
            state.hlod_paged_provision_reason = r_reason;
        } else {
            state.hlod_provision_reason = r_reason;
        }
        return false;
    };
    RenderingDevice *rd = get_device_state().rd;
    Ref<TileRenderer> tile = tile_renderer_state.renderer;
    OutputCompositor *compositor = subsystem_state.output_compositor.ptr();
    if (tile.is_null()) {
        // The rasterizer is gone (or not created yet): the frame may well have a target, the route has nothing to draw with.
        return refuse("hlod_paged_provisioning_needs_tile_renderer", "hlod_provisioning_needs_tile_renderer");
    }
    if (!rd || !compositor || !p_render_buffers) {
        return refuse("hlod_paged_provisioning_needs_render_target", "hlod_provisioning_needs_render_target");
    }
    const Size2i size = state.hlod_view_extent.allocated; // Provisioning allocates and prices; nothing here is drawn.
    const RID color = p_render_buffers->get_internal_texture();
    if (size.x <= 0 || size.y <= 0 || !color.is_valid()) {
        return refuse("hlod_paged_provisioning_needs_render_target", "hlod_provisioning_needs_render_target");
    }
    const RD::TextureFormat destination = rd->texture_get_format(color);
    state.hlod_requested_layout = { rd->get_device_instance_id(), size, tile->get_hlod_grid_format(),
        destination.format, destination.is_resolve_buffer, destination.is_discardable };
    state.hlod_output_copy_bytes = p_internal_composite ? 0u : hlod_output_copy_bytes(*p_render_buffers, compositor, rd, destination.format);
    // The compositor scratch is a pool entry that eviction, a resize or a device change can drop: keep it present (a pool
    // hit when it is) and the ledger live.
    // Review H1 (PR #1677 round 1, K2): a view of another size than the grid allocates its compositor scratch and, in
    // prepare_hlod_frame, its grid anew while the old ones stay or retire: priced in full (F's per-view term) against what G
    // leaves before anything is allocated. Refused, a streamed pool shrinks for it first (the next publication re-prices it
    // with these bytes, as for a refused grid). The first frame, before any ledger exists, has nothing to price against.
    const Vector2i grid_now = tile->get_provisioned_viewport();
    resize.viewport = p_render_buffers->get_render_target().get_id();
    auto prior = state.hlod_previous_single_view_layout;
    prior.extent = size;
    const uint64_t resize_limit = hlod_route_limit_bytes(state, rd);
    if (resize.release_first != size || previous_viewport != resize.viewport || !state.hlod_streaming) {
        resize.release_first = Vector2i();
    }
    if (previous_layout.extent != size || previous_viewport != resize.viewport || !state.hlod_streaming) {
        resize.retry = {};
    }
    resize.eligible = resize.release_first != size && p_internal_composite && state.hlod_streaming && state.hlod_single_view_this_frame &&
            resize.viewport && previous_viewport == resize.viewport && p_render_buffers->get_view_count() == 1 &&
            rd == RenderingDevice::get_singleton() && tile->get_active_device() == rd &&
            prior.valid() && prior == state.hlod_requested_layout && destination.format == RD::DATA_FORMAT_R16G16B16A16_SFLOAT &&
            destination.texture_type == RD::TEXTURE_TYPE_2D && destination.array_layers == 1 &&
            destination.samples == RD::TEXTURE_SAMPLES_1 && rd->texture_is_valid(p_render_buffers->get_depth_texture()) &&
            gs::settings::get_bool(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/composite/depth_test", true) && state.hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM &&
            hlod_matching_admission(state, resize_limit) && state.hlod_snapshot.is_valid() && state.hlod_snapshot == state.hlod_prepared_snapshot &&
            !state.hlod_world_hidden && !state.hlod_snapshot->has_edits() && !state.hlod_snapshot->is_stale(0) &&
            state.hlod_admission_refused_assets.is_empty() && (!state.hlod_pending_candidate.active || state.hlod_pending_candidate.holds_accepted()) &&
            state.hlod_streamer.is_valid() && state.hlod_streamer->is_base_resident() && state.hlod_streamer->get_data() == state.hlod_snapshot;
    // #1716: the scratch of sizes no view uses any more (up to VIEWPORT_BLIT_SCRATCH_MAX_PER_KIND per format after a drag) is
    // released when the size changes. Its bytes stay in the route's total until the device has freed them.
    // The copy of the size before was in use until then. Asked for again once the size has stood still for two frames, or a smaller copy
    // stays for good (#2012). A larger one serves the smaller view and stays. Not while the size still changes: the bytes that retire
    // would take the room of the next grid.
    auto &size_changed = state.hlod_view_size_changed_frame;
    const bool other_size = grid_now != Vector2i(size.x, size.y);
    if (other_size) { size_changed = state.hlod_requested_view_server_frame; }
    if (other_size || (size_changed.is_set() && state.hlod_requested_view_server_frame.is_set() && state.hlod_requested_view_server_frame.since(size_changed) >= 2u)) {
        state.hlod_scratch_sizes_released += compositor->release_unused_hlod_scratch(rd, state.hlod_requested_view_server_frame);
        if (!other_size) { size_changed = {}; }
    }
    if (grid_now != Vector2i(size.x, size.y) && state.hlod_snapshot.is_valid()) {
        uint64_t route_bytes = 0, view_pixels = 0;
        if (get_hlod_owned_byte_upper_bound(route_bytes)) {
            const uint64_t limit = hlod_route_limit_bytes(state, rd);
            const uint64_t view_bytes = hlod_route_streams(state, limit) ? hlod_view_need(state, tile, compositor, rd, Vector2i(size.x, size.y))
                                                                         : hlod_view_bytes_for_size(tile, compositor, rd, Vector2i(size.x, size.y), view_pixels);
            if (route_bytes > limit || view_bytes > limit - route_bytes) {
                // Render a new image of THIS camera into the complete held grid.
                // Only the destination-copy scratch is new (one 2D RGBA16F
                // image, no mips or MSAA). Leave the full alignment margin.
                const uint64_t scratch = hlod_held_scratch(compositor, rd, state.hlod_requested_layout) ? 0u :
                        gs_hlod_budget::sat_add(gs_hlod_budget::sat_mul(uint64_t(size.x) * uint64_t(size.y), 4u * sizeof(uint16_t)),
                                gs_hlod_budget::TEXTURE_ALIGNMENT_SLACK_BYTES);
                if (resize.eligible && route_bytes <= limit && scratch <= limit - route_bytes &&
                        tile->get_allocated_overlap_capacity() && tile->get_hlod_grid_texture_bytes(rd, grid_now) &&
                        hlod_root_fits_beside(view_bytes)) {
                    resize.raster = grid_now;
                } else {
                    if (state.hlod_incoming.stream.active) { _refuse_incoming_world(); } // The view goes first.
                    if (state.hlod_streaming) { state.hlod_view_growth_bytes = MAX(state.hlod_view_growth_bytes, view_bytes); }
                    return refuse("hlod_paged_view_size_memory_limit", "hlod_view_size_memory_limit");
                }
            }
        }
    }
    // A copy of the destination that was lost is not allocated anew for the larger size, which nobody priced.
    const Size2i copy_size = hlod_held_scratch(compositor, rd, state.hlod_requested_layout) ? size : Size2i(state.hlod_view_extent.drawn);
    if (!compositor->ensure_hlod_scratch(rd, destination, copy_size, state.hlod_requested_view_server_frame)) {
        return refuse("hlod_paged_compositor_scratch_failed", "hlod_compositor_scratch_failed");
    }
    // The view has its own scratch now: the one kept above for the ledger goes too.
    if (grid_now != Vector2i(size.x, size.y)) {
        state.hlod_scratch_sizes_released += compositor->release_unused_hlod_scratch(rd, state.hlod_requested_view_server_frame);
    }
    if (resize.raster != Vector2i()) {
        uint64_t total = 0;
        if (!hlod_held_scratch(compositor, rd, state.hlod_requested_layout) || !get_hlod_owned_byte_upper_bound(total) || total > resize_limit) {
            resize.raster = Vector2i();
            return refuse("hlod_paged_view_size_memory_limit", "hlod_view_size_memory_limit");
        }
        // A retiring grid alone calls for no pool change. Size a smaller
        // pool only if the live bytes prevent the eventual native grid.
        const uint64_t live = state.hlod_route_ledger.live_bytes();
        const uint64_t remaining = hlod_view_need(state, tile, compositor, rd, size);
        const bool waiting = resize.retry.is_set() && state.hlod_route_ledger.retiring_bytes() != 0 &&
                !RouteOwnedLedger::retire_expired(resize.retry, gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame()), rd->get_frame_delay() + 1u);
        resize.shrink_pool = !waiting && remaining > resize_limit - MIN(live, resize_limit);
        // Retirement alone should clear the remaining deficit in one
        // device window. Do not stay on the held grid indefinitely if
        // recurring allocations consume that space again.
        if (!waiting && !resize.shrink_pool) {
            if (resize.retry.is_set() || !state.hlod_route_ledger.retiring_bytes()) {
                resize.release_first = size;
            } else {
                resize.retry = gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame());
            }
        }
    }
    if (!paged) {
        // Whole-tree worlds and objects-only bundles: the tile ledger is valid without textures, and prepare_hlod_frame's
        // per-view provisioner sizes the grid and seeds or grows the overlap storage on the first frame (measured, 3b-1).
        state.hlod_provision_reason = String();
        return true;
    }
    // The tile grid is not provisioned here: prepare_hlod_frame's per-view provisioner (hlod_view_grid_action) sizes it for
    // every view of a streamed or paged world, per view and per frame. Only the first overlap seed stays: the publication
    // needs the tile ledger and overlap storage before the route's first frame. The relative route never grows the overlap
    // storage while drawing, so seed it from the world's drawn budget (gs_hlod_bundle::world_overlap_seed_records, #1472;
    // the sorting config caps it); growth afterwards is the safe-point growth in prepare_hlod_frame (a measured overflow,
    // or the record demand the cut's record cap refused).
    if (tile->get_allocated_overlap_capacity() == 0) {
        // Priced exactly like prepare_hlod_frame's per-view seed (same clamp, same bytes per record, same decision): the
        // grid for this view plus the seeded records must fit the route's ledger headroom, or nothing is allocated and the
        // route says why. Unpriced, a tree of millions of leaves seeded GBs past the limit and was refused for good after.
        const int seed_budget = hlod_overlap_seed_budget(input);
        uint32_t overlap = tile->clamp_hlod_overlap_records(gs_hlod_bundle::world_overlap_seed_records(input->leaf_count, seed_budget));
        uint64_t route_bytes = 0, live_textures = 0;
        if (!get_hlod_owned_byte_upper_bound(route_bytes) || !tile->get_hlod_texture_byte_upper_bound(live_textures)) {
            r_reason = "hlod_paged_resource_ledger_unavailable";
            state.hlod_paged_provision_reason = r_reason;
            return false;
        }
        const uint64_t g = hlod_route_limit_bytes(state, rd);
        state.device_vram_ledger.observe_device_bytes(route_bytes);
        const Vector2i grid = tile->get_provisioned_viewport();
        const uint64_t grid_need = hlod_view_need(state, tile, compositor, rd, size);
        if (hlod_pregrow_overlap(overlap)) { hlod_reconcile_streamed_reserve(this, input, g, uint32_t(seed_budget)); }
        const uint32_t target = hlod_overlap_target(state, tile, g, overlap);
        const uint64_t headroom = state.device_vram_ledger.headroom();
        const auto price_overlap = [&](uint32_t p_records) {
            return MAX(tile->get_hlod_overlap_storage_bytes(p_records), uint64_t(p_records) * tile->get_hlod_overlap_bytes_per_record());
        };
        if (hlod_pregrow_overlap(overlap) && target > overlap && grid_need <= headroom && price_overlap(target) <= headroom - grid_need) { overlap = target; }
        const uint64_t wanted_bytes = gs_hlod_budget::sat_add(grid_need, price_overlap(overlap));
        // Review H1 (K2): a grid replaced here retires next to the new one; the new one is priced in full.
        if (ResidentAtlasBudget::hlod_view_grid_action(grid.x, grid.y, size.x, size.y, 0u, 0u, wanted_bytes,
                    state.device_vram_ledger.headroom()) == ResidentAtlasBudget::HlodViewGridAction::REFUSE_MEMORY) {
            r_reason = "hlod_paged_overlap_seed_memory_limit";
            state.hlod_paged_provision_reason = r_reason;
            return false;
        }
        // Under a budget of the project the grid comes first, with next to no storage: its measured cost prices the storage and the pool.
        if (hlod_pregrow_overlap(overlap) && state.hlod_budget_g_source == gs_hlod_budget::BudgetSource::SETTING && input->is_paged() &&
                tile->provision_hlod_route(size, RD::DATA_FORMAT_MAX, 1u) == OK) {
            hlod_note_view_cost(state, tile, compositor, rd);
            hlod_reconcile_streamed_reserve(this, input, g, uint32_t(seed_budget));
            const uint32_t shared = hlod_overlap_target(state, tile, g, overlap);
            if (shared > overlap && get_hlod_owned_byte_upper_bound(route_bytes) && route_bytes <= g && price_overlap(shared) <= g - route_bytes) { overlap = shared; }
        }
        if (tile->provision_hlod_route(size, RD::DATA_FORMAT_MAX, overlap) != OK) {
            r_reason = "hlod_paged_tile_provisioning_failed";
            state.hlod_paged_provision_reason = r_reason;
            return false;
        }
        hlod_note_view_cost(state, tile, compositor, rd);
    }
    state.hlod_paged_provision_reason = String();
    return true;
}

GaussianSplatRenderer::HlodPublishOutcome GaussianSplatRenderer::try_publish_hlod_resident_contract(String &r_reason) {
    using gs_hlod_route_exit::Outcome;
    auto &state = get_resource_state();
    // One attempt, whatever it draws: every wait of the route counts these, so it also ends through frames that draw nothing.
    const gs_hlod_route_clock::RouteAttempt attempt_now = state.hlod_route_clock.begin_attempt();
    if (hlod_shadow_colour_refused()) {
        state.hlod_reason = "hlod_shadow_rows_contract_changed_within_frame";
        r_reason = state.hlod_reason;
        clear_instance_pipeline_buffers();
        return Outcome::SHADOW_ROWS_REFUSED;
    }
    // The publication that asked for unlatched rows can change the contract now. Another view's leaves the request standing.
    if (!hlod_shadow_rows_latched() && (state.hlod_shadow_rows_give_way_view == Vector2i() ||
                                               state.hlod_shadow_rows_give_way_view == state.hlod_view_extent.allocated)) {
        state.hlod_shadow_rows_give_way = false;
    }
    // A world with committed edits states the CURRENT cause on every blank frame: start from a generic one, so a return that
    // sets no reason of its own never keeps last frame's cause (or last frame's "active").
    if (hlod_edit_committed_here()) { state.hlod_reason = "hlod_publish_failed"; }
    // Lane G (audit A2-3): a hold belongs to the attempt that made it; every attempt starts unheld (the hold sites below).
    state.hlod_frame_over_budget_held = false;
    auto *director = GaussianSplatSceneDirector::get_singleton();
    const Ref<GaussianSplatHlodRuntimeData> input = state.hlod_snapshot;
    if (input.is_valid()) {
        const String refusal = gs_splat_identity::world_layout(input->nodes.size(), input->max_node_payload_count).refusal();
        if (!refusal.is_empty()) {
            note_hlod_view_refusal(refusal);
            state.hlod_reason = refusal;
            r_reason = refusal;
            clear_instance_pipeline_buffers();
            // PR-11a-3b-2 (B3): a route refusal with its own key, no longer reported as a shadow-row refusal.
            return Outcome::ROUTE_REFUSED;
        }
    }
    // PR-11a-3c3 (plan section 2.3, C-M16): a world installed without a RenderingDevice was not admitted (UNKNOWN); the first
    // frame with one admits it here, before anything of it is built. Refused, it closes the world route (objects-only).
    if (input.is_valid() && state.hlod_world_admission == gs_hlod_budget::WorldAdmission::UNKNOWN && get_device_state().rd) {
        const gs_hlod_budget::WorldDecision admission = admit_hlod_world(input, get_max_splats());
        if (admission.refusal != gs_hlod_budget::WorldRefusal::NO_DEVICE) {
            // Refused: the world route closes (hlod_world_route_available) and this frame continues as objects-only
            // (review K-M2: the objects draw in the very frame the world is refused).
            apply_hlod_world_admission(input, admission);
        }
    }
    using gs_hlod_route_exit::BrakeCause;
    RenderingDevice *rd = get_device_state().rd;
    // PR-11a-3c4 (plan section 2.4): a changed G re-admits the installed world before the frame prices anything.
    if (rd) { hlod_tend_transparent_order(); }
    if (input.is_valid() && rd) { readmit_hlod_world_for_budget_change(); }
    uint64_t owned = 0;
    const bool owned_known = input.is_valid() && rd && get_hlod_owned_byte_upper_bound(owned);
    const uint64_t g = owned_known ? hlod_route_limit_bytes(state, rd) : 0u;
    // The brake's retry series (P-M6, hlod_route_policy.h) ends with a change of snapshot, G, view or objects. Its cause is never
    // FRAME_OVER_BUDGET: that hold returns below, before the series is asked.
    // Review P-H2/M2 (PR #1677 round 1): the key holds only what changes from outside the attempt: the snapshot, the G setting
    // (or its test override), the view size the frame asks for (not the grid: a braked re-pricing releases it, and its (0, 0)
    // released the latch on every attempt, 7304 builds in 10 s) and the director's object set (not the bundle's instance
    // generation, which the release resets).
    // Lane G (audit A2-1): the object set is its asset generation only. The row generation (hlod_row_generation) moves with
    // every transform update, frustum flip and sphere effector, none of which changes what the attempt prices: a moving object
    // released the latch in every attempt and a standing brake rebuilt its candidate every frame.
    const Vector2i requested_view = state.hlod_view_extent.allocated;
    auto price = hlod_admission_fingerprint(this, director ? director->get_instance_asset_generation_for_renderer(this) : 0u);
    price.world = input.is_valid() ? uint64_t(input->get_instance_id()) : 0u;
    price.limit = hlod_route_limit_clamp(state);
    price.view = uint64_t(uint32_t(requested_view.x)) << 32 | uint32_t(requested_view.y);
    // The latch waits in publication attempts (one per frame the route is asked to draw), never in renderer frames: a brake
    // that draws nothing skips the renderer frame (gaussian_splat_renderer.cpp, the resident skip), so frame_counter stands
    // still while the latch repeats an empty brake, and a wait measured in it never ended (a world refused once stayed dark
    // for good). The engine's frame counters are not read here (one place measures frame pacing, #1084).
    // Review M2 / H1 (PR #1677 round 1): the hold comes before the backoff. It is no candidate attempt: the route's live bytes
    // fit G and the excess retires within the frame delay (after a re-pricing released its bundle, for one), so the frame draws
    // with what it holds and the latch is neither consulted nor changed; a hold restarted the backoff of the brake after it.
    const uint64_t growth = state.hlod_view_growth_bytes;
    state.hlod_view_growth_bytes = 0;
    const uint64_t live_now = state.hlod_route_ledger.live_bytes();
    // A replacement waits beside the accepted bundle: the two were priced together (the transition's 5 % included).
    const bool replacing = state.hlod_pending_candidate.holds_accepted() && state.hlod_pending_candidate.pool_reserve_g == g;
    // A view the root does not fit beside gains nothing from a re-pricing, and another view draws from this pool: the view is
    // refused by name (prepare_hlod_frame) and the pool stays. A single view is re-priced as before (owner decision 17).
    const bool two_view_sizes = hlod_two_view_sizes(state);
    const bool hopeless_growth = owned_known && growth > 0 && state.hlod_streaming && two_view_sizes && !hlod_root_fits_beside(growth);
    state.hlod_view_growth_refused_frames += hopeless_growth ? 1u : 0u;
    const bool grows_over = owned_known && growth > 0 && state.hlod_streaming && !hopeless_growth && (live_now > g || growth > g - live_now);
    // A streamed bundle the scene or the settings moved away from is no hold: the attempt refreshes it, or waits with it.
    const bool over_by_retiring = owned_known && owned > g && !grows_over && live_now <= g && !replacing;
    state.hlod_frame_over_budget_held = over_by_retiring;
    if (over_by_retiring && !(state.hlod_streaming && state.has_hlod_prepared_bundle() &&
                                    hlod_prepared_contract_change().action != gs_hlod_bundle::ContractChangeAction::ROWS_ONLY)) {
        ++state.hlod_frame_over_budget_frames;
        ++state.hlod_frame_over_budget_held_frames;
        state.hlod_reason = "hlod_frame_over_budget";
        return hlod_emergency_brake(BrakeCause::FRAME_OVER_BUDGET, r_reason, true, true);
    }
    bool retried = false;
    auto &series = state.hlod_brake_retry;
    switch (series.decide(price, attempt_now)) {
        case gs_hlod_route_policy::Decision::WAIT:
            // The same brake again, without a new candidate attempt.
            ++state.hlod_brake_retry_skipped_frames;
            return hlod_emergency_brake(BrakeCause(series.cause()), r_reason, state.hlod_last_brake_allow_hold, state.hlod_last_brake_allow_objects_only);
        case gs_hlod_route_policy::Decision::RETRY:
            ++state.hlod_brake_retry_attempts;
            retried = true;
            break;
        case gs_hlod_route_policy::Decision::TRY:
            break;
    }
    const uint64_t brakes_before = state.hlod_emergency_brake_frames;
    const auto latch = [&](Outcome p_result) {
        // Review S1 (PR #1677): a candidate attempt of a brake series is a retry after the backoff or an attempt that braked,
        // a latch key change included (it resets the streak without a retry); counted here, not inferred from the streak.
        if (retried || state.hlod_emergency_brake_frames != brakes_before) { ++state.hlod_brake_candidate_attempts; }
        if (state.hlod_emergency_brake_frames == brakes_before) {
            state.hlod_brake_retry.admitted(); // No brake this attempt: the series ends.
            return p_result;
        }
        // PR-11a-3c4 (C-B3): a re-pricing that brakes also releases the tile grid (#1619 pattern): a grid a refused larger view
        // left standing would otherwise keep the route over G, and an empty brake runs no view that could shrink it; released,
        // the next view provisions a grid of its own size, priced against G.
        // Review M2 (PR #1677 round 1): only a grid of another size than the view the frame asks for. The view's own grid is
        // provisioned again at once (and, released, re-priced at the safe 48 B/px with nothing measured), so releasing it
        // gained nothing and kept the route from drawing even its objects. An empty brake (no objects either) runs no view that
        // would provision it again: there the grid is released too, so that a smaller next view has room for its own grid and
        // pool (owner decision 17, 2026-12-12; streaming-gpu-ci Streamed HLOD Resize Views 4b; the latch key is the requested
        // view size, not the grid).
        const bool empty_brake = state.hlod_emergency_brake_action == String(gs_hlod_route_exit::brake_action_name(gs_hlod_route_exit::BrakeAction::EMPTY));
        // A grid already released (0, 0) is not released, nor counted, again.
        const Vector2i grid = tile_renderer_state.renderer.is_valid() ? tile_renderer_state.renderer->get_provisioned_viewport() : Vector2i();
        // Not the grid of the one view that is drawn, when the coarsest level fits beside it: the budget was taken for that, and a
        // released grid and its scratch are priced higher than they were, so nothing would fit any more (#1928).
        const bool keeps_grid = empty_brake && !two_view_sizes && grid == state.hlod_view_extent.drawn && grid == state.hlod_view_extent.allocated &&
                state.hlod_frame_over_budget_growth_bytes == 0 && hlod_matching_admission(state, g) && hlod_root_fits_beside(0u);
        if (state.hlod_frame_over_budget_repricing && grid != Vector2i() && !keeps_grid && (empty_brake || grid != state.hlod_view_extent.drawn)) {
            // Only a matching admission can refine a provisional pool after the old grid retires.
            // Otherwise release the projection too, so the first pool gets the full grid budget.
            const bool admitted = hlod_matching_admission(state, g);
            tile_renderer_state.renderer->release_hlod_route_grid(admitted && grid != state.hlod_view_extent.drawn &&
                    !pipeline_features_effective.enable_packed_stage_data);
            hlod_leave_view_grid(); // A larger grid is only ever reused, never allocated.
            ++state.hlod_repriced_grid_releases;
        }
        state.hlod_brake_retry.refused(price, uint32_t(state.hlod_last_brake_cause), attempt_now, gs_hlod_route_policy::BRAKE_BACKOFF);
        return p_result;
    };
    // PR-11a-3c4 (C-B3): the route's own bytes over G at publication. Neither held nor braked here (a brake would leave the grid of
    // a refused larger view standing for good): the prepared bundle no longer fits (memory_fit) and its pool is priced against
    // G minus all the route's bytes, retiring ones included (K2). Only when that does not suffice does the attempt brake.
    // Plan section 2.4 (resize growth): a streamed view refused because its larger grid does not fit next to the pool puts
    // the route over G by its own bytes as well (the grid it needs). Re-priced like it: the pool shrinks first, inside G, and
    // the view's grid is allocated after it (prepare_hlod_frame), never next to the old pool over G.
    if (owned_known && (owned > g || grows_over) && !replacing && !over_by_retiring) {
        ++state.hlod_frame_over_budget_frames;
        ++state.hlod_frame_over_budget_repriced_frames;
        state.hlod_view_growth_repriced_frames += grows_over ? 1u : 0u;
        state.hlod_frame_over_budget_repricing = true;
        state.hlod_frame_over_budget_growth_bytes = grows_over ? growth : 0u;
    }
    // #1716: a pool built in this attempt leaves the requested view its room, whether or not a view was refused before it: the
    // attempts after a re-pricing released its bundle priced the pool without that need, the view was refused again beside the
    // new pool, and the two took turns for good.
    if (owned_known && hlod_route_streams(state, g)) {
        // Of two sizes, the one the root does not fit beside does not take the pool from the other. When neither fits, the view
        // is refused by calculation below.
        uint64_t all = 0, fitting = 0;
        bool any_fits = false;
        const Vector2i sizes[] = { state.hlod_view_extent.allocated, state.hlod_largest_view_size, state.hlod_largest_view_size_before };
        for (int i = 0; i < 3; ++i) {
            const Vector2i size = sizes[i];
            const uint64_t need = hlod_view_need(state, tile_renderer_state.renderer, subsystem_state.output_compositor.ptr(),
                    get_device_state().rd, size, i == 2);
            all = MAX(all, need);
            if (two_view_sizes && size != Vector2i() && hlod_root_fits_beside(need)) {
                any_fits = true;
                fitting = MAX(fitting, need);
            }
        }
        // A live scaled frame binds the old grid. The native grid will
        // undergo its own full admission again on every following frame.
        state.hlod_attempt_view_need_bytes = state.hlod_resize.raster != Vector2i() ? 0u : (any_fits ? fitting : all);
        // A pool that stands and lacks pages is asked again only when room came free, not in every frame (#1900, #1903). What is kept for
        // the order of transparent objects is not free, also while no such object is in view, and a pool that has to give way is not asked.
        const auto &order = state.hlod_transparent_order;
        if (state.hlod_streaming && !state.hlod_frame_over_budget_repricing && !state.hlod_repriced_refine_frame.is_set() &&
                state.hlod_pool_reserve_view_pixels != HLOD_POOL_PRICED_BESIDE && state.hlod_route_ledger.retiring_bytes() == 0 &&
                state.hlod_attempt_view_need_bytes == 0 && state.hlod_pool_reserve_g == g && order.yield_bytes == 0) {
            const uint64_t kept = order.reserve_bytes > order.live_bytes ? order.reserve_bytes - order.live_bytes : 0u;
            const uint64_t room = g - MIN(g, gs_hlod_budget::sat_add(owned, kept));
            if (state.hlod_pool_settled_room == UINT64_MAX) {
                state.hlod_pool_settled_room = room;
            } else if (state.hlod_cut_telemetry.valid && state.hlod_cut_telemetry.page_report.page_refused_groups != 0 &&
                    gs_hlod_budget::pool_room_grew(room, state.hlod_pool_settled_room, g)) {
                state.hlod_pool_reserve_view_pixels = HLOD_POOL_PRICED_BESIDE;
            }
        }
        // A smaller grid can fit without a brake. Once it is the only requested
        // size and the previous grid has retired, give its pool the same chance
        // to grow as one built after a brake. No repeated attempts while dragging.
        if (state.hlod_streaming && state.hlod_resize.raster == Vector2i() && !state.hlod_frame_over_budget_repricing && !two_view_sizes &&
                !state.hlod_repriced_refine_frame.is_set() && state.hlod_attempt_view_need_bytes == 0 &&
                state.hlod_route_ledger.retiring_bytes() == 0 && state.hlod_pool_reserve_g == g &&
                hlod_matching_admission(state, g) && state.hlod_pool_reserve_bytes != UINT64_MAX &&
                requested_view.x > 0 && requested_view.y > 0 &&
                (state.hlod_pool_reserve_view_pixels != HLOD_POOL_PRICED_BESIDE ||
                        (state.hlod_cut_telemetry.valid && state.hlod_cut_telemetry.page_report.page_refused_groups != 0)) &&
                uint64_t(requested_view.x) * uint64_t(requested_view.y) < state.hlod_pool_reserve_view_pixels) {
            // The size-change frame still protected the previous compositor
            // texture. Once unused, retire it before the new price is taken.
            // Reconcile immediately, and use the same device-delay check below
            // as for the grid. A failed measurement never authorizes a rebuild.
            OutputCompositor *compositor = subsystem_state.output_compositor.ptr();
            const uint32_t released = compositor ? compositor->release_unused_hlod_scratch(rd, state.hlod_requested_view_server_frame) : 0u;
            state.hlod_scratch_sizes_released += released;
            if (released == 0 || get_hlod_owned_byte_upper_bound(owned)) {
                if (state.hlod_repriced_reserve_g != g) {
                    state.hlod_repriced_reserve_g = g;
                    state.hlod_repriced_reserve_bytes = state.hlod_pool_reserve_bytes;
                }
                state.hlod_repriced_refine_frame = gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame());
                state.hlod_repriced_refine_wait = 0;
            }
        }
    }
    struct RepriceEnd {
        bool &flag;
        uint64_t &growth;
        uint64_t &need;
        ~RepriceEnd() {
            flag = false;
            growth = need = 0;
        }
    } reprice_end{ state.hlod_frame_over_budget_repricing, state.hlod_frame_over_budget_growth_bytes, state.hlod_attempt_view_need_bytes };
    // PR-11a-3b-1: a bundle whose identity or readiness changed under the publication is rebuilt once in the same frame,
    // instead of leaving the frame to the resident direct publisher (path (b)). A second change brakes (PR-11a-3b-2).
    // A re-pricing that fails brakes under the attempt's own cause (the latch releases the tile grid then).
    struct ViewRefusalTime {
        GaussianRenderFacadeState::ResourceState &state;
        const uint64_t refusals;
        const uint64_t start;
        ~ViewRefusalTime() {
            if (state.hlod_view_need_refusals == refusals) { return; }
            state.hlod_view_need_refusal_usec_last = OS::get_singleton()->get_ticks_usec() - start;
            state.hlod_view_need_refusal_usec_max = MAX(state.hlod_view_need_refusal_usec_max, state.hlod_view_need_refusal_usec_last);
            state.hlod_view_need_refusal_usec_total += state.hlod_view_need_refusal_usec_last;
        }
    } view_refusal_time{ state, state.hlod_view_need_refusals, OS::get_singleton()->get_ticks_usec() };
    bool retry = false;
    const uint64_t postponed = state.hlod_repriced_refines_postponed;
    const Outcome result = try_publish_hlod_resident_contract_attempt(r_reason, true, retry);
    if (!retry) { return latch(result); }
    state.hlod_same_frame_rebuilds += state.hlod_repriced_refines_postponed == postponed ? 1u : 0u;
    return latch(try_publish_hlod_resident_contract_attempt(r_reason, false, retry));
}

// #1933: uploads the next portion of the world that is to replace the drawn one. False when it cannot be shown whole beside the
// drawn world within the route's budget; it is then shown as a world that nobody prepared.
bool GaussianSplatRenderer::_upload_incoming_world() {
    auto &state = get_resource_state();
    auto &incoming = state.hlod_incoming;
    const gs_hlod_pack::PackedWorld &packed = *incoming.packed;
    RenderingDevice *rd = get_device_state().rd;
    if (!rd || !state.hlod_prepared_snapshot.is_valid() || state.hlod_objects_only || packed.params.quantized != g_quantization_config.per_chunk_quantization) {
        return false;
    }
    const uint64_t stride = packed.record_stride();
    // The splat objects lie behind the world, and may change while it loads: then the atlas is made again.
    const gs_hlod_bundle::InstanceRegion &region = state.hlod_instance_region;
    const uint64_t records = uint64_t(packed.records) + MAX(region.drawn_records(), uint64_t(region.reserved_records));
    if (incoming.atlas.owned_count != 0 && (incoming.atlas_records != records || incoming.atlas.device_id != rd->get_device_instance_id())) {
        release_hlod_bundle(incoming.atlas);
    }
    if (incoming.atlas.owned_count == 0) {
        const GaussianSplatHlodRuntimeData &data = **packed.data;
        const int max_splats = hlod_next_world_max_splats(data);
        if (admit_hlod_world(packed.data, max_splats).kind != gs_hlod_budget::WorldAdmission::WHOLE) { return false; }
        // Priced as the bundle that will take it over, beside everything that is there now: the drawn world stays until then.
        const DeviceVramLedger &ledger = hlod_route_ledger(state, rd);
        const uint32_t atlas_override = gs::settings::get_uint(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u);
        const uint64_t view_cap = get_hlod_view_splat_cap();
        const uint32_t capacity = MAX<uint32_t>(gs_hlod_bundle::splat_reserve(gs_hlod_bundle::reserve_need(data.leaf_count, max_splats, view_cap, region, true,
                                                        hlod_world_min_for(get_lod_enabled(), uint64_t(data.get_instance_id()))), view_cap), 1u);
        uint64_t sort_bytes = 0, live_bytes = 0;
        const SortBufferHandles sort = subsystem_state.sorting_pipeline.is_valid() ? subsystem_state.sorting_pipeline->get_buffer_handles() : SortBufferHandles();
        if (!sort.valid || (sort.capacity < capacity && !subsystem_state.sorting_pipeline->estimate_buffer_bytes(capacity, sort_bytes))) { return false; }
        const uint64_t bundle_bytes = hlod_bundle_bytes(data, true, packed.params.quantized, capacity, MAX<uint32_t>(state.hlod_instance_rows, 1u), region) -
                (packed.records + MAX(region.records, region.reserved_records) - records) * stride; // Hidden objects (#2048) stay behind.
        if (records * stride > ledger.atlas_limit(atlas_override) || !get_hlod_owned_byte_upper_bound(live_bytes) ||
                !ResidentAtlasBudget::hlod_candidate_fits(bundle_bytes, gs_hlod_budget::sat_add(live_bytes, sort_bytes), ledger.limit(),
                        hlod_owned_cap_for(false, ledger.limit()))) {
            return false;
        }
        RID atlas;
        if (!hlod_create_buffer(this, rd, incoming.atlas, atlas, records * stride)) { return false; }
        incoming.atlas.device_id = rd->get_device_instance_id();
        incoming.atlas_records = records;
        incoming.uploaded_records = 0;
    }
    const uint32_t count = MIN<uint32_t>(INCOMING_WORLD_UPLOAD_BYTES / stride, packed.records - incoming.uploaded_records);
    if (count != 0 && rd->buffer_update(incoming.atlas.owned[0], uint32_t(incoming.uploaded_records * stride), uint32_t(count * stride),
                              packed.record_bytes() + incoming.uploaded_records * stride) != OK) {
        return false;
    }
    incoming.uploaded_records += count;
    return true;
}

// The drawn world's own max_splats is no larger than its number of splats. What its node asked for is the cap of the view.
int GaussianSplatRenderer::hlod_next_world_max_splats(const GaussianSplatHlodRuntimeData &p_world) {
    return int(CLAMP(uint64_t(get_hlod_view_splat_cap()), uint64_t(1), MAX(uint64_t(p_world.leaf_count), uint64_t(1))));
}

bool GaussianSplatRenderer::would_show_world(const Ref<GaussianSplatHlodRuntimeData> &p_header) {
    if (p_header.is_null() || p_header->nodes.is_empty()) { return false; }
    return _run_contract_on_render_thread([this, p_header]() {
        // The coarsest cut: the root, or every leaf without LOD.
        const int max_splats = hlod_next_world_max_splats(**p_header);
        const uint64_t least = get_lod_enabled() ? uint64_t(p_header->nodes[0].topology.payload_count) : uint64_t(p_header->leaf_count);
        const auto wanted = p_header->is_paged() ? gs_hlod_budget::WorldAdmission::STREAM : gs_hlod_budget::WorldAdmission::WHOLE;
        return least <= uint64_t(max_splats) && admit_hlod_world(p_header, max_splats).kind == wanted ? OK : ERR_UNAVAILABLE;
    }, true) == OK;
}

// A pool with a known record count has a known projection layout. Price
// its actual outstanding allocations, including any layout switch.
static TileRenderer::RenderParams hlod_scratch_request(const PipelineFeatureSet &p_features, uint32_t p_capacity, uint32_t p_records,
        const gs_hlod_bundle::InstanceRegion &p_region) {
    TileRenderer::RenderParams params;
    params.total_gaussians = p_records;
    params.max_visible_splats = p_capacity;
    params.request_packed_stage_data = p_features.enable_packed_stage_data &&
            gs_hlod_bundle::packed_projection_indices_fit(p_records, p_capacity, p_region);
    params.request_tighter_bounds = p_features.enable_tighter_bounds;
    params.request_sh_amortization = p_features.enable_sh_amortization;
    params.sh_amortization_divisor = p_features.sh_amortization_divisor;
    return params;
}

static uint64_t hlod_stream_scratch_growth(const Ref<TileRenderer> &p_tile, const PipelineFeatureSet &p_features,
        uint32_t p_capacity, uint32_t p_records, const gs_hlod_bundle::InstanceRegion &p_region) {
    return p_tile->get_hlod_scratch_outstanding_bytes(hlod_scratch_request(p_features, p_capacity, p_records, p_region));
}

// #1683: price a paged world beside the one being drawn. A lower G may
// first require a small pool of the drawing world while its full pool retires.
bool GaussianSplatRenderer::_open_paged_stream(bool p_donor_root) {
    auto &state = get_resource_state();
    auto &incoming = state.hlod_incoming;
    const Ref<GaussianSplatHlodRuntimeData> world = p_donor_root ? state.hlod_snapshot : incoming.packed->data;
    RenderingDevice *rd = get_device_state().rd;
    auto *director = GaussianSplatSceneDirector::get_singleton();
    const Ref<TileRenderer> &tile = tile_renderer_state.renderer;
    const Ref<GPUSortingPipeline> &sorter = subsystem_state.sorting_pipeline;
    if (!director || tile.is_null() || sorter.is_null() || sorter->get_sort_resource_device() != rd) { return false; }
    const int max_splats = p_donor_root ? get_max_splats() : hlod_next_world_max_splats(**world);
    const auto admission = admit_hlod_world(world, max_splats, p_donor_root ? state.hlod_budget_g_setting_mb : -1);
    if (admission.kind != gs_hlod_budget::WorldAdmission::STREAM) { return false; }
    DeviceVramLedger &ledger = hlod_route_ledger(state, rd);
    const uint64_t current_g = ledger.limit();
    const bool lowering = p_donor_root || (admission.classes.g < current_g && hlod_can_reduce_paged_pool(state) && get_lod_enabled());
    if (lowering) {
        if (!p_donor_root) {
            MutexLock lock(incoming_world_mutex);
            if (incoming_world != incoming.packed) { return false; }
            incoming_handoff_world = hlod_handoff_world_id(**world);
            incoming.lower_g = admission.classes.g;
            if (!incoming.lower_since.is_set()) { incoming.lower_since = gs_hlod_route_clock::WallTime(OS::get_singleton()->get_ticks_usec()); }
        }
        if (state.hlod_snapshot != state.hlod_prepared_snapshot || state.hlod_streamer.is_null() ||
                !state.hlod_streamer->is_base_resident() || state.hlod_streamer->is_edit_staged() ||
                hlod_prepared_contract_change().action != gs_hlod_bundle::ContractChangeAction::ROWS_ONLY) { return false; }
    } else {
        incoming.lower_g = 0;
    }
    const GaussianSplatHlodRuntimeData &data = **world;
    const uint64_t limit = lowering ? admission.classes.g : current_g;
    GaussianRenderFacadeState::ResourceState::HlodPendingCandidate next;
    next.raw_asset_generation = director->get_instance_asset_generation_for_renderer(this);
    next.instance_generation = hlod_row_generation(director);
    next.instance_asset_generation = hlod_admitted_asset_generation(director);
    next.grading_generation = state.instance_grading_defaults_generation.load(std::memory_order_relaxed);
    next.quantized = g_quantization_config.per_chunk_quantization;
    next.position_bits = MIN(g_quantization_config.position_bits, GS_QUANTIZED_BITS_MAX);
    next.scale_bits = MIN(g_quantization_config.scale_bits, GS_QUANTIZED_BITS_MAX);
    next.quantize_scales = g_quantization_config.quantize_scales;
    // The splat objects of now lie behind the world. One that comes or goes later is changed in place once this pool draws.
    gs_hlod_bundle::Rows &rows = next.row_data;
    hlod_build_admitted_rows(director, rows.instances, rows.grading, rows.asset_ids, next.row_keys);
    if (rows.count() == 0 || rows.asset_ids[gs_hlod_bundle::WORLD_ROW] != gs_hlod_bundle::WORLD_ASSET_ID) { return false; }
    LocalVector<InstanceAssetRegistration> registered;
    if (rows.count() > 1) { hlod_collect_admitted_assets(director, registered); }
    HlodInstancePayload payload;
    String pack_reason;
    if (!hlod_pack_instance_assets(registered, rows, uint32_t(data.nodes.size()), next.quantized,
                object_detail_budget(this, uint64_t(data.get_instance_id()), next.quantized), payload, pack_reason) ||
            gs_hlod_bundle::rows_refusal(rows, uint64_t(data.nodes.size()), payload.region) != nullptr) {
        return false;
    }
    gs_hlod_bundle::InstanceRegion &region = payload.region;
    const uint64_t view_cap = get_hlod_view_splat_cap();
    const uint32_t capacity = MAX<uint32_t>(gs_hlod_bundle::splat_reserve(gs_hlod_bundle::reserve_need(data.leaf_count, max_splats, view_cap, region, true,
                                                    hlod_world_min_for(get_lod_enabled(), uint64_t(data.get_instance_id()))), view_cap), 1u);
    if (lowering && admission.classes.inputs.splat_reserve != capacity) { return false; }
    SortBufferHandles sort = sorter->get_buffer_handles();
    if ((!sort.valid || sort.capacity < capacity) && (!hlod_sort_growth_fits(capacity) || !rebuild_gpu_sorter_beside(capacity, "hlod next world"))) { return false; }
    uint64_t live_bytes = 0;
    if (!get_hlod_owned_byte_upper_bound(live_bytes)) { return false; }
    HlodNodeStreamer::Config config = hlod_stream_config();
    HlodPagePrice price;
    price.region_records = region.records;
    price.record_stride = next.quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
    price.page_splats = config.page_splats;
    price.node_pages = hlod_world_pages(data, config.page_splats);
    price.root_pages = MAX<uint64_t>((uint64_t(data.nodes[0].topology.payload_count) + config.page_splats - 1u) / config.page_splats, 1u);
    price.fixed_bytes = hlod_bundle_bytes(data, true, next.quantized, capacity, rows.count(), region, 1) - price.record_stride -
            (hlod_page_table_bytes(data, 1) + hlod_page_owner_bytes(1));
    price.owned_cap = hlod_owned_cap_for(true, limit);
    TileRenderer::get_hlod_scratch_reservation(capacity, price.scratch_fixed, price.scratch_per_record);
    price.scratch_fixed = tile->get_hlod_scratch_fixed_growth_bytes(capacity, TileRenderer::hlod_scratch_packs(pipeline_features_effective.enable_packed_stage_data,
                                                                                         price.root_pages * config.page_splats + region.records));
    price.page_bookkeeping_bytes = (uint64_t(hlod_max_pages_per_node(data)) + 1u) * sizeof(uint32_t);
    price.tail_percent = gs::settings::get_uint(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/hlod/object_tail_reservation_percent", 10u);
    const uint32_t atlas_override = gs::settings::get_uint(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u);
    next.pool_reserve = gs_hlod_budget::frame_class_reserve(admission.classes, gs_hlod_budget::sat_mul(region.records, price.record_stride), price.record_stride,
            config.page_splats, price.page_bookkeeping_bytes, 0u, price.root_pages);
    next.pool_reserve_g = current_g; // Remains the active G until the checked transfer.
    const auto atlas = hlod_streamed_atlas_limit(rd->get_device_memory_budget(), limit, atlas_override, tile, capacity, ledger.max_buffer_bytes(), next.pool_reserve);
    if (atlas.bound == DeviceVramLedger::StreamedAtlasBound::NO_LEDGER_SHARE) { return false; }
    // The drawn world keeps its pool, and what the frame of the new one still has to allocate keeps its room.
    const uint64_t outstanding = hlod_outstanding_frame_class(state, limit, &admission.classes);
    const uint64_t page_limit = limit - MIN(limit, outstanding);
    // A restart is still the same exchange. Room can have come free while the
    // discarded atlas retired (e.g. record storage shrank). Keep the agreed draw
    // handoff, rechecking both RIDs and capacity before crediting their bytes.
    bool restart_handoff = false;
    {
        MutexLock lock(incoming_world_mutex);
        restart_handoff = incoming_world == state.hlod_incoming.packed && incoming_handoff_world == hlod_handoff_world_id(data);
    }
    // A lower G does not imply shared outputs. Try the whole candidate
    // first, including its own draw buffers, even when the capacities differ.
    const bool bridge = p_donor_root || (lowering && incoming.donor_started && capacity == state.hlod_relative_capacity);
    uint64_t pages = (bridge || (!lowering && restart_handoff)) ? 0u : price.pages(page_limit, atlas.bytes, live_bytes, region.reserved_records);
    if (lowering && pages < price.root_pages) {
        if (!p_donor_root) {
            if (state.hlod_route_ledger.retiring_bytes() != 0) { return true; }
            const uint64_t drawn_root = hlod_coarsest_pages(state, **state.hlod_snapshot) * state.hlod_streamer->get_residency().config().page_splats;
            if (state.hlod_stream_atlas_records > drawn_root) {
                if (incoming.donor_started || state.hlod_reduction.started) { return false; }
                return _open_paged_stream(true);
            }
            // Until commit A still draws. Never shrink its projection to B's
            // smaller capacity, even when B has independent output buffers.
            if (live_bytes > current_g || !tile->shrink_hlod_projection(MAX(capacity, state.hlod_relative_capacity), current_g - live_bytes) ||
                    !get_hlod_owned_byte_upper_bound(live_bytes)) { return false; }
            if (state.hlod_route_ledger.retiring_bytes() != 0) { return true; }
        }
        const uint64_t records = price.root_pages * config.page_splats + region.records;
        if (records > UINT32_MAX) { return false; }
        price.scratch_fixed = hlod_stream_scratch_growth(tile, pipeline_features_effective, capacity, uint32_t(records), region);
        if (price.scratch_fixed == UINT64_MAX) { return false; }
        price.tail_percent = 0; // A bridge holds only the mandatory pages and existing objects.
        region.reserved_records = 0;
        if (!bridge && price.pages(page_limit, atlas.bytes, live_bytes, region.reserved_records) >= price.root_pages) {
            pages = price.root_pages;
        }
    }
    HlodDrawHandoff handoff;
    if (pages < price.root_pages) {
        // Only the atlas and its tables are populated while the old world draws. If a
        // second pair of draw outputs crowds out even the root, reuse the existing pair
        // at submission. Price the complete bundle against its own cap as before.
        if (admission.classes.g != limit) { return false; }
        if (!p_donor_root) {
            MutexLock lock(incoming_world_mutex);
            if (incoming_world == state.hlod_incoming.packed) { incoming_handoff_world = hlod_handoff_world_id(data); }
        }
        if (!handoff.prepare(state.hlod_relative, rd, capacity) || handoff.bytes > live_bytes) {
            return false;
        }
        pages = price.pages(page_limit, atlas.bytes, live_bytes - handoff.bytes, region.reserved_records);
        next.borrows_outputs = true;
    }
    if (pages < price.root_pages || pages * config.page_splats > UINT32_MAX) { return false; }
    if (lowering && next.borrows_outputs) { pages = price.root_pages; }
    next.stream_records = uint32_t(pages * config.page_splats);
    const uint64_t bytes = hlod_bundle_bytes(data, true, next.quantized, capacity, rows.count(), region, next.stream_records);
    ledger.observe_device_bytes(live_bytes);
    DeviceVramLedger::ScopedReservation reservation(ledger, DeviceVramLedger::POOL);
    if (bytes < handoff.bytes || !reservation.acquire(bytes - handoff.bytes)) { return false; }
    config.atlas_pages = uint32_t(pages);
    config.quantized = next.quantized;
    config.position_bits = next.position_bits;
    config.scale_bits = next.scale_bits;
    // A region refresh may replace the drawing bundle before the upload completes.
    // Carry only the byte credit across this build. Revalidate the owner at release.
    if (!p_donor_root) {
        handoff.refs = RID();
        handoff.entries = RID();
    }
    if (!hlod_build_bundle(this, rd, HlodWorld::of(world), true, next.quantized, capacity, next.position_bits, next.scale_bits, rows, payload,
                next.relative, true, next.stream_records, nullptr, next.borrows_outputs ? &handoff : nullptr) ||
            !hlod_start_streamer(world, config, uint64_t(world->get_instance_id()), rd->get_device_instance_id(), next.page_store, next.streamer)) {
        hlod_release_candidate(this, next);
        return false;
    }
    next.active = next.streaming = true;
    next.stream_atlas_bytes = atlas.bytes;
    next.stream_atlas_bound = uint8_t(atlas.bound);
    // It is priced beside the world that goes. If it lacks pages, it may grow into that room afterwards.
    next.pool_pixels = pages < price.node_pages ? HLOD_POOL_PRICED_BESIDE : admission.classes.inputs.view_pixels;
    next.snapshot = world;
    next.device_id = rd->get_device_instance_id();
    next.rows = rows.count();
    next.region = region;
    next.relative_capacity = next.sort_capacity = capacity;
    next.start_usec = gs_hlod_route_clock::WallTime(OS::get_singleton()->get_ticks_usec());
    next.rebuild_reason = "next_world";
    next.owner_key = state.hlod_owner_key;
    if (lowering && pages < price.node_pages) { next.refine_reserve = next.pool_reserve; }
    if (p_donor_root) {
        next.donor_root = next.bridge_root = true;
        next.rebuild_reason = "lower_budget_root";
        if (incoming.lower_g) { incoming.donor_started = true; }
        else { state.hlod_reduction.started = true; }
        state.hlod_pending_candidate = std::move(next);
    } else {
        incoming.stream = std::move(next);
    }
    return true;
}

bool GaussianSplatRenderer::_is_incoming_stream_current() const {
    const auto &state = get_resource_state();
    const auto &stream = state.hlod_incoming.stream;
    RenderingDevice *rd = get_device_state().rd;
    return stream.active && rd && stream.device_id == rd->get_device_instance_id() && stream.pool_reserve_g == hlod_route_limit_of(state, rd) &&
            stream.snapshot.is_valid() && object_detail_current(this, stream.region, uint64_t(stream.snapshot->get_instance_id()), stream.quantized) &&
            hlod_settings_current(state, stream.grading_generation, state.hlod_owner_key, stream.quantized, stream.position_bits, stream.scale_bits, stream.quantize_scales);
}

// A rebuild must withdraw READY before the candidate or its draw-output donor disappears.
void GaussianSplatRenderer::_restart_incoming_stream() {
    auto &incoming = get_resource_state().hlod_incoming;
    {
        MutexLock lock(incoming_world_mutex);
        if (incoming_world && incoming_world == incoming.packed) { incoming_world_state = IncomingWorldState::LOADING; }
    }
    incoming.stream_complete = false;
    hlod_release_candidate(this, incoming.stream);
    incoming.views = gs_hlod_runtime::ViewSet();
    incoming.seen.clear();
}

// Called before either submission path changes the installed world. The old streamer and both
// output owners survive every rejection, including a refused upload whose candidate is gone.
bool GaussianSplatRenderer::_handoff_incoming_draw_outputs(const Ref<GaussianSplatHlodRuntimeData> &p_target, uint64_t p_owner,
        const gs_hlod_budget::WorldDecision &p_admission) {
    auto &state = get_resource_state();
    auto &incoming = state.hlod_incoming;
    auto &next = incoming.stream;
    if (p_target.is_null()) { return true; } // A world leaving the scene withdraws its submission.
    if (!next.borrows_outputs && !incoming.lower_g) {
        // G can change between READY and the node's submission. A pool
        // prepared under the former limit cannot be committed under a
        // smaller one, even if it owns both draw outputs.
        if (next.active && next.snapshot.is_valid() && hlod_handoff_world_id(**next.snapshot) == hlod_handoff_world_id(**p_target) &&
                p_admission.classes.g < next.pool_reserve_g) { return false; }
        MutexLock lock(incoming_world_mutex);
        return incoming_handoff_world != hlod_handoff_world_id(**p_target) ||
                (incoming_refused_pool_g != 0 && p_admission.classes.g >= incoming_refused_pool_g);
    }
    RenderingDevice *rd = get_device_state().rd;
    HlodDrawHandoff handoff;
    auto &output = next.relative;
    uint64_t owned = 0;
    const uint64_t target_g = incoming.lower_g ? incoming.lower_g : next.pool_reserve_g;
    if (!incoming.stream_complete || !incoming.packed || p_target != incoming.packed->data ||
            next.snapshot != p_target || !p_target->is_current() || p_owner != next.owner_key || p_owner != state.hlod_owner_key ||
            p_admission.kind != gs_hlod_budget::WorldAdmission::STREAM || p_admission.classes.g != target_g ||
            !_is_incoming_stream_current() || !next.streaming || !next.page_store || next.streamer.is_null() ||
            !next.streamer->is_active() || !next.streamer->is_base_resident() || next.streamer->get_data() != p_target ||
            state.hlod_objects_only || state.hlod_pending_candidate.active ||
            next.instance_asset_generation != state.hlod_instance_asset_generation || next.rows != state.hlod_instance_rows ||
            hlod_prepared_contract_change().action != gs_hlod_bundle::ContractChangeAction::ROWS_ONLY ||
            !get_hlod_owned_byte_upper_bound(owned) || owned > target_g ||
            output.generation != uint64_t(p_target->get_instance_id()) || output.device_id != next.device_id ||
            output.quantized != next.quantized || output.buffers.max_visible_splats != next.relative_capacity ||
            output.owned_count != uint32_t((next.borrows_outputs ? 13 : 15) + int(next.quantized))) { return false; }
    if (next.borrows_outputs) {
        if (next.relative_capacity != state.hlod_relative_capacity || !handoff.prepare(state.hlod_relative, rd, next.relative_capacity) ||
                output.buffers.splat_ref_buffer.is_valid() || output.buffers.hlod_draw_entry_buffer.is_valid()) { return false; }
    } else if (!handoff.prepare(output, rd, next.relative_capacity)) {
        return false;
    }
    for (uint32_t i = 0; i < output.owned_count; ++i) {
        if (get_resource_owner(output.owned[i], nullptr) != rd || !rd->buffer_is_valid(output.owned[i])) { return false; }
    }
    if (incoming.lower_g) {
        const auto &tile = tile_renderer_state.renderer;
        const SortBufferHandles sort = subsystem_state.sorting_pipeline->get_buffer_handles();
        if (tile.is_null() || !sort.valid || sort.capacity < next.relative_capacity || p_admission.classes.inputs.splat_reserve != next.relative_capacity ||
                gs_hlod_budget::sat_add(hlod_outstanding_frame_class(state, target_g, &p_admission.classes),
                        hlod_stream_scratch_growth(tile, pipeline_features_effective, next.relative_capacity, output.buffers.atlas_gaussian_count, next.region)) > target_g - owned) {
            return false;
        }
    }
    MutexLock lock(incoming_world_mutex);
    if (incoming_world_state != IncomingWorldState::READY || incoming_world != incoming.packed ||
            incoming_handoff_world != hlod_handoff_world_id(**p_target)) { return false; }
    if (next.borrows_outputs) {
        output.buffers.splat_ref_buffer = handoff.refs;
        output.buffers.hlod_draw_entry_buffer = handoff.entries;
        handoff.commit(state.hlod_relative, output);
        next.borrows_outputs = false;
    }
    next.pool_reserve_g = target_g;
    incoming_handoff_world = 0;
    return true;
}

bool GaussianSplatRenderer::_advance_incoming_stream() {
    auto &state = get_resource_state();
    auto &incoming = state.hlod_incoming;
    RenderingDevice *rd = get_device_state().rd;
    // A lower G may already be waiting for a replacement pool of the
    // drawing world. Protect the incoming target before any early return:
    // even a failed donor goes through REFUSED and the node's submission.
    if (!incoming.lower_g && state.hlod_reduction.target) {
        MutexLock lock(incoming_world_mutex);
        if (incoming_world != incoming.packed) { return false; }
        incoming_handoff_world = hlod_handoff_world_id(**incoming.packed->data);
        incoming.lower_g = state.hlod_reduction.target;
        incoming.lower_since = state.hlod_reduction.since;
    }
    if (!rd || !state.hlod_prepared_snapshot.is_valid() || state.hlod_objects_only) { return false; }
    if (incoming.lower_since.is_set() && !incoming.root_usec.is_set() &&
            gs_hlod_route_clock::WallTime(OS::get_singleton()->get_ticks_usec()).since(incoming.lower_since) >= INCOMING_WORLD_MAX_WAIT_USEC) {
        return false;
    }
    if (!_is_incoming_stream_current()) {
        // The first request, or the settings changed, or it had to give way. The longest wait counts from its first coarsest level.
        _restart_incoming_stream();
        // The drawn world is being rebuilt beside itself (a splat object came, say): this one comes after it.
        auto &pending = state.hlod_pending_candidate;
        // Its data cannot be read: this world does not wait for it, whichever change asked for that pool.
        if (pending.active && pending.streamer.is_valid() && pending.streamer->base_failed()) {
            hlod_drop_pending_candidate(this, true);
            return false;
        }
        return pending.active || _open_paged_stream(false);
    }
    HlodNodeStreamer &streamer = **incoming.stream.streamer;
    if (!streamer.is_active()) { return false; }
    if (streamer.base_failed()) {
        // A broken root must take the regular submission/error path, as if applied at
        // once. Exhausted transient retries and failed uploads are not content errors.
        const auto failures = streamer.get_residency().stats();
        if (streamer.root_failed() && failures.last_permanent_failure_node == 0 &&
                failures.failed_permanent_total && !failures.last_permanent_failure_retry_exhausted &&
                failures.failed_total == failures.failed_permanent_total + failures.failed_retry_later_total) {
            MutexLock lock(incoming_world_mutex);
            if (incoming_world == incoming.packed) { incoming_handoff_world = 0; }
        }
        return false;
    }
    const HlodNodeStreamer::Buffers buffers = hlod_stream_buffers(incoming.stream.relative);
    if (streamer.is_base_resident()) {
        streamer.begin_frame(rd, &buffers);
    } else if (!streamer.poll_root(rd, buffers)) {
        return true;
    }
    const gs_hlod_route_clock::WallTime now(OS::get_singleton()->get_ticks_usec());
    if (!incoming.root_usec.is_set()) { incoming.root_usec = now; }
    bool complete = !incoming.seen.is_empty();
    for (const auto &view : incoming.seen) { complete = complete && view.complete; }
    incoming.seen.clear();
    incoming.stream_complete = complete || now.since(incoming.root_usec) >= INCOMING_WORLD_MAX_WAIT_USEC;
    return true;
}

// Loads what a view of the drawn world would show of the next one. p_drawn and p_spec are what the drawn world's cut was made with.
void GaussianSplatRenderer::_load_incoming_view(uint64_t p_view_key, const gs_hlod_runtime::SelectionSnapshot &p_drawn, const gs_hlod_runtime::ViewSpec &p_spec) {
    using ViewSet = gs_hlod_runtime::ViewSet;
    auto &state = get_resource_state();
    auto &incoming = state.hlod_incoming;
    auto &stream = incoming.stream;
    if (!stream.active || !stream.streamer->is_active() || !stream.streamer->is_base_resident()) { return; }
    GaussianRenderFacadeState::ResourceState::HlodIncomingWorld::View seen;
    seen.key = p_view_key;
    gs_hlod_runtime::SelectionSnapshot snapshot = p_drawn;
    gs_hlod_runtime::ViewSpec spec = p_spec;
    spec.view_key = p_view_key;
    spec.page_splats = HlodNodeStreamer::Config::DEFAULT_PAGE_SPLATS;
    spec.page_budget = stream.stream_records / spec.page_splats;
    spec.page_generation = state.hlod_bundle_builds + 1u; // As it will be when this pool draws.
    spec.page_frame = state.hlod_requested_view_server_frame;
    spec.fade_frames = 0; // Nothing of it is drawn yet that it could fade from.
    snapshot.hierarchy_revision = stream.snapshot->source_revision;
    snapshot.budget.physical_bytes = state.device_vram_ledger.headroom();
    gs_hlod_runtime::SnapshotAsset &asset = snapshot.assets.write[0];
    asset.data = stream.streamer->get_data();
    asset.bake_rule_revision = 0;
    asset.resident = stream.streamer->resident_mask();
    asset.payload_bytes = stream.streamer->admission_workspace_bytes();
    snapshot.instances.write[0].caps = spec.caps;
    snapshot.views.resize(1);
    snapshot.views.write[0] = spec;
    // One of several views is an owner of what it asks for. Its cut is made for real, and registered, once this pool draws.
    if (stream.streamer->register_view(p_view_key, gs_hlod_runtime::CutRequest())) {
        ViewSet::ViewResult view;
        for (int attempt = 0; attempt < 2; ++attempt) {
            const ViewSet::AdmitStatus admitted = incoming.views.admit_view(snapshot, spec).status;
            if (admitted != ViewSet::ADMITTED && admitted != ViewSet::REFUSED_DUPLICATE) { break; }
            incoming.views.select(snapshot);
            uint32_t count = 0;
            const ViewSet::ViewResult *results = incoming.views.results(count);
            for (uint32_t i = 0; i < count; ++i) {
                if (results[i].view_key == p_view_key) { view = results[i]; }
            }
            if (!view.reservation_exceeded) { break; }
            incoming.views.remove_view(p_view_key);
        }
        if (view.view_key == p_view_key && !view.reservation_exceeded) {
            uint32_t desired_count = 0, drawn_count = 0;
            const gs_hlod_runtime::DesiredRecord *desired = incoming.views.desired(p_view_key, desired_count);
            const gs_hlod_runtime::DrawRecord *drawn = incoming.views.drawn(p_view_key, drawn_count);
            stream.streamer->update(get_device_state().rd, hlod_stream_buffers(stream.relative), desired, desired_count, drawn, drawn_count, p_view_key);
            seen.complete = view.readiness == ViewSet::READY && view.desired_count == 0;
        }
    }
    incoming.seen.push_back(seen);
}

// The world that was submitted takes over what it loaded beside the one before it, which the submission released.
void GaussianSplatRenderer::_commit_incoming_stream() {
    auto &state = get_resource_state();
    auto &stream = state.hlod_incoming.stream;
    if (!stream.borrows_outputs && _is_incoming_stream_current() && stream.snapshot->is_current() && stream.streamer->is_active() && stream.streamer->is_base_resident() &&
            state.hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM && hlod_world_route_available()) {
        GaussianRenderFacadeState::ResourceState::HlodPendingCandidate candidate = std::move(stream);
        stream = GaussianRenderFacadeState::ResourceState::HlodPendingCandidate();
        candidate.owner_key = state.hlod_owner_key;
        commit_hlod_candidate(candidate);
        if (state.hlod_incoming.lower_g) { state.hlod_pool_budget_lowered = true; }
        hlod_note_root_pool(state, **state.hlod_prepared_snapshot, candidate.quantized, candidate.relative_capacity, candidate.rows, candidate.region);
    }
    _drop_incoming_world();
}

void GaussianSplatRenderer::_advance_incoming_world() {
    auto &incoming = get_resource_state().hlod_incoming;
    std::shared_ptr<const gs_hlod_pack::PackedWorld> wanted;
    {
        MutexLock lock(incoming_world_mutex);
        wanted = incoming_world;
    }
    if (incoming.packed != wanted) {
        if (incoming.donor_started && get_resource_state().hlod_pending_candidate.donor_root) { hlod_drop_pending_candidate(this, false); }
        hlod_release_candidate(this, incoming.stream);
        release_hlod_bundle(incoming.atlas);
        incoming = GaussianRenderFacadeState::ResourceState::HlodIncomingWorld();
        incoming.packed = wanted;
    }
    if (!wanted || incoming.is_complete()) { return; }
    if (!(wanted->data->is_paged() ? _advance_incoming_stream() : _upload_incoming_world())) {
        _refuse_incoming_world();
    } else if (incoming.is_complete()) {
        MutexLock lock(incoming_world_mutex);
        if (incoming_world == wanted) { incoming_world_state = IncomingWorldState::READY; }
    }
}

void GaussianSplatRenderer::_drop_incoming_world(IncomingWorldState p_state) {
    auto &incoming = get_resource_state().hlod_incoming;
    if (!incoming.packed) { return; }
    // A view can reclaim an allocated pool even while its root is loading.
    // Its buffers retire against the old limit regardless of root readiness.
    const uint64_t refused_g = p_state == IncomingWorldState::REFUSED && incoming.stream.active &&
                    !incoming.stream.borrows_outputs && !incoming.lower_g
            ? incoming.stream.pool_reserve_g : 0u;
    if (incoming.donor_started && get_resource_state().hlod_pending_candidate.donor_root) { hlod_drop_pending_candidate(this, false); }
    hlod_release_candidate(this, incoming.stream);
    release_hlod_bundle(incoming.atlas);
    {
        MutexLock lock(incoming_world_mutex);
        if (incoming_world == incoming.packed) {
            if (refused_g && !incoming_handoff_world) {
                incoming_handoff_world = hlod_handoff_world_id(**incoming.packed->data);
                incoming_refused_pool_g = refused_g;
            }
            incoming_world.reset();
            incoming_world_state = p_state;
        }
    }
    incoming = GaussianRenderFacadeState::ResourceState::HlodIncomingWorld();
}

void GaussianSplatRenderer::set_incoming_world(const std::shared_ptr<const gs_hlod_pack::PackedWorld> &p_world) {
    {
        MutexLock lock(incoming_world_mutex);
        incoming_handoff_world = 0;
        incoming_refused_pool_g = 0;
        if (!p_world && !incoming_world) {
            incoming_world_state = IncomingWorldState::NONE;
            return;
        }
        incoming_world = p_world;
        incoming_world_state = p_world ? IncomingWorldState::LOADING : IncomingWorldState::NONE;
    }
    request_incoming_world_upload();
}

GaussianSplatRenderer::IncomingWorldState GaussianSplatRenderer::get_incoming_world_state() const {
    MutexLock lock(incoming_world_mutex);
    return incoming_world_state;
}

// Not waited for. The renderer outlives the call: its destructor waits for the render thread, which takes its calls in their order.
void GaussianSplatRenderer::request_incoming_world_upload() {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (!rs || rs->is_on_render_thread()) {
        _advance_incoming_world();
    } else {
        rs->call_on_render_thread(callable_mp(this, &GaussianSplatRenderer::_advance_incoming_world));
    }
}

// Replaces the prepared bundle (a kept one included) with a complete candidate.
void GaussianSplatRenderer::commit_hlod_candidate(ResourceState::HlodPendingCandidate &p_candidate) {
    auto &state = get_resource_state();
    auto *director = GaussianSplatSceneDirector::get_singleton();
    HlodDrawHandoff handoff;
    if (p_candidate.borrows_outputs && handoff.prepare(state.hlod_relative, get_device_state().rd, p_candidate.relative_capacity)) {
        handoff.commit(state.hlod_relative, p_candidate.relative);
    }
    release_hlod_resources(); // Also drops a pending candidate: p_candidate is never the state's own.
    if (!p_candidate.rebuild_reason.is_empty()) { state.hlod_pending_rebuild_reason = p_candidate.rebuild_reason; }
    state.hlod_resize.retry = {};
    state.hlod_resize.release_first = Vector2i();
    state.hlod_transparent_order.pool_replaced();
    state.hlod_relative = p_candidate.relative;
    p_candidate.relative = GaussianRenderFacadeState::HlodBundle();
    state.hlod_streaming = p_candidate.streaming;
    state.hlod_stream_atlas_records = p_candidate.stream_records;
    state.hlod_pool_reserve_bytes = p_candidate.pool_reserve;
    if (!p_candidate.refinement) {
        state.hlod_pool_budget_lowered = state.hlod_pool_reserve_g > p_candidate.pool_reserve_g && p_candidate.snapshot.is_valid() &&
                state.hlod_committed_world == uint64_t(p_candidate.snapshot->get_instance_id());
    }
    state.hlod_pool_reserve_g = p_candidate.pool_reserve_g;
    state.hlod_pool_reserve_view_pixels = p_candidate.pool_pixels;
    state.hlod_pool_settled_room = UINT64_MAX;
    state.hlod_stream_atlas_limit_bytes = p_candidate.stream_atlas_bytes;
    state.hlod_stream_atlas_limit_bound = p_candidate.stream_atlas_bound;
    state.hlod_page_store = std::move(p_candidate.page_store);
    state.hlod_streamer = p_candidate.streamer;
    p_candidate.streamer.unref();
    // The cached colours are the replaced pool's: it kept filling them, at the same places, while this one was built.
    hlod_invalidate_content_range(this, 0, state.hlod_relative.buffers.atlas_gaussian_count);
    if (p_candidate.edited) { ++state.hlod_edit_rebuilds; }
    state.hlod_prepared_snapshot = p_candidate.snapshot;
    if (p_candidate.snapshot.is_valid()) {
        const uint64_t world = uint64_t(p_candidate.snapshot->get_instance_id());
        if (state.hlod_committed_world != world) {
            state.hlod_record_shrink.left_records = UINT32_MAX; // Its first growth undoes no exchange.
            // Only a committed replacement can retire the old world's demand. A staged handoff,
            // a refusal or a new snapshot of the same resource leaves its active share alone.
            const uint64_t source = p_candidate.snapshot->owner_key;
            const bool admitted_stream = state.hlod_streaming && source == state.hlod_world_key &&
                    state.hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM &&
                    state.hlod_budget_classes.g == state.hlod_budget_g_bytes;
            state.hlod_overlap_world_need.commit_world(source, admitted_stream ? state.hlod_budget_classes.overlap_records : UINT64_MAX);
        }
        state.hlod_committed_world = world;
    }
    state.hlod_instance_generation = p_candidate.instance_generation;
    state.hlod_instance_asset_generation = p_candidate.instance_asset_generation;
    state.hlod_instance_rows = p_candidate.rows;
    if (state.hlod_instance_region.detail_divisor != p_candidate.region.detail_divisor) { clear_max_splats_refusal_latch(); }
    state.hlod_instance_region = p_candidate.region;
    state.hlod_instance_row_data = p_candidate.row_data;
    state.hlod_instance_row_keys = p_candidate.row_keys;
    state.hlod_relative_capacity = p_candidate.relative_capacity;
    // PR-11a-3c2: the admission of this world fixes its splat reserve (the capacity the bundle was built for).
    if (p_candidate.snapshot.is_valid()) { hlod_latch_splat_reserve(p_candidate.relative_capacity, uint64_t(p_candidate.snapshot->get_instance_id())); }
    ++state.hlod_bundle_builds;
    hlod_record_bundle_build(state, gs_hlod_route_clock::RendererFrame(get_frame_state().frame_counter));
    state.hlod_grading_generation = p_candidate.grading_generation;
    state.hlod_prepared_owner_key = p_candidate.owner_key;
    state.hlod_position_bits = p_candidate.position_bits;
    state.hlod_scale_bits = p_candidate.scale_bits;
    state.hlod_quantize_scales = p_candidate.quantize_scales;
    if (p_candidate.refine_reserve != UINT64_MAX) {
        // A pool priced beside the old one is refined once the old bytes have retired, by the real ledger.
        state.hlod_repriced_reserve_g = p_candidate.pool_reserve_g;
        state.hlod_repriced_reserve_bytes = p_candidate.refine_reserve;
        state.hlod_repriced_refine_frame = !p_candidate.refinement
                ? gs_hlod_route_clock::DeviceFrame(get_device_state().rd->get_captured_timestamps_frame()) : gs_hlod_route_clock::DeviceFrame();
        state.hlod_repriced_refine_open = false;
        if (!p_candidate.refinement) {
            state.hlod_repriced_refine_wait = 0;
            state.hlod_repriced_refine_retiring_bytes = state.hlod_route_ledger.retiring_bytes();
        } else {
            ++state.hlod_repriced_refines;
        }
        if (p_candidate.resize_shrink) {
            ++state.hlod_frame_over_budget_repriced_frames;
            ++state.hlod_view_growth_repriced_frames;
            ++state.hlod_resize.roots;
        }
    }
    if (!state.hlod_admission_refused_assets.is_empty() && !hlod_admission_refusal_active(director)) {
        // A refused object set retried by this rebuild was admitted: its refusal and backoff end (review M2).
        state.hlod_admission_refused_assets.clear();
        state.hlod_admission_retry.admitted();
        MutexLock lock(state.hlod_instance_refusal_mutex);
        state.hlod_instance_admission_refused_keys.clear();
    }
}

// Before the first user of this server frame, carry the last camera's
// complete, already drawn anchor into its primed replacement. The ordinary
// row sync will still latch today's animation, transforms and wind. Never
// change either the publication or its shared output owners on a failure.
void GaussianSplatRenderer::finish_hlod_resize(gs_hlod_route_clock::ServerFrame p_frame) {
    auto &state = get_resource_state();
    auto &pending = state.hlod_pending_candidate;
    if (!pending.active || !pending.resize_frame.is_set() || pending.resize_frame == p_frame) { return; }
    RenderingDevice *rd = get_device_state().rd;
    const auto &record = state.hlod_shadow_caster_record;
    const auto &content = state.hlod_shadow_content;
    auto &output = pending.relative;
    auto *director = GaussianSplatSceneDirector::get_singleton();
    bool rows_uploaded = false;
    HlodDrawHandoff handoff;
    const auto prepare = [&]() {
        uint64_t owned = 0;
        if (!p_frame.is_set() || p_frame.since(pending.resize_frame) != 1 || !pending.resize_drawn ||
                !state.hlod_single_view_this_frame || state.hlod_requested_view_server_frame != pending.resize_frame ||
                pending.resize_build != state.hlod_bundle_builds || hlod_shadow_rows_latched() || hlod_shadow_colour_refused() ||
                !rd || rd != RenderingDevice::get_singleton() || pending.device_id != rd->get_device_instance_id() ||
                pending.pool_reserve_g != hlod_route_limit_of(state, rd) || !hlod_matching_admission(state, pending.pool_reserve_g) ||
                !get_hlod_owned_byte_upper_bound(owned) || owned > pending.pool_reserve_g ||
                state.hlod_objects_only || state.hlod_world_hidden || !state.hlod_streaming ||
                state.hlod_streamer.is_null() || !state.hlod_streamer->is_base_resident() ||
                pending.streamer.is_null() || !pending.streamer->is_base_resident() ||
                pending.snapshot.is_null() || !pending.snapshot->is_current() || pending.snapshot->has_edits() ||
                pending.snapshot != state.hlod_snapshot || pending.snapshot != state.hlod_prepared_snapshot ||
                pending.streamer->get_data() != state.hlod_streamer->get_data() ||
                pending.owner_key != state.hlod_prepared_owner_key || pending.grading_generation != state.hlod_grading_generation ||
                !director || pending.raw_asset_generation != director->get_instance_asset_generation_for_renderer(this) ||
                pending.instance_asset_generation != state.hlod_instance_asset_generation ||
                pending.rows != state.hlod_instance_rows || pending.rows != pending.row_data.count() ||
                pending.relative_capacity != state.hlod_relative_capacity || output.generation != state.hlod_relative.generation ||
                pending.quantized != state.hlod_relative.quantized || pending.position_bits != state.hlod_position_bits ||
                pending.scale_bits != state.hlod_scale_bits || pending.quantize_scales != state.hlod_quantize_scales ||
                hlod_prepared_contract_change().action != gs_hlod_bundle::ContractChangeAction::ROWS_ONLY ||
                !record.valid || record.bundle_builds != state.hlod_bundle_builds || record.draw_list_upload != state.hlod_draw_list_uploads ||
                !state.hlod_shadow_record_world_drawn || record.origin_revision != state.hlod_origin_revision ||
                record.max_chunk_splats != output.buffers.max_chunk_splats || record.quantized != output.quantized ||
                gs_shadow_caster::current_rows_refusal(record, state.hlod_instance_row_data, state.hlod_instance_row_keys) != gs_shadow_caster::Refusal::NONE ||
                gs_shadow_caster::current_rows_refusal(record, pending.row_data, pending.row_keys) != gs_shadow_caster::Refusal::NONE ||
                !handoff.prepare(state.hlod_relative, rd, pending.relative_capacity) ||
                output.buffers.splat_ref_buffer != handoff.refs || output.buffers.hlod_draw_entry_buffer != handoff.entries ||
                output.buffers.max_visible_splats != pending.relative_capacity || output.buffers.instance_count != pending.rows ||
                output.owned_count != uint32_t(13 + int(pending.quantized)) || record.draw_count > output.buffers.max_visible_chunks ||
                uint64_t(record.draw_count) * sizeof(DrawnNodeGPU) > INT32_MAX || pending.snapshot->nodes.is_empty()) { return false; }
        for (uint32_t i = 0; i < output.owned_count; ++i) {
            if (get_resource_owner(output.owned[i], nullptr) != rd || !rd->buffer_is_valid(output.owned[i])) { return false; }
        }
        // Include off-camera casters too: light views can independently
        // admit any row. Packed asset identities and addresses must match,
        // although the atlas base and the unused tail can change.
        const auto &old_region = state.hlod_instance_region;
        if (pending.region.detail_divisor != old_region.detail_divisor || pending.region.records != old_region.records || pending.region.chunk_count != old_region.chunk_count ||
                pending.region.assets.size() != old_region.assets.size() ||
                uint64_t(pending.stream_records) + MAX(pending.region.records, pending.region.reserved_records) != output.buffers.atlas_gaussian_count) { return false; }
        for (uint32_t i = 0; i < old_region.assets.size(); ++i) {
            const auto &a = old_region.assets[i];
            const auto &b = pending.region.assets[i];
            if (a.asset_id != b.asset_id || a.first_chunk != b.first_chunk || a.chunk_count != b.chunk_count ||
                    a.first_record != b.first_record || a.splat_count != b.splat_count) { return false; }
        }
        // #1674: count every listed splat, even if its row does not cast.
        const SortBufferHandles sort = subsystem_state.sorting_pipeline->get_buffer_handles();
        if (!sort.valid || !gs_shadow_refresh::stage_resize_draws(record, content, pending.region, output.shadow_instance_geometry,
                    uint32_t(pending.snapshot->nodes.size()), pending.snapshot->nodes[0].topology.payload_count,
                    MIN(pending.relative_capacity, sort.capacity), output.draw_entries)) { return false; }
        // An animated row may already have moved. Refresh only the
        // candidate before transferring ownership. A same-size row swap,
        // stale asset or failed upload leaves the old publication intact.
        const uint64_t generation = hlod_row_generation(director);
        if (generation != pending.instance_generation) {
            auto &rows = pending.row_data;
            hlod_build_admitted_rows(director, rows.instances, rows.grading, rows.asset_ids, pending.row_keys);
            LocalVector<InstanceDataGPU> packed;
            if (gs_shadow_caster::current_rows_refusal(record, rows, pending.row_keys) != gs_shadow_caster::Refusal::NONE ||
                    gs_hlod_bundle::rows_refusal(rows, uint64_t(pending.snapshot->nodes.size()), pending.region) != nullptr ||
                    !hlod_prepare_instance_rows(this, output, pending.region, rows, packed) ||
                    rd->buffer_update(output.buffers.instance_buffer, 0, rows.count() * sizeof(InstanceDataGPU), packed.ptr()) != OK ||
                    rd->buffer_update(output.buffers.instance_grading_buffer, 0, rows.count() * sizeof(InstanceGradingGPU), rows.grading.ptr()) != OK) {
                return false;
            }
            pending.instance_generation = generation;
            rows_uploaded = true;
        }
        const uint32_t counters[3] = { record.draw_count, 0u, 0u };
        if (rd->buffer_update(output.buffers.visible_chunk_buffer, 0, record.draw_count * sizeof(DrawnNodeGPU), output.draw_entries.ptr()) != OK ||
                rd->buffer_update(output.buffers.counter_buffer, 0, sizeof(counters), counters) != OK ||
                pending.instance_generation != hlod_row_generation(director) ||
                pending.instance_asset_generation != hlod_admitted_asset_generation(director) ||
                !get_hlod_owned_byte_upper_bound(owned) || owned > pending.pool_reserve_g) { return false; }
        output.draw_list_signature = hlod_draw_list_signature(output.draw_entries.ptr(), record.draw_count);
        output.buffers.hlod_draw_count = record.draw_count;
        output.buffers.hlod_origin_revision = state.hlod_origin_revision;
        return true;
    };
    if (!prepare()) {
        state.hlod_resize.release_first = state.hlod_view_extent.allocated;
        ++state.hlod_resize.cancelled;
        hlod_drop_pending_candidate(this, false);
        return;
    }
    auto anchor = std::move(state.hlod_shadow_caster_record);
    auto geometry = std::move(state.hlod_shadow_content);
    ResourceState::HlodPendingCandidate candidate = std::move(pending);
    pending = ResourceState::HlodPendingCandidate();
    commit_hlod_candidate(candidate);
    anchor.bundle_builds = state.hlod_bundle_builds;
    anchor.draw_list_upload = ++state.hlod_draw_list_uploads;
    state.hlod_shadow_caster_record = std::move(anchor);
    state.hlod_shadow_content = std::move(geometry);
    state.hlod_shadow_record_world_drawn = true;
    state.hlod_world_draw_records = 1;
    state.hlod_instance_draw_records = state.hlod_shadow_caster_record.instance_records;
    if (rows_uploaded) { ++state.hlod_instance_row_reuploads; }
    ++state.hlod_resize.shadow_transfers;
}

GaussianSplatRenderer::HlodPublishOutcome GaussianSplatRenderer::try_publish_hlod_resident_contract_attempt(String &r_reason,
        bool p_retry_allowed, bool &r_retry) {
    using gs_hlod_route_exit::BrakeCause;
    using gs_hlod_route_exit::Outcome;
    auto &state = get_resource_state();
    r_retry = false;
    auto *director = GaussianSplatSceneDirector::get_singleton();
    const Ref<GaussianSplatHlodRuntimeData> input = state.hlod_snapshot;
    // PR-11a-3c1: an admission refusal belongs to the director asset generation it was made at; a new generation starts over.
    // Within it, the refusal is retried after its wait (hlod_admission_retry, review M2) and kept until an admission succeeds,
    // so a refused retry backs off. The wait ages through frames that draw nothing; the retry itself waits for a frame that can
    // draw: a frame without a render target ends below (NO_RENDER_TARGET) and would release the kept bundle for a candidate
    // it never builds.
    // The retry is latched here, at the publication, so a contract never changes between a frame's publication and its views.
    // Nor is it taken once the frame's light view has latched the shadow rows: the change of the admitted set would refuse the
    // whole frame (hlod_shadow_rows_contract_changed_within_frame). It stays due and asks the next light view for an unlatched
    // frame (refresh_hlod_shadow_rows), so a light view that comes first in every frame delays it by one frame at most.
    const bool undrawable = state.hlod_frame_without_render_target && input.is_valid() && !input->is_paged();
    const bool rows_latched = hlod_shadow_rows_latched();
    const auto request_unlatched_rows = [&]() {
        state.hlod_shadow_rows_give_way = true;
        state.hlod_shadow_rows_give_way_view = Vector2i(); // Any view's publication can do it.
        state.hlod_shadow_rows_give_way_frame = UINT64_MAX;
    };
    if (state.hlod_unused_assets_yield_asked && !undrawable) { // #2048, latched here for the same reason.
        if (rows_latched) { request_unlatched_rows(); }
        state.hlod_unused_assets_yield = !rows_latched;
        state.hlod_unused_assets_yield_asked = rows_latched;
    }
    if (director && !state.hlod_admission_refused_assets.is_empty()) {
        // Due, and only the latched rows may stand in its way: the next light view leaves them unlatched.
        if (rows_latched && !undrawable && state.hlod_admission_retry.waiting() && state.hlod_route_clock.now() >= state.hlod_admission_retry.due()) {
            request_unlatched_rows();
        }
        state.hlod_admission_retry.decide(hlod_admission_fingerprint(this, director->get_instance_asset_generation_for_renderer(this)),
                state.hlod_route_clock.now(), !undrawable && !rows_latched);
        if (state.hlod_admission_retry.phase() == gs_hlod_route_policy::Phase::OPEN) {
            state.hlod_admission_refused_assets.clear();
            MutexLock lock(state.hlod_instance_refusal_mutex);
            state.hlod_instance_admission_refused_keys.clear();
        }
    }
    using PendingCandidate = GaussianRenderFacadeState::ResourceState::HlodPendingCandidate;
    // Polls the pending candidate's root once per publication attempt (also in one that draws nothing): requests it and reaps
    // finished jobs, never waits (review B1).
    const auto poll_pending_candidate = [&]() {
        auto &pending = state.hlod_pending_candidate;
        const gs_hlod_route_clock::RouteAttempt now = state.hlod_route_clock.now();
        if (!pending.active || pending.streamer.is_null() || pending.polled_at == now) { return; }
        pending.polled_at = now;
        ++pending.frames;
#ifdef TESTS_ENABLED
        const bool hold = state.hlod_test_hold_candidate_workers.load(std::memory_order_acquire);
        if (hold != pending.test_held) {
            HlodNodeStreamer::TestControl control;
            control.hold_workers = hold;
            if (pending.streamer->_test_set_control(control) == OK) { pending.test_held = hold; }
        }
#endif
        HlodNodeStreamer::Buffers buffers;
        buffers.atlas = pending.relative.buffers.atlas_gaussian_buffer;
        buffers.page_table = pending.relative.buffers.hlod_page_table_buffer;
        buffers.page_owner = pending.relative.buffers.hlod_page_owner_buffer;
        buffers.chunk_meta = pending.relative.buffers.chunk_meta_buffer;
        buffers.quantization = pending.relative.buffers.quantization_buffer;
        buffers.invalidate_content_range = hlod_invalidate_content_range;
        buffers.invalidation_context = this;
        const uint64_t waits_before = pending.streamer->get_blocking_waits();
        const uint64_t poll_start = OS::get_singleton()->get_ticks_usec();
        pending.streamer->poll_root(get_device_state().rd, buffers);
        state.hlod_candidate_poll_usec_last = OS::get_singleton()->get_ticks_usec() - poll_start;
        state.hlod_candidate_poll_usec_max = MAX(state.hlod_candidate_poll_usec_max, state.hlod_candidate_poll_usec_last);
        state.hlod_candidate_blocking_waits += pending.streamer->get_blocking_waits() - waits_before;
    };
    // Ready-Commit: a resident root commits the candidate here, at the start of the frame and before its streamer's frame (one
    // begin_frame() per frame). Otherwise the accepted bundle draws this frame and the candidate is polled. A candidate the
    // settings, objects or limits moved away from is dropped.
    if (state.hlod_pending_candidate.resize_frame.is_set()) {
        // Another publication before the next server frame: the previous
        // camera is not the sole view. Never adopt its candidate here.
        ++state.hlod_resize.cancelled;
        hlod_drop_pending_candidate(this, false);
    }
    if (state.hlod_pending_candidate.active) {
        auto &pending = state.hlod_pending_candidate;
        RenderingDevice *pending_rd = get_device_state().rd;
        // A smaller pool may take the drawing RIDs only from exactly the
        // installed object set. Row transforms can still refresh in place.
        const auto donor_current = [&]() {
            if (!pending.donor_root) { return true; }
            const auto &tile = tile_renderer_state.renderer;
            const auto &bundle = pending.relative;
            HlodDrawHandoff handoff;
            uint64_t owned = 0;
            if (!(state.hlod_incoming.lower_g || state.hlod_reduction.target) ||
                    !hlod_can_reduce_paged_pool(state) || input != state.hlod_prepared_snapshot ||
                    pending.instance_asset_generation != state.hlod_instance_asset_generation ||
                    pending.rows != state.hlod_instance_rows || pending.relative_capacity != state.hlod_relative_capacity ||
                    pending.grading_generation != state.hlod_grading_generation || pending.quantized != state.hlod_relative.quantized ||
                    pending.position_bits != state.hlod_position_bits || pending.scale_bits != state.hlod_scale_bits ||
                    pending.quantize_scales != state.hlod_quantize_scales || !pending.borrows_outputs ||
                    bundle.owned_count != uint32_t(13 + int(pending.quantized)) || tile.is_null() ||
                    !handoff.prepare(state.hlod_relative, pending_rd, pending.relative_capacity) ||
                    hlod_prepared_contract_change().action != gs_hlod_bundle::ContractChangeAction::ROWS_ONLY ||
                    !get_hlod_owned_byte_upper_bound(owned) || owned > pending.pool_reserve_g ||
                    hlod_stream_scratch_growth(tile, pipeline_features_effective, pending.relative_capacity, bundle.buffers.atlas_gaussian_count, pending.region) >
                            pending.pool_reserve_g - owned) { return false; }
            for (uint32_t i = 0; i < bundle.owned_count; ++i) {
                if (get_resource_owner(bundle.owned[i], nullptr) != pending_rd || !pending_rd->buffer_is_valid(bundle.owned[i])) { return false; }
            }
            return true;
        };
        const bool same_world = director && pending_rd && input.is_valid() && input == pending.snapshot && input->is_current() &&
                input->source_data == get_scene_state().gaussian_data && pending_rd->get_device_instance_id() == pending.device_id &&
                subsystem_state.sorting_pipeline.is_valid() && subsystem_state.sorting_pipeline->get_sort_resource_device() == pending_rd &&
                director->get_instance_asset_generation_for_renderer(this) == pending.raw_asset_generation &&
                object_detail_current(this, pending.region, uint64_t(input->get_instance_id()), pending.quantized) &&
                hlod_settings_current(state, pending.grading_generation, pending.owner_key, pending.quantized, pending.position_bits,
                        pending.scale_bits, pending.quantize_scales) &&
                pending.streamer.is_valid() && pending.streamer->is_active() && state.hlod_prepared_snapshot.is_valid() &&
                pending.streamer->get_data() == (state.hlod_committed_edit.is_valid() ? state.hlod_committed_edit : input) &&
                !state.hlod_objects_only && hlod_world_route_available() &&
                pending.relative_capacity == hlod_splat_capacity(input->leaf_count, uint64_t(input->get_instance_id()), pending.region, true) &&
                pending.pool_reserve_g == hlod_route_limit_of(state, pending_rd) && donor_current() &&
                (!pending.borrows_outputs || (pending.relative.buffers.splat_ref_buffer == state.hlod_relative.buffers.splat_ref_buffer &&
                        pending.relative.buffers.hlod_draw_entry_buffer == state.hlod_relative.buffers.hlod_draw_entry_buffer));
        // A view that turned to other parts of an edited world may need more than this pool holds: outdated then.
        const bool same = same_world && state.hlod_streamer.is_valid() && pending.streamer->follow_views(*state.hlod_streamer.ptr());
        // An edit staged on the drawing pool commits there first.
        const bool ready = same && pending.streamer->is_base_resident() && !state.hlod_streamer->is_edit_staged();
        if (same && !ready) {
            // However long it takes, and also when its data cannot be read: another build would wait for the same data.
            const bool failed = pending.streamer->base_failed();
            poll_pending_candidate();
            if (!failed && pending.streamer->base_failed()) {
                ++state.hlod_candidate_root_prime_failures;
                WARN_PRINT("[GaussianSplatRenderer] The coarsest level of the changed HLOD world cannot be read. The world keeps drawing with the settings, objects and budget from before the change.");
            }
        } else if (rows_latched) {
            // This frame's light view latched the accepted bundle's rows: it draws once more, and the next one gives way.
            request_unlatched_rows();
        } else if (ready) {
            PendingCandidate candidate = std::move(pending);
            pending = PendingCandidate();
            state.hlod_candidate_root_prime_usec_last = gs_hlod_route_clock::WallTime(OS::get_singleton()->get_ticks_usec()).since(candidate.start_usec);
            state.hlod_candidate_root_prime_usec_max = MAX(state.hlod_candidate_root_prime_usec_max, state.hlod_candidate_root_prime_usec_last);
            state.hlod_candidate_root_prime_frames_last = candidate.frames;
            state.hlod_candidate_root_prime_frames_max = MAX(state.hlod_candidate_root_prime_frames_max, candidate.frames);
            ++state.hlod_candidate_root_primes;
#ifdef TESTS_ENABLED
            if (candidate.test_held) { candidate.streamer->_test_set_control(HlodNodeStreamer::TestControl()); }
#endif
            candidate.assets.clear();
            commit_hlod_candidate(candidate);
            // The replaced pool retires from here on: the frame draws like any other one over G by such bytes alone.
            uint64_t owned = 0;
            state.hlod_frame_over_budget_held = get_hlod_owned_byte_upper_bound(owned) && owned > candidate.pool_reserve_g &&
                    state.hlod_route_ledger.live_bytes() <= candidate.pool_reserve_g;
        } else {
            hlod_drop_pending_candidate(this, pending.streamer.is_valid()); // Outdated: the accepted bundle stays, a new one is built.
        }
    }
    // A world bundle that must be rebuilt stays until its replacement is committed; an exit without one releases it (`beside` below).
    bool rebuild_beside = false;
    bool resize_root = false;
    bool refining = false; // The rebuild is the one refinement of a re-priced pool (hlod_repriced_refinement_due).
    gs_hlod_bundle::ContractChangeReason rebuild_reason = gs_hlod_bundle::ContractChangeReason::UNCHANGED;
    String rebuild_branch_name;
    const auto keep_beside = [&]() {
        RenderingDevice *rebuild_rd = get_device_state().rd;
        if (!rebuild_rd || state.hlod_objects_only || !state.hlod_prepared_snapshot.is_valid() ||
                state.hlod_relative.device_id != rebuild_rd->get_device_instance_id()) { return false; }
        // Released first (K2): a pool that shrinks for a view's larger grid, which is allocated after it, and one over a limit
        // no admission priced.
        return !state.hlod_frame_over_budget_repricing || (state.hlod_frame_over_budget_growth_bytes == 0 &&
                hlod_matching_admission(state, hlod_route_limit_of(state, rebuild_rd)));
    };
    const auto wait_with_accepted_bundle = [&]() {
        PendingCandidate wait;
        wait.active = true;
        wait.pool_reserve_g = hlod_route_limit_of(state, get_device_state().rd);
        state.hlod_pending_candidate = std::move(wait);
    };
    if (state.hlod_incoming.stream.active && input.is_valid() && input == state.hlod_incoming.stream.snapshot && !state.has_hlod_prepared_bundle()) {
        _commit_incoming_stream();
    }
    if (state.has_hlod_prepared_bundle()) {
        const char *rebuild_branch = "";
        auto change = hlod_prepared_contract_change(&rebuild_branch);
        if (rows_latched && !hlod_shadow_colour_refused() && !state.hlod_pending_candidate.active &&
                change.action == gs_hlod_bundle::ContractChangeAction::FULL_REBUILD && keep_beside()) {
            // The light view already cast this frame's shadows from the accepted bundle: it draws once more, by the contract it
            // was accepted with, and the next frame's light view leaves the rows unlatched.
            wait_with_accepted_bundle();
            const auto held = hlod_prepared_contract_change(&rebuild_branch);
            if (held.action != gs_hlod_bundle::ContractChangeAction::FULL_REBUILD) {
                change = held;
                request_unlatched_rows();
            } else {
                state.hlod_pending_candidate = PendingCandidate();
            }
        }
        rebuild_reason = change.reason;
        rebuild_branch_name = rebuild_branch;
        const bool refinement_due = p_retry_allowed && !state.hlod_pending_candidate.active && change.action != gs_hlod_bundle::ContractChangeAction::FULL_REBUILD && keep_beside() &&
                state.hlod_resize.raster == Vector2i() && !state.hlod_resize.pool_first && !state.hlod_incoming.stream.active && !state.hlod_incoming.lower_g && !state.hlod_reduction.target && hlod_repriced_refinement_due();
        if (change.action == gs_hlod_bundle::ContractChangeAction::FULL_REBUILD) {
            state.hlod_pending_rebuild_reason = String(gs_hlod_bundle::contract_change_reason_name(change.reason)) + ":" + rebuild_branch;
        }
        if (hlod_shadow_colour_refused() || (hlod_shadow_rows_latched() && change.action != gs_hlod_bundle::ContractChangeAction::ROWS_ONLY)) {
            note_hlod_shadow_rows_contract_refusal("try_publish_rebuild");
            state.hlod_reason = "hlod_shadow_rows_contract_changed_within_frame";
            if (!hlod_shadow_colour_refused()) {
                state.hlod_shadow_rows_contract_refused_frame = state.hlod_shadow_rows_server_frame;
            }
            state.hlod_shadow_rows_refusal = gs_shadow_caster::Refusal::BUNDLE_CHANGED;
            state.hlod_active = state.hlod_frame_active = false;
            clear_instance_pipeline_buffers();
            publish_hlod_shadow_rows_snapshot();
            r_reason = state.hlod_reason;
            return Outcome::SHADOW_ROWS_REFUSED;
        }
        if (change.action == gs_hlod_bundle::ContractChangeAction::FULL_REBUILD) {
            if (change.reason == gs_hlod_bundle::ContractChangeReason::OBJECT_TAIL_OVERFLOW) {
                hlod_warn_tail_overflow(state, hlod_admitted_asset_generation(director));
            }
            rebuild_beside = keep_beside();
            if (!rebuild_beside) { release_hlod_resources(); }
        } else if (change.action == gs_hlod_bundle::ContractChangeAction::ROWS_ONLY &&
                p_retry_allowed && state.hlod_resize.shrink_pool && !state.hlod_pending_candidate.active && keep_beside()) {
            // The held grid is already in the ledger. Only a primed root
            // may replace this pool until the native grid is affordable.
            resize_root = refining = rebuild_beside = true;
            if (state.hlod_resize.pool_first) { state.hlod_resize.gave_way = state.hlod_view_extent.allocated; }
            rebuild_reason = gs_hlod_bundle::ContractChangeReason::RESOURCES_CHANGED;
            state.hlod_pending_rebuild_reason = "resize_root";
        } else if (refinement_due && rows_latched && !state.hlod_resize.eligible) {
            // The pool draws this frame; the next one can replace it. That frame has no splat shadows: one view keeps them otherwise
            // (finish_hlod_resize), and two views of different size keep the small pool until a frame leaves the rows unlatched anyway.
            const bool views_differ = state.hlod_views_differ_frame.is_set() && state.hlod_requested_view_server_frame.is_set() &&
                    state.hlod_requested_view_server_frame.since(state.hlod_views_differ_frame) <= 1u;
            if (!views_differ) { request_unlatched_rows(); }
        } else if (refinement_due) {
            refining = rebuild_beside = true;
            rebuild_reason = gs_hlod_bundle::ContractChangeReason::RESOURCES_CHANGED;
            rebuild_branch_name = "repriced_refine";
            state.hlod_pending_rebuild_reason = String(gs_hlod_bundle::contract_change_reason_name(rebuild_reason)) + ":" + rebuild_branch_name;
        } else if (change.action == gs_hlod_bundle::ContractChangeAction::INSTANCE_REGION_ONLY && !refresh_hlod_instance_region()) {
            // PR-11a-3b-1: the region could not be refreshed in place; the whole bundle is rebuilt below, in this frame.
            rebuild_reason = gs_hlod_bundle::ContractChangeReason::INSTANCE_REFRESH_FAILED;
            rebuild_beside = keep_beside();
            if (!rebuild_beside) { release_hlod_resources(); }
            state.hlod_pending_rebuild_reason = "instance_region_refresh_failed";
            ++state.hlod_same_frame_rebuilds;
        }
    }
    // Releases the old bundle on every exit that does not commit a candidate (the commit releases it itself).
    struct BesideRelease {
        GaussianSplatRenderer *renderer;
        bool &armed;
        ~BesideRelease() {
            if (armed) { renderer->release_hlod_resources(); }
        }
    } beside_release{ this, rebuild_beside };
    if (!hlod_world_route_available()) {
        if (state.hlod_prepared_snapshot.is_valid()) { release_hlod_resources(); }
        rebuild_beside = false; // Released above (it was a prepared world bundle), or there was none to keep.
        // ADR one-route section 12.7 (PR-1): node instances without a world cut take the HLOD route as an objects-only
        // bundle (P0 absent). Without node instances nothing changes.
        HlodObjectsOnlyRequest request;
        request.retry_allowed = p_retry_allowed;
        const int objects_only_result = try_publish_hlod_objects_only_contract(r_reason, request);
        if (request.retry) {
            r_retry = true;
            return Outcome::ROUTE_REFUSED;
        }
        if (request.applies) {
            // PR-11a-3b-2: the objects-only bundle owns the frame; it draws or ends loudly, never in path (b).
            if (objects_only_result > 0) { return Outcome::PUBLISHED; }
            if (request.no_render_target) { return Outcome::NO_RENDER_TARGET; }
            if (request.brake) { return hlod_emergency_brake(request.brake_cause, r_reason, true, false); }
            return Outcome::ROUTE_REFUSED;
        }
        // Say why the route is not taken (a paged world has no other route; the others keep drawing canonically). Node
        // instances never refuse the route (PR1b): only a missing or foreign world submission does.
        if (input.is_valid()) {
            state.hlod_reason = input->is_paged() ? "hlod_paged_world_submission_inactive" : "hlod_world_submission_inactive";
        }
        return Outcome::NOT_ROUTE_OWNED;
    }
    // PR-11a-3b-2, owner decision 9: the route owns this frame and cannot draw it without a usable render target (its view
    // would be refused, B4). A paged world keeps its own provisioning keys (hlod_paged_*, Package E1).
    if (state.hlod_frame_without_render_target && !input->is_paged()) {
        state.hlod_reason = HLOD_VIEW_NO_RENDER_TARGET;
        r_reason = state.hlod_reason;
        return Outcome::NO_RENDER_TARGET;
    }
    // The world path takes the frame. An objects-only bundle still prepared here omits the world and is current (the contract
    // check above released every other one): it stays until a world candidate replaces it (the release before the commit
    // below), so a brake or an F-2 frame that persists reuses it instead of rebuilding it every frame (#1670 review M1).
    const bool retained_objects_only = state.hlod_objects_only;
    state.hlod_world_producer_reason = String();
    if (
#ifdef TESTS_ENABLED
            test_hlod_publication_refuses(6) ||
#endif
            !input->is_current() || input->source_data != get_scene_state().gaussian_data) {
        state.hlod_reason = "hlod_snapshot_no_longer_current";
        if (!retained_objects_only) { release_hlod_resources(); } // A retained objects-only bundle never names the snapshot.
        rebuild_beside = false;
        // PR-11a-3b-2 (owner decision 8): the new snapshot only arrives with the next submission, so there is no rebuild in
        // this frame; the world draws nothing and the node instances draw objects-only. The old world bundle is never bound.
        return hlod_emergency_brake(BrakeCause::SNAPSHOT_NO_LONGER_CURRENT, r_reason);
    }
    RenderingDevice *rd = get_device_state().rd;
    const bool quantized = g_quantization_config.per_chunk_quantization;
    if (!rd || subsystem_state.sorting_pipeline.is_null() || subsystem_state.sorting_pipeline->get_sort_resource_device() != rd) {
        state.hlod_reason = "hlod_current_device_or_sort_resources_unavailable";
        release_hlod_resources();
        rebuild_beside = false;
        return Outcome::ROUTE_REFUSED; // A configuration invariant (the sorter exists from construction): loud and empty.
    }
    const uint64_t instance_generation = hlod_row_generation(director);
    const uint64_t instance_asset_generation = hlod_admitted_asset_generation(director);
    // PR1b: the bundle's rows (row 0 is the world, rows 1..N the visible node instances) and their packed node assets.
    // A current prepared bundle keeps its own (a moving node only re-uploads rows); anything else builds them here,
    // before the capacities, which depend on the assets the rows name. A bundle kept for a rebuild next to it lends nothing.
    gs_hlod_bundle::Rows rows;
    LocalVector<uint64_t> row_keys;
    HlodInstancePayload instance_payload;
    const bool reuse_prepared_rows = state.hlod_prepared_snapshot.is_valid() && !rebuild_beside;
    // PR-11a-3c1: a rebuild whose only change is the asset set (objects added to a world without room in its tail, a refused
    // in-place refresh). Its candidate may be held for the objects it adds (refused, or pending next to the kept bundle).
    const bool asset_set_rebuild = rebuild_reason == gs_hlod_bundle::ContractChangeReason::OBJECT_TAIL_OVERFLOW ||
            rebuild_reason == gs_hlod_bundle::ContractChangeReason::INSTANCE_REFRESH_FAILED ||
            (rebuild_reason == gs_hlod_bundle::ContractChangeReason::RESOURCES_CHANGED && rebuild_branch_name == "asset_set_not_streamed");
    // The kept bundle, current again once the assets the candidate adds are held out (state.hlod_instance_asset_generation
    // names the admitted set), draws this frame. False leaves it stale: the caller releases it.
    const auto published = [&]() {
        rebuild_beside = false; // The bound bundle is the frame's.
        state.hlod_pending_rebuild_reason = String();
        state.hlod_frame_active = false;
        state.hlod_cpu_prepare_usec = 0;
        state.hlod_reason = "prepared_awaiting_view_admission";
        r_reason = String();
        return Outcome::PUBLISHED;
    };
    const auto hold_kept_bundle = [&]() {
        if (hlod_shadow_rows_latched() || hlod_shadow_colour_refused()) { return false; }
        // An instance came or went as well: the kept bundle takes the new rows into its own tail, or cannot draw them.
        gs_hlod_bundle::Rows now;
        LocalVector<uint64_t> now_keys;
        hlod_build_admitted_rows(director, now.instances, now.grading, now.asset_ids, now_keys);
        if (hlod_rows_match(state, now, now_keys)) {
            state.hlod_instance_asset_generation = hlod_admitted_asset_generation(director);
            state.hlod_instance_refresh_failed_asset_generation = 0;
        } else if (!refresh_hlod_instance_region()) {
            return false;
        }
        return is_hlod_prepared_contract_current() && publish_hlod_bundle(false) && published() == Outcome::PUBLISHED;
    };
    // Nothing can be built in this frame: the kept bundle draws on, and the next attempt prices again.
    auto pool_choice = gs_hlod_budget::PoolChoice::RELEASE_FIRST;
    const auto keep_drawing = [&]() {
        if (!rebuild_beside || !state.hlod_streaming || input != state.hlod_prepared_snapshot) { return false; }
        if (state.hlod_route_ledger.retiring_bytes() == 0) {
            if (pool_choice != gs_hlod_budget::PoolChoice::WAIT) { return false; }
            WARN_PRINT_ONCE("[GaussianSplatRenderer] Not even the coarsest level of the changed HLOD world fits the route's budget. The world keeps drawing as before the change; raise rendering/gaussian_splatting/hlod/route_vram_budget_mb.");
        }
        wait_with_accepted_bundle();
        if (!hlod_shadow_rows_latched() && is_hlod_prepared_contract_current() && publish_hlod_bundle(false)) { return published() == Outcome::PUBLISHED; }
        state.hlod_pending_candidate = PendingCandidate();
        return false;
    };
    // PR-11a-3c1: the exit of a frame whose candidate could not be built next to the kept bundle. Only a candidate the route's
    // memory refused for the objects it adds (review M2: the candidate memory limit or the existing-atlas limit, both priced
    // with the kept bundle and the objects; not an allocation, sort or readiness failure, which brake and retry as before)
    // refuses those objects at registration (ADR section 13.1): the admitted set is the kept bundle's, which draws this
    // frame, no brake. Otherwise the kept bundle is released first (owner decision 8: never bound stale) and the frame brakes.
    const auto beside_brake = [&](BrakeCause p_cause, bool p_allow_hold = true, bool p_allow_objects_only = true) {
        if (rebuild_beside) {
            const bool memory = p_cause == BrakeCause::CANDIDATE_MEMORY_LIMIT || p_cause == BrakeCause::EXISTING_ATLAS_LIMIT;
            // #2048: also where room comes free beside a whole world: a hidden object goes next, or its bytes retire.
            const bool room_comes = p_cause == BrakeCause::STREAM_ATLAS_NO_LEDGER_SHARE && !state.hlod_streaming &&
                    (state.hlod_instance_region.unused_records != 0 || state.hlod_route_ledger.retiring_bytes() != 0);
            if (asset_set_rebuild && (memory || room_comes) && !reuse_prepared_rows &&
                    hlod_refuse_new_objects(this, director, instance_payload.region, rows.asset_ids, row_keys,
                            gs_hlod_budget::INSTANCE_OVER_ROUTE_BUDGET) &&
                    gs_hlod_bundle::can_reuse_instance_region(state.hlod_instance_region, instance_payload.region, state.hlod_admission_refused_assets) &&
                    hold_kept_bundle()) {
                return Outcome::PUBLISHED;
            }
            if ((memory || p_cause == BrakeCause::STREAM_ATLAS_NO_LEDGER_SHARE) && keep_drawing()) { return Outcome::PUBLISHED; }
            release_hlod_resources();
            rebuild_beside = false;
        }
        return hlod_emergency_brake(p_cause, r_reason, p_allow_hold, p_allow_objects_only);
    };
    if (!reuse_prepared_rows) {
        hlod_build_admitted_rows(director, rows.instances, rows.grading, rows.asset_ids, row_keys);
        if (
#ifdef TESTS_ENABLED
                test_hlod_publication_refuses(7) ||
#endif
                rows.count() == 0 || rows.asset_ids[gs_hlod_bundle::WORLD_ROW] != gs_hlod_bundle::WORLD_ASSET_ID) {
            state.hlod_reason = "hlod_world_row_unavailable";
            return beside_brake(BrakeCause::ROWS_UNAVAILABLE);
        }
        LocalVector<InstanceAssetRegistration> registered;
        if (rows.count() > 1) { hlod_collect_admitted_assets(director, registered); }
        String pack_reason;
#ifdef TESTS_ENABLED
        // Seam 8: the packer runs without the registered assets (hlod_instance_asset_unavailable for a node row).
        const LocalVector<InstanceAssetRegistration> no_registered_assets;
        const LocalVector<InstanceAssetRegistration> &pack_assets = test_hlod_publication_refuses(8) ? no_registered_assets : registered;
#else
        const LocalVector<InstanceAssetRegistration> &pack_assets = registered;
#endif
        const auto detail = object_detail_budget(this, uint64_t(input->get_instance_id()), quantized);
        // #2048: the objects that the kept bundle holds come along. Quantized records name their table, behind those of the nodes.
        const HlodHeldRegion held{ state.hlod_instance_region, state.hlod_relative, 0, true, true };
        const bool takes_over = false && rebuild_beside && quantized == state.hlod_relative.quantized && (!quantized || (HlodWorld::prepared(state).nodes() == input->nodes.size() &&
                state.hlod_position_bits == MIN(g_quantization_config.position_bits, GS_QUANTIZED_BITS_MAX) && state.hlod_scale_bits == MIN(g_quantization_config.scale_bits, GS_QUANTIZED_BITS_MAX)));
        if (!(takes_over && hlod_pack_instance_assets(pack_assets, rows, uint32_t(input->nodes.size()), quantized, detail, instance_payload, pack_reason, &held)) &&
                !hlod_pack_instance_assets(pack_assets, rows, uint32_t(input->nodes.size()), quantized, detail, instance_payload, pack_reason)) {
            state.hlod_reason = pack_reason;
            return beside_brake(BrakeCause::ROWS_UNAVAILABLE);
        }
#ifdef TESTS_ENABLED
        // Seam 9: the last node row names an asset the payload does not pack (hlod_bundle_row_asset_not_packed).
        if (rows.count() > 1 && test_hlod_publication_refuses(9)) { rows.asset_ids[rows.count() - 1] = UINT64_MAX; }
#endif
        if (const char *rows_reason = gs_hlod_bundle::rows_refusal(rows, uint64_t(input->nodes.size()), instance_payload.region)) {
            state.hlod_reason = rows_reason;
            return beside_brake(BrakeCause::ROWS_UNAVAILABLE);
        }
    }
    const gs_hlod_bundle::InstanceRegion &region = reuse_prepared_rows ? state.hlod_instance_region : instance_payload.region;
    // PR-11a-3c2 (M-c2-3 wiring): the capacity is the route's splat reserve K_res for this world. The objects' floor is the
    // world's coarsest cut the contract install or a setter validated (hlod_world_min_splats); no validation runs here, in
    // the frame.
    // The bundle an accepted one waits with keeps its own.
    const uint32_t relative_capacity = state.hlod_pending_candidate.holds_accepted() ? state.hlod_relative_capacity
            : hlod_splat_capacity(input->leaf_count, uint64_t(input->get_instance_id()), region, true);
    const uint64_t grading_generation = state.instance_grading_defaults_generation.load(std::memory_order_relaxed);
    const uint64_t owner_key = state.hlod_owner_key;
    // Package F1: a world with committed edits is rebuilt from its last committed snapshot, never from the unedited one.
    if (state.hlod_committed_edit.is_valid() && !hlod_committed_edit_applies_to(input)) {
        release_hlod_committed_edit();
    }
    Ref<GaussianSplatHlodRuntimeData> served = input;
    if (state.hlod_committed_edit.is_valid()) {
        const Ref<GaussianSplatHlodRuntimeData> edit = state.hlod_committed_edit;
        if (edit->source_world == input->source_world && edit->source_revision == input->source_revision &&
                edit->nodes.size() == input->nodes.size() && edit->is_paged() == input->is_paged()) {
            served = edit;
        } else {
            // A fresh capture of the same world (the cut was toggled and a V4 world was materialized into the resident
            // shape, or the world was re-submitted): lay the committed edits over it again, never serve it unedited.
            Ref<GaussianSplatHlodRuntimeData> rebased;
            if (gs_hlod_runtime::rebase_edited_snapshot(edit, input, rebased)) {
                state.hlod_committed_edit = rebased;
                served = rebased;
            }
        }
    }
    const uint32_t position_bits = MIN(g_quantization_config.position_bits, GS_QUANTIZED_BITS_MAX);
    const uint32_t scale_bits = MIN(g_quantization_config.scale_bits, GS_QUANTIZED_BITS_MAX);
    const bool quantize_scales = g_quantization_config.quantize_scales;
    // Choose the route BEFORE allocating sort storage: resident worlds can stream too. Every bundle is the relative one
    // (PR-11a-1 deleted the canonical whole-tree copy): its world + instance draw budget is relative_capacity, bounded by
    // max_splats and the view cap (renderer/hlod_world_instances.h, get_hlod_view_splat_cap() supplies the view cap).
    // Keep is_hlod_prepared_contract_current() in sync.
    auto ensure_sort_capacity = [&](uint32_t p_capacity) {
        SortBufferHandles existing_sort = subsystem_state.sorting_pipeline->get_buffer_handles();
        // PR-11a-3b-1: the route sizes its own sort buffers for every bundle it builds (streamed, edited, with node rows and
        // a whole-tree world without objects alike). No canonical publication runs before it any more to size them.
        if ((!existing_sort.valid || existing_sort.capacity < p_capacity) && (!state.hlod_prepared_snapshot.is_valid() || rebuild_beside) &&
                hlod_sort_growth_fits(p_capacity)) {
            if (existing_sort.valid) {
                // Review MED-2: an old sort is drawing, so the new one is built next to it (owner decision 10) and the
                // contract is republished to it (#980); a failed build leaves the old one and the refusal below names it.
                rebuild_gpu_sorter_beside(p_capacity, "hlod publication");
            } else {
                if (p_capacity > subsystem_state.sorting_pipeline->get_max_elements()) {
                    subsystem_state.sorting_pipeline->rebuild_sorter(p_capacity);
                }
                subsystem_state.sorting_pipeline->ensure_buffers(p_capacity);
            }
            existing_sort = subsystem_state.sorting_pipeline->get_buffer_handles();
        }
        if (
#ifdef TESTS_ENABLED
                test_hlod_publication_refuses(1) ||
#endif
                !existing_sort.valid || existing_sort.capacity < p_capacity) {
            state.hlod_reason = input->is_paged()
                    ? (!state.hlod_paged_provision_reason.is_empty() ? state.hlod_paged_provision_reason : String("hlod_paged_sort_allocation_failed"))
                    : (hlod_edit_committed_here() ? String("hlod_edit_sort_allocation_failed") : String("hlod_sort_allocation_failed"));
            return false;
        }
        return true;
    };
    // A retained objects-only bundle is current but is not the world's bundle: the world candidate is built.
    const bool prepared = !retained_objects_only && !refining && is_hlod_prepared_contract_current();
    // PR-11a-3c1 (review M3): a bundle kept for a rebuild whose contract is current again (a refresh that failed for a
    // transient identity) is the frame's bundle: it is published below and must not be released when this attempt returns.
    if (prepared && rebuild_beside) { rebuild_beside = false; }
    if (prepared && !ensure_sort_capacity(relative_capacity)) { return beside_brake(BrakeCause::SORT_ALLOCATION_FAILED); }
    if (!prepared) {
        const uint64_t candidate_start = OS::get_singleton()->get_ticks_usec();
        DeviceVramLedger &ledger = hlod_route_ledger(state, rd);
        const uint64_t route_limit = ledger.limit();
#ifdef TESTS_ENABLED
        state.hlod_test_priced_limit[GaussianRenderFacadeState::ResourceState::HLOD_PRICING_PUBLICATION] = route_limit;
#endif
        const uint32_t atlas_override = gs::settings::get_uint(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u);
        const uint64_t atlas_limit = ledger.atlas_limit(atlas_override);
        const uint64_t record_stride = quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
        // The bundle's rows (row 0 the world, rows 1..N the node instances) and their packed assets were built above. A
        // prepared bundle that stopped being current in between cannot lend its rows to a rebuild: release, and rebuild in this
        // frame (PR-11a-3b-1; the second attempt has no prepared snapshot and builds the rows above).
        if (reuse_prepared_rows) {
            release_hlod_resources();
            state.hlod_reason = "hlod_prepared_identity_or_readiness_changed";
            if (p_retry_allowed) {
                r_retry = true;
                return Outcome::ROUTE_REFUSED;
            }
            return beside_brake(BrakeCause::SAME_FRAME_REBUILD_FAILED);
        }
        // A world that comes later gives way to what this frame has to build. A paged one only begins again, if it has to (below).
        const bool incoming_waits = state.hlod_incoming.packed && state.hlod_incoming.packed->data != input && state.hlod_incoming.packed->data->is_paged();
        if (state.hlod_incoming.packed && state.hlod_incoming.packed->data != input && !incoming_waits) { _refuse_incoming_world(); }
        // An atlas that this frame's bundle cannot take over (a splat object came or went since the upload) goes, and counts until
        // its retirement has passed. What the worker packed is still good.
        gs_hlod_pack::Params pack_params;
        pack_params.relative = true;
        pack_params.quantized = quantized;
        pack_params.position_bits = position_bits;
        pack_params.scale_bits = scale_bits;
        if (state.hlod_incoming.atlas.owned_count != 0 &&
                !state.hlod_incoming.can_give_atlas(input.ptr(), pack_params,
                        uint64_t(input->leaf_count) + input->parent_count + MAX(region.records, region.reserved_records), rd->get_device_instance_id())) {
            release_hlod_bundle(state.hlod_incoming.atlas);
            state.hlod_incoming.uploaded_records = 0;
        }
        const uint32_t row_count = rows.count();
        uint64_t device_bytes = 0;
        if (
#ifdef TESTS_ENABLED
                test_hlod_publication_refuses(2) ||
#endif
                !get_hlod_owned_byte_upper_bound(device_bytes)) {
            // PR-11a-3b-1: a failed provisioning (no render target, scratch refused) is named for every world, not only a paged one.
            const String &provision_reason = input->is_paged() ? state.hlod_paged_provision_reason : state.hlod_provision_reason;
            state.hlod_reason = !provision_reason.is_empty() ? provision_reason : String("resource_ledger_warmup_or_unavailable");
            // A paged world without its provisioning ends with that key, as in Package E1; everything else brakes.
            if (input->is_paged() && !provision_reason.is_empty()) { return Outcome::ROUTE_REFUSED; }
            return beside_brake(BrakeCause::RESOURCE_LEDGER_UNAVAILABLE);
        }
        // PR-11a-3c4 (C-B3): a re-priced route prices its pool against G minus ALL its bytes (review H1, PR #1677 round 1;
        // plan section 1, K2: G bounds the route's own bytes including the retire window): the bundle it released above stays on
        // the device until its frame delay has passed, so the new pool goes beside it. What the view still allocates is added, in
        // every attempt (#1716).
        const auto repriced_measurement = [&](uint64_t &r_bytes) {
            r_bytes -= MIN(r_bytes, state.hlod_incoming.atlas.bytes); // The candidate takes it over, and its price has it.
            r_bytes = gs_hlod_budget::sat_add(r_bytes, MAX(state.hlod_attempt_view_need_bytes,
                                                               state.hlod_frame_over_budget_repricing ? state.hlod_frame_over_budget_growth_bytes : 0u));
        };
        repriced_measurement(device_bytes);
        // One ledger (ADR 4.5): the node assets (charged once per distinct asset), their rows and draw slots are inside
        // the candidate bytes, so the admission below charges them before anything is allocated.
        const uint64_t whole_candidate_bytes = hlod_bundle_bytes(*input.ptr(), true, quantized, relative_capacity, row_count, region);
        const uint64_t instance_atlas_bytes = region.records * record_stride;
        const uint64_t whole_atlas_bytes = uint64_t(input->leaf_count + input->parent_count) * record_stride + instance_atlas_bytes;
        // The tree streams whenever its whole-tree bundles cannot be admitted (atlas budget, HLOD-owned cap or
        // the device ledger), never because a limit was raised; every limit stays as it is. A setup that can
        // never activate the cut (a row the route cannot place) keeps the whole-tree/legacy behaviour
        // instead: a streamed world could never draw. LOD off activates it as a leaves cut (OD-3).
        // D1: the whole tree is held to its deliberate budget (lod/hlod_whole_tree_vram_budget_mb); a streamed one to the ledger.
        // PR-11a-3c3: a world admitted as streamed (its whole tree does not fit W next to a minimal streamer) never builds whole.
        // A paged world that comes later stays beside a whole tree that fits there. Otherwise it begins again afterwards.
        if (state.hlod_incoming.stream.active && (input->is_paged() || state.hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM ||
                                                         gs_hlod_budget::sat_add(device_bytes, whole_candidate_bytes) > route_limit)) {
            _restart_incoming_stream();
        }
        const bool whole_fits = state.hlod_world_admission != gs_hlod_budget::WorldAdmission::STREAM && whole_atlas_bytes <= atlas_limit &&
                ResidentAtlasBudget::hlod_candidate_fits(whole_candidate_bytes, device_bytes, route_limit, hlod_owned_cap_for(false, route_limit));
        // A paged snapshot holds no payload at all: it can only ever stream, and where streaming cannot activate
        // there is no whole-tree or canonical copy to fall back to, so it is refused with the reason.
        const char *streaming_unsupported = hlod_streaming_unsupported_reason(&rows.instances[gs_hlod_bundle::WORLD_ROW]);
        // A root that makes room for a larger grid is a pool again: the whole tree would take that room.
        const bool should_stream = resize_root || ResidentAtlasBudget::hlod_should_stream(whole_atlas_bytes, atlas_limit, whole_fits);
        if (streaming_unsupported != nullptr && (input->is_paged() || (should_stream && !state.hlod_committed_edit.is_valid()))) {
            // Not reached for a world a node submits: the node asks the same question of the same row and does not submit such a
            // world (gs_hlod_world_placement::transform_supported()). Never silent if it ever is.
            state.hlod_reason = streaming_unsupported;
            WARN_PRINT_ONCE(vformat("[GaussianSplatRenderer] The world is not drawn: the HLOD route cannot place it (%s).", state.hlod_reason));
            return Outcome::ROUTE_REFUSED;
        }
        // Package F1 (F-1): an edited world is served by the streamer ONLY (a whole-tree bundle packs the unedited payload and the
        // canonical copy is the unedited world). So a committed edit forces streaming, and where streaming is unsupported, or the
        // committed edit could not be laid over this capture (rebase refused), no route is built at all: the reason says so and
        // the next frame tries again, instead of building a route over the unedited data that would then blank for ever.
        String route_reason;
        const HlodRouteDecision route = decide_hlod_route(state.hlod_committed_edit.is_valid(), served->has_edits(), input->is_paged(),
                should_stream, streaming_unsupported, route_reason);
        if (route == HlodRouteDecision::REFUSE) {
            state.hlod_reason = route_reason;
            return Outcome::ROUTE_REFUSED; // An edited world the route cannot serve: Package F1 decides the frame (F-2).
        }
        const bool streaming = route == HlodRouteDecision::BUILD_STREAMED;
        if (refining && !streaming && rows_latched) {
            // The whole tree fits beside the small pool by now. This frame's light view cast its shadows from the pool, which draws
            // once more; the refinement stays due, and the next light view leaves the rows unlatched.
            request_unlatched_rows();
            rebuild_beside = false;
            state.hlod_pending_rebuild_reason = String();
            state.hlod_reason = "hlod_repriced_refine_postponed";
            r_retry = true;
            return Outcome::ROUTE_REFUSED;
        }
        if (streaming && !incoming_waits) { _drop_incoming_world(); }
        const uint32_t sort_capacity = relative_capacity;
        if (!ensure_sort_capacity(sort_capacity)) { return beside_brake(BrakeCause::SORT_ALLOCATION_FAILED); }
        // Sort allocation may have consumed headroom since route selection. Price the pool and reserve the
        // candidate against the live bytes, never the pre-sort measurement (including retired GPU buffers).
        if (!get_hlod_owned_byte_upper_bound(device_bytes)) {
            const String &provision_reason = input->is_paged() ? state.hlod_paged_provision_reason : state.hlod_provision_reason;
            state.hlod_reason = !provision_reason.is_empty() ? provision_reason : String("resource_ledger_warmup_or_unavailable");
            if (input->is_paged() && !provision_reason.is_empty()) { return Outcome::ROUTE_REFUSED; }
            return beside_brake(BrakeCause::RESOURCE_LEDGER_UNAVAILABLE);
        }
        repriced_measurement(device_bytes);
        uint32_t stream_records = 0;
        HlodNodeStreamer::Config stream_config = hlod_stream_config();
        HlodDrawHandoff handoff;
        bool bridge_root = false;
        uint64_t refine_reserve = UINT64_MAX; // HlodPendingCandidate::refine_reserve.
        uint64_t coarsest_reserve = UINT64_MAX; // The same for a pool of the coarsest cut that only G as a whole holds.
        uint64_t transition_bytes = 0; // A root beside a pool that no longer fits G itself: over it by at most this.
        bool awaiting_grid = false;
        uint64_t grid_credit = 0;
        uint64_t candidate_bytes = whole_candidate_bytes;
        uint64_t pool_reserve = UINT64_MAX;
        uint64_t pool_pixels = 0;
        const uint64_t reserve_before = state.hlod_repriced_reserve_bytes;
        const auto postpone_refinement = [&]() {
            if (resize_root) {
                // A root that fits after releasing the old pool need not fit
                // beside it. Retry once after a retirement window, then use
                // the normal release-first budget path for this destination.
                auto &resize = state.hlod_resize;
                if (!resize.retry.is_set() && state.hlod_route_ledger.retiring_bytes() != 0) {
                    resize.retry = gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame());
                } else {
                    resize.release_first = state.hlod_view_extent.allocated;
                }
            }
            state.hlod_repriced_reserve_bytes = reserve_before;
            state.hlod_repriced_refine_frame = gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame());
            state.hlod_repriced_refine_wait = state.hlod_repriced_refine_wait == 0 ? rd->get_frame_delay() + 1u
                    : MIN(state.hlod_repriced_refine_wait * 2u, gs_hlod_route_policy::ADMISSION_MAX_WAIT);
            ++state.hlod_repriced_refines_postponed;
            rebuild_beside = false;
            state.hlod_pending_rebuild_reason = String();
            state.hlod_reason = "hlod_repriced_refine_postponed";
            r_retry = true;
            return Outcome::ROUTE_REFUSED;
        };
        DeviceVramLedger::StreamedAtlasLimit stream_atlas;
        if (streaming) {
            // BV-17: a streamed atlas is priced against its share of the ledger limit, not the 2 GiB staging ceiling of a
            // one-shot upload (atlas_limit above still decides whether the whole tree fits and bounds a whole-tree bundle).
            const uint64_t page_bookkeeping_bytes = (uint64_t(hlod_max_pages_per_node(*input.ptr())) + 1u) * sizeof(uint32_t);
            const auto &tile = tile_renderer_state.renderer;
            const bool admitted = hlod_matching_admission(state, route_limit);
            hlod_reconcile_streamed_reserve(this, input, route_limit, relative_capacity);
            const uint32_t claim_pages = gs_hlod_budget::stream_claim_bound(route_limit, record_stride, stream_config.page_splats);
            auto pool_classes = state.hlod_budget_classes;
            uint64_t estimated_reserve = UINT64_MAX; // Of a pool priced by its view's measured cost: what the estimate would reserve.
            uint64_t growth_target = 0;
            uint64_t world_pages = 0; // The coarsest cut of the whole world: a wish. The minimum is what the views need.
            const uint64_t root_pages_min = hlod_coarsest_pages(state, *input.ptr(), &world_pages);
            if (admitted) {
                gs_hlod_budget::price_packed_objects(pool_classes.inputs, region.records, record_stride, row_count, sizeof(InstanceDataGPU));
                const Vector2i view = state.hlod_view_extent.allocated;
                if (view.x > 0 && view.y > 0) {
                    // F prices the requested extent at its full unmeasured rate. The
                    // physical resize separately retains the alignment slack in hlod_view_need.
                    uint64_t grid = hlod_view_bytes_for_size(Ref<TileRenderer>(), nullptr, nullptr, view, pool_pixels);
                    // Unless the admission shared the budget by the measured cost of this very view.
                    pool_classes.inputs.view_measured = pool_classes.inputs.view_measured && pool_classes.inputs.view_pixels == pool_pixels;
                    if (pool_classes.inputs.view_measured) { grid = pool_classes.inputs.view_bytes; }
                    // Admission can predate the sorter (24 B/record estimate) or already
                    // include transition leases from an earlier view. Price the installed
                    // sort and one main-view history. The physical price separately reserves
                    // the registered views and transition workspace.
                    if (!subsystem_state.sorting_pipeline->estimate_buffer_bytes(relative_capacity, pool_classes.inputs.sort_bytes)) {
                        if (refining) { return postpone_refinement(); }
                        state.hlod_reason = "resource_ledger_warmup_or_unavailable";
                        return beside_brake(BrakeCause::RESOURCE_LEDGER_UNAVAILABLE);
                    }
                    // The initial admission can predate the final splat cap. A
                    // power-of-two change in the projection capacity otherwise
                    // leaves a different reserve after the first re-admission.
                    pool_classes.inputs.splat_reserve = relative_capacity;
                    TileRenderer::get_hlod_scratch_reservation(relative_capacity, pool_classes.inputs.fixed_scratch_bytes,
                            pool_classes.inputs.scratch_bytes_per_record);
                    pool_classes.inputs.cpu_view_bytes = hlod_view_reservation_bytes(uint32_t(input->nodes.size()), 1u, false, claim_pages);
                    pool_classes.inputs.overlap_sort.workgroup_size = tile->get_hlod_overlap_sort_workgroup_size();
                    pool_classes.inputs.overlap_sort.key_bits = tile->get_hlod_overlap_sort_key_bits();
                    const uint32_t seed = tile->clamp_hlod_overlap_records(gs_hlod_bundle::world_overlap_seed_records(
                            input->leaf_count, hlod_overlap_seed_budget(input)));
                    if (!pool_classes.inputs.view_measured) {
                        // The admission takes a world at min(48, measured) bytes per pixel. Where the full rate leaves no room for the root,
                        // the pool is priced like that too, for the pixels it allocates (the admission rounds them up): else the world is
                        // admitted and never drawn (#2012).
                        const uint64_t root = gs_hlod_budget::sat_mul(root_pages_min, gs_hlod_budget::sat_add(gs_hlod_budget::sat_mul(stream_config.page_splats,
                                record_stride + pool_classes.inputs.scratch_bytes_per_record), page_bookkeeping_bytes));
                        if (gs_hlod_budget::pool_classes_for_view(pool_classes.inputs, grid, pool_pixels, seed).w < root) {
                            grid = MIN(grid, hlod_view_bytes_for_size(tile, subsystem_state.output_compositor.ptr(), rd, view, pool_pixels));
                        }
                    }
                    pool_classes = gs_hlod_budget::pool_classes_for_view(pool_classes.inputs, grid, pool_pixels, seed);
                    if (seed != UINT32_MAX) {
                        const uint32_t first_growth = tile->clamp_hlod_overlap_records(gs_hlod_bundle::world_demand_overlap_growth(seed + 1u));
                        growth_target = gs_hlod_budget::pool_growth_target(pool_classes, first_growth);
                        // The first common allocation may still need the
                        // camera's object estimate. A paged publication
                        // already owns its grid and sorter, even at the
                        // seed capacity. Never defer its atlas for them.
                        awaiting_grid = region.records && !tile->get_allocated_overlap_capacity();
                        const uint32_t target = hlod_overlap_target(state, tile, route_limit, seed);
                        if (target > first_growth) {
                            const uint64_t full = gs_hlod_budget::pool_growth_target(pool_classes, target);
                            uint64_t textures = 0, scratch = 0;
                            const auto &layout = state.hlod_requested_layout;
                            // Only the currently bound five textures and a reusable
                            // compositor entry of this exact layout count. Before
                            // provisioning (or for a second layout) pay full price.
                            if (layout.valid() && layout.extent == view && layout.device == rd->get_device_instance_id() &&
                                    layout.output == tile->get_hlod_grid_format() && full > growth_target) {
                                textures = tile->get_hlod_grid_texture_bytes(rd, view);
                                scratch = hlod_held_scratch(subsystem_state.output_compositor.ptr(), rd, layout);
                                grid_credit = pool_classes.inputs.view_measured ? 0u : gs_hlod_budget::pool_growth_credit(pool_pixels, textures, scratch, full - growth_target);
                            }
                            awaiting_grid |= !textures || !scratch || tile->get_allocated_overlap_capacity() < target;
                            pool_classes.inputs.view_bytes -= grid_credit;
                            pool_classes.inputs.overlap_records = target;
                            pool_classes = gs_hlod_budget::budget_classes(pool_classes.inputs);
                            growth_target = 0; // The full step is now in F.
                        }
                    }
                } else {
                    pool_classes = gs_hlod_budget::budget_classes(pool_classes.inputs);
                }
                pool_reserve = gs_hlod_budget::frame_class_reserve(pool_classes, gs_hlod_budget::sat_mul(region.records, record_stride), record_stride,
                        stream_config.page_splats, page_bookkeeping_bytes, growth_target, root_pages_min);
                if (pool_classes.inputs.view_measured) {
                    gs_hlod_budget::ClassInputs estimated = pool_classes.inputs;
                    estimated.view_bytes = hlod_view_bytes_for_size(Ref<TileRenderer>(), nullptr, nullptr, view, estimated.view_pixels);
                    estimated_reserve = gs_hlod_budget::frame_class_reserve(gs_hlod_budget::budget_classes(estimated), gs_hlod_budget::sat_mul(region.records, record_stride),
                            record_stride, stream_config.page_splats, page_bookkeeping_bytes, growth_target, root_pages_min);
                }
            }
            uint64_t frame_reserve = pool_reserve;
            // A pool built beside the accepted one takes its reserve over at its commit: a dropped one leaves nothing behind.
            const bool beside_build = rebuild_beside && !refining;
            const uint64_t class_reserve = frame_reserve;
            // The old atlas cannot grow. Price the new one alongside it, but never charge
            // the two reusable draw outputs twice. Keep the physical measurement for the ledger.
            if (refining && (state.hlod_attempt_view_need_bytes != 0 || (!resize_root && state.hlod_route_ledger.retiring_bytes() != 0) ||
                    !handoff.prepare(state.hlod_relative, rd, relative_capacity) || handoff.bytes > device_bytes)) {
                return postpone_refinement();
            }
            const uint64_t price_bytes = device_bytes - handoff.bytes;
            if (beside_build) {
                if (state.hlod_frame_over_budget_repricing || state.hlod_repriced_reserve_g == route_limit) {
                    refine_reserve = frame_reserve = frame_reserve == UINT64_MAX ? price_bytes : MAX(frame_reserve, price_bytes);
                }
            } else if (state.hlod_frame_over_budget_repricing) {
                // PR-11a-3c4 (C-B3): the pool of a route over G by its own bytes is priced from G minus the measurement (the
                // route's live bytes, its bundle released above); never above W where an admission under this G bounds it.
                // Kept for this G, so the re-priced bundle stays current (hlod_applied_pool_reserve).
                frame_reserve = frame_reserve == UINT64_MAX ? price_bytes : MAX(frame_reserve, price_bytes);
                state.hlod_repriced_reserve_bytes = frame_reserve;
                state.hlod_repriced_reserve_g = route_limit;
                state.hlod_repriced_refine_open = true;
            } else if (state.hlod_repriced_reserve_g == route_limit) {
                // A later attempt under a G that was re-priced prices from G minus its own measurement too, not the one of the
                // re-pricing: a tile grid a failed re-pricing released, or the bundle it released, is no longer in it (the
                // refinement, review H1). Never above W where an admission under this G bounds it; the reserve kept is the one
                // applied, so the contract check prices the same pool (hlod_applied_pool_reserve).
                frame_reserve = frame_reserve == UINT64_MAX ? price_bytes : MAX(frame_reserve, price_bytes);
                state.hlod_repriced_reserve_bytes = frame_reserve;
                if (state.hlod_repriced_refine_frame.is_set() && !refining) {
                    state.hlod_repriced_refine_frame = gs_hlod_route_clock::DeviceFrame();
                    state.hlod_repriced_refine_open = true;
                }
            }
            stream_atlas = hlod_streamed_atlas_limit(rd->get_device_memory_budget(), route_limit, atlas_override,
                    tile_renderer_state.renderer, relative_capacity, ledger.max_buffer_bytes(), frame_reserve);
            // Review P-M1: the ledger term of the page budget is G - (F not in the ledger yet) - live, so a first streamed load
            // leaves the frame class's room to the grid, overlap, compositor and caster allocated after it.
            // The view's grid and scratch are part of F and of the need added to price_bytes: counted once (#1716).
            // The first allocation must leave room for the original admission. A re-pricing
            // has the actual live overlap storage in the ledger already, and reserves for
            // the new grid and current CPU views, not an earlier grid or hypothetical peak.
            const bool repricing = admitted && (refine_reserve != UINT64_MAX || state.hlod_repriced_reserve_g == route_limit);
            auto physical_classes = repricing ? pool_classes : state.hlod_budget_classes;
            if (admitted) {
                // A whole-tree admission may still stream at publication. Count
                // its actual views and protect a larger old allocation until
                // commit_candidate clears the ViewSet with the old bundle.
                const uint32_t views = MAX<uint32_t>(frame_context_manager.get_hlod_view_set().view_count(), 1u);
                const uint32_t held_pages = state.hlod_stream_atlas_records / stream_config.page_splats;
                const uint64_t histories = hlod_view_reservation_bytes(uint32_t(input->nodes.size()), views, false, MAX(claim_pages, held_pages));
                const uint64_t cpu = hlod_mandatory_cpu_reservation_bytes(histories, 0u);
                if (repricing || cpu > physical_classes.inputs.cpu_view_bytes) {
                    physical_classes.inputs.cpu_view_bytes = cpu;
                    physical_classes = gs_hlod_budget::budget_classes(physical_classes.inputs);
                }
            }
            if (!repricing && grid_credit) {
                // Keep the first admission's peak and CPU reservations,
                // using the same proven grid cost as the page price.
                physical_classes.inputs.view_bytes = pool_classes.inputs.view_bytes;
                physical_classes = gs_hlod_budget::budget_classes(physical_classes.inputs);
            }
            if (resize_root) {
                // Both the live grid and the new compositor scratch are
                // already charged. No native grid will be allocated here.
                physical_classes.inputs.view_bytes = 0u;
                physical_classes = gs_hlod_budget::budget_classes(physical_classes.inputs);
            }
            const uint64_t outstanding_f_all = hlod_outstanding_frame_class(state, route_limit, &physical_classes);
            const uint64_t cpu = admitted ? physical_classes.inputs.cpu_view_bytes : 0u;
            const uint64_t outstanding_f = MAX(cpu, outstanding_f_all - MIN(outstanding_f_all, state.hlod_attempt_view_need_bytes));
            const uint64_t page_ledger_limit = route_limit > outstanding_f ? route_limit - outstanding_f : 0u;
            const uint64_t node_pages = hlod_world_pages(*served.ptr(), stream_config.page_splats);
            // Bytes of the relative bundle that do not scale with the atlas records or page tables.
            // The instance region (PR1b) is part of these fixed bytes: it sits at the atlas tail, so the page budget shrinks
            // by it and the ledger is never exceeded.
            const uint64_t minimum_table_bytes = hlod_page_table_bytes(*input.ptr(), 1) + hlod_page_owner_bytes(1);
            const uint64_t fixed_bytes = hlod_bundle_bytes(*input.ptr(), true, quantized, relative_capacity, row_count, region, 1) -
                    record_stride - minimum_table_bytes;
            // The frame scratch is admitted later from the same ledger headroom: reserve it here, or a ledger-bound
            // page budget leaves the scratch admission refusing every frame.
            uint64_t scratch_fixed = 0, scratch_per_record = 0;
            TileRenderer::get_hlod_scratch_reservation(relative_capacity, scratch_fixed, scratch_per_record);
            // Review P-H1 (PR #1677 round 1): price_bytes holds the fixed scratch the route already has live (HLOD_SCRATCH);
            // only the part a rebuild allocates anew is reserved beside it (a buffer that grows: its full new size, the old one
            // retires and stays measured). Reserving the full fixed scratch again counted a live scratch twice.
            scratch_fixed = tile_renderer_state.renderer->get_hlod_scratch_fixed_growth_bytes(relative_capacity,
                    hlod_smallest_pool_packs(state, *served.ptr(), pipeline_features_effective.enable_packed_stage_data, stream_config.page_splats, region.records), refining && admitted);
            hlod_note_root_pool(state, *input.ptr(), quantized, relative_capacity, row_count, region);
            // #1716: no room for the root next to what the requested view still allocates, but room without it: the view is what
            // does not fit, not the root. Refused by name before anything is built, and not a brake: a brake waits longer and
            // longer, this calculation is repeated by the next attempt, so bytes that still retire, a smaller view or a larger G
            // let the world draw at once. With objects the brake draws them (objects-only), and a re-pricing or a kept bundle
            // still has bytes of its own to release first: all three stay with the brake.
            const auto only_the_view_does_not_fit = [&]() {
                const uint64_t need = state.hlod_attempt_view_need_bytes;
                if (need == 0 || need > price_bytes || state.hlod_frame_over_budget_repricing || rebuild_beside || region.records != 0 ||
                        served->is_stale(0) || tile_renderer_state.renderer->get_provisioned_viewport() != Vector2i() ||
                        (director && director->get_instance_count_for_renderer(this) > 0)) { return false; }
                const uint64_t bytes = price_bytes - need;
                // A small tree that fits whole without the view's need holds its root as well.
                if (state.hlod_world_admission != gs_hlod_budget::WorldAdmission::STREAM && whole_atlas_bytes <= atlas_limit &&
                        ResidentAtlasBudget::hlod_candidate_fits(whole_candidate_bytes, bytes, route_limit, hlod_owned_cap_for(false, route_limit))) { return true; }
                const bool repriced = state.hlod_repriced_reserve_g == route_limit;
                const uint64_t reserve = !repriced ? class_reserve : (class_reserve == UINT64_MAX ? bytes : MAX(class_reserve, bytes));
                const auto atlas = hlod_streamed_atlas_limit(rd->get_device_memory_budget(), route_limit, atlas_override,
                        tile_renderer_state.renderer, relative_capacity, ledger.max_buffer_bytes(), reserve);
                return atlas.bound != DeviceVramLedger::StreamedAtlasBound::NO_LEDGER_SHARE &&
                        ResidentAtlasBudget::hlod_stream_page_budget_with_instances(atlas.bytes, 0, record_stride, stream_config.page_splats,
                                node_pages, fixed_bytes, hlod_owned_cap_for(true, route_limit),
                                route_limit > outstanding_f_all ? route_limit - outstanding_f_all : 0u, bytes, scratch_fixed,
                                scratch_per_record, page_bookkeeping_bytes) >= root_pages_min;
            };
            // Before the first view the window stands in for it. A world that fits beside a grid of that size and not beside the one its view
            // got, or not beside what the device holds, is refused as for a lowered budget (#2012). Another view, budget or object set admits it again.
            // Only for a view that was alone in this frame and the last: beside another one it is refused alone.
            const auto refuse_unfit_world = [&]() {
                const Vector2i asking = state.hlod_view_extent.allocated;
                if (!admitted || rebuild_beside || state.hlod_frame_over_budget_repricing || pool_pixels == 0 || hlod_two_view_sizes(state) ||
                        state.hlod_largest_view_size != asking || state.hlod_largest_view_size_before != asking) { return; }
                gs_hlod_budget::WorldDecision decision = admit_hlod_world(input, get_max_splats(), state.hlod_budget_g_setting_mb, asking);
                if (decision.kind == gs_hlod_budget::WorldAdmission::STREAM && state.hlod_route_ledger.retiring_bytes() == 0 && !hlod_root_fits_beside(0u)) {
                    decision.kind = gs_hlod_budget::WorldAdmission::REFUSED;
                    decision.refusal = gs_hlod_budget::WorldRefusal::COARSEST_CUT_EXCEEDS_WORLD_CLASS;
                    decision.classes.inputs.view_pixels = hlod_admission_pixels(asking); // Not the exact ones: the next frame would admit it again.
                }
                if (decision.kind == gs_hlod_budget::WorldAdmission::REFUSED) { apply_hlod_world_admission(input, decision); }
            };
            const auto refuse_view = [&]() {
                ++state.hlod_view_need_refusals;
                state.hlod_reason = "hlod_view_size_memory_limit";
                r_reason = state.hlod_reason;
                note_hlod_view_refusal(state.hlod_reason, state.hlod_route_ledger.retiring_bytes() == 0);
                return Outcome::ROUTE_REFUSED;
            };
            const bool returning = refining && admitted && pool_pixels != 0 && pool_pixels < state.hlod_pool_reserve_view_pixels;
            const auto no_larger_pool = [&]() {
                const Outcome outcome = postpone_refinement();
                // No retiree, no outstanding grid and no larger pool: keep the
                // physical cap, record this view's target and stop asking the
                // light views to give way until the price changes.
                if (admitted && state.hlod_route_ledger.retiring_bytes() == 0) {
                    if (returning) {
                        state.hlod_pool_reserve_view_pixels = pool_pixels;
                        state.hlod_pool_settled_room = UINT64_MAX; // Asked again when more room comes free.
                        if (pool_reserve <= state.hlod_pool_reserve_bytes) { state.hlod_pool_reserve_bytes = pool_reserve; }
                    }
                    state.hlod_repriced_refine_frame = gs_hlod_route_clock::DeviceFrame();
                }
                return outcome;
            };
            const uint64_t root_pages = root_pages_min;
            HlodPagePrice page_price;
            page_price.region_records = region.records;
            page_price.record_stride = record_stride;
            page_price.page_splats = stream_config.page_splats;
            page_price.node_pages = node_pages;
            page_price.root_pages = root_pages;
            page_price.fixed_bytes = fixed_bytes;
            page_price.owned_cap = hlod_owned_cap_for(true, route_limit);
            page_price.scratch_fixed = scratch_fixed;
            page_price.scratch_per_record = scratch_per_record;
            page_price.page_bookkeeping_bytes = page_bookkeeping_bytes;
            page_price.tail_percent = gs::settings::get_uint(ProjectSettings::get_singleton(),
                    "rendering/gaussian_splatting/hlod/object_tail_reservation_percent", 10u);
            // Use one price for an immediate replacement and for the feasibility
            // check after a temporary root. The latter never authorizes allocation.
            bool tail_overflow = false, tail_crowds_root = false;
            const auto page_plan_within = [&](uint64_t p_limit, uint64_t p_atlas, uint64_t p_live, uint64_t &r_tail, bool p_report) {
                return page_price.pages(p_limit, p_atlas, p_live, r_tail, p_report ? &tail_overflow : nullptr, p_report ? &tail_crowds_root : nullptr);
            };
            // The estimate of a view hides that the bundle's fixed bytes are not in the classes. Its measured cost does not: the pool then
            // leaves the margin itself, but never holds fewer pages than the estimate gives it.
            const auto page_plan = [&](uint64_t p_atlas, uint64_t p_live, uint64_t &r_tail, bool p_report) {
                if (estimated_reserve == UINT64_MAX) { return page_plan_within(page_ledger_limit, p_atlas, p_live, r_tail, p_report); }
                const auto estimated = hlod_streamed_atlas_limit(rd->get_device_memory_budget(), route_limit, atlas_override,
                        tile_renderer_state.renderer, relative_capacity, ledger.max_buffer_bytes(), estimated_reserve);
                uint64_t least_tail = r_tail;
                const uint64_t least = estimated.bound == DeviceVramLedger::StreamedAtlasBound::NO_LEDGER_SHARE ? 0u :
                        page_plan_within(page_ledger_limit, MIN(p_atlas, estimated.bytes), p_live, least_tail, false);
                // The pool that follows a lowered budget stands beside a grid and a storage that are there: it takes the pages that fit.
                // With the margin a budget that still holds everything would cost detail, for good: raising it builds no pool (#1939).
                const uint64_t margin = refining && state.hlod_pool_budget_lowered ? 0u : pool_classes.margin;
                const uint64_t planned = page_plan_within(page_ledger_limit - MIN(page_ledger_limit, margin), p_atlas, p_live, r_tail, p_report);
                if (least <= planned) { return planned; }
                r_tail = least_tail;
                return least;
            };
            const bool no_share = stream_atlas.bound == DeviceVramLedger::StreamedAtlasBound::NO_LEDGER_SHARE;
            uint64_t pages = no_share ? 0u : page_plan(stream_atlas.bytes, price_bytes, instance_payload.region.reserved_records, true);
            // The first pool of a world is priced beside what the world before it still holds, and by the worst case of a view that has
            // not drawn yet. Once the view stands and lacks pages, the pool may grow into the room that is left, once (#1900). A view of
            // measured cost leaves only what retires: a tenth of the budget is worth building the pool again.
            const bool room_follows = !pool_classes.inputs.view_measured || state.hlod_route_ledger.retiring_bytes() >= route_limit / 10u;
            if (admitted && !rebuild_beside && !refining && pool_pixels != 0 && pages < node_pages && room_follows) { pool_pixels = HLOD_POOL_PRICED_BESIDE; }
            // What becomes of the drawing pool (gs_hlod_budget::choose_pool). A pool of the coarsest cut goes beside it and is refined
            // once the old bytes are gone.
            if (rebuild_beside && !resize_root && state.hlod_relative.bytes <= device_bytes) {
                HlodDrawHandoff shared = handoff;
                if (!refining && !shared.prepare(state.hlod_relative, rd, relative_capacity)) { shared = HlodDrawHandoff(); }
                const uint64_t page_bytes = record_stride * stream_config.page_splats + page_bookkeeping_bytes;
                const uint64_t others = device_bytes - state.hlod_relative.bytes;
                gs_hlod_budget::PoolChange change;
                change.coarsest_pages = root_pages;
                change.coarsest_bytes = fixed_bytes + root_pages * page_bytes - shared.bytes;
                change.drawing_bytes = state.hlod_relative.bytes - shared.bytes; // The reused draw outputs stay.
                change.used_bytes = device_bytes;
                change.retiring_bytes = state.hlod_route_ledger.retiring_bytes();
                change.limit = route_limit;
                change.budget_lowered = admitted && !refining && (state.hlod_frame_over_budget_repricing || state.hlod_pool_reserve_g > route_limit);
                const uint64_t rest = others - MIN(others, change.retiring_bytes);
                const uint64_t after = rest + change.coarsest_bytes;
                auto target = hlod_streamed_atlas_limit(rd->get_device_memory_budget(), route_limit, atlas_override,
                        tile_renderer_state.renderer, relative_capacity, ledger.max_buffer_bytes(), pool_reserve == UINT64_MAX ? after : MAX(pool_reserve, after));
                uint64_t target_tail = 0;
                uint64_t target_pages = target.bound == DeviceVramLedger::StreamedAtlasBound::NO_LEDGER_SHARE ? 0u : page_plan(target.bytes, after, target_tail, false);
                if (target_pages < root_pages && hlod_root_fits_beside(0u)) {
                    // The shares of G leave less than the coarsest cut, though G holds it, as the budget check counts: it alone then.
                    target_pages = root_pages;
                    coarsest_reserve = rest;
                    target = hlod_streamed_atlas_limit(rd->get_device_memory_budget(), route_limit, atlas_override,
                            tile_renderer_state.renderer, relative_capacity, ledger.max_buffer_bytes(), rest);
                }
                change.beside_pages = pages;
                change.later_pages = refining && target_pages * stream_config.page_splats <= state.hlod_stream_atlas_records ? 0u : target_pages;
                if (refining) {
                    change.wanted_pages = returning && change.coarsest_bytes < change.drawing_bytes ? target_pages : 0u;
                } else {
                    const uint64_t raised = relative_capacity > state.hlod_relative_capacity ? relative_capacity / stream_config.page_splats : 0u;
                    change.wanted_pages = MAX(raised, state.hlod_streamer.is_valid() ? uint64_t(state.hlod_streamer->get_telemetry().pages_resident) : 0u);
                }
                pool_choice = gs_hlod_budget::choose_pool(change);
                if (pool_choice == gs_hlod_budget::PoolChoice::RELEASE_FIRST && state.hlod_transparent_order.yield_bytes != 0) {
                    // The world does not go dark for the order of transparent objects.
                    state.hlod_transparent_order.refuse(0u, OS::get_singleton()->get_ticks_msec());
                    pool_choice = gs_hlod_budget::PoolChoice::WAIT;
                }
                if (pool_choice == gs_hlod_budget::PoolChoice::COARSEST && asset_set_rebuild && pages < root_pages) {
                    pool_choice = gs_hlod_budget::PoolChoice::WAIT; // New objects that do not fit are refused, not paid with the detail.
                } else if (pool_choice == gs_hlod_budget::PoolChoice::COARSEST) {
                    const bool within = device_bytes <= route_limit && change.coarsest_bytes <= route_limit - device_bytes;
                    const uint64_t spare = (within ? route_limit - device_bytes : route_limit / 100u * gs_hlod_budget::MARGIN_PERCENT) - change.coarsest_bytes;
                    handoff = shared;
                    bridge_root = true;
                    pages = MIN(MIN(MAX(world_pages, root_pages), target_pages), root_pages + spare / page_bytes);
                    transition_bytes = within ? 0u : change.coarsest_bytes + (pages - root_pages) * page_bytes;
                    instance_payload.region.reserved_records = region.records;
                    if (no_share) { stream_atlas = target; }
                } else if (!refining && target_pages > pages) {
                    pool_pixels = HLOD_POOL_PRICED_BESIDE;
                }
            }
            if (no_share && !bridge_root) {
                if (refining) { return no_larger_pool(); }
                state.hlod_stream_atlas_limit_bytes = 0;
                state.hlod_stream_atlas_limit_bound = uint8_t(stream_atlas.bound);
                if (only_the_view_does_not_fit()) { return refuse_view(); }
                refuse_unfit_world();
                state.hlod_reason = "hlod_stream_atlas_no_ledger_share";
                return beside_brake(BrakeCause::STREAM_ATLAS_NO_LEDGER_SHARE);
            }
            // PR-11a-3c4 (C-B3, way (b)): the root is the minimal mandatory set of a streamed world (the complete coarse
            // fallback; HlodNodeStreamer::init() refuses a pool smaller than its run). A route re-priced for its own bytes over
            // G prices its pool from W, so the margin can leave less than the root; the root alone is then priced against G
            // minus the route's live bytes (the bundle released above), and the pool holds the root and nothing more. Optional
            // growth is 0: normal streaming refines the world later, within the pool.
            if (!rebuild_beside && pages < root_pages && state.hlod_frame_over_budget_repricing) {
                const auto root_atlas = hlod_streamed_atlas_limit(rd->get_device_memory_budget(), route_limit, atlas_override,
                        tile_renderer_state.renderer, relative_capacity, ledger.max_buffer_bytes(), price_bytes);
                const uint64_t root_budget = root_atlas.bound == DeviceVramLedger::StreamedAtlasBound::NO_LEDGER_SHARE ? 0u :
                        ResidentAtlasBudget::hlod_stream_page_budget_with_instances(root_atlas.bytes, region.records, record_stride,
                                stream_config.page_splats, node_pages, fixed_bytes, hlod_owned_cap_for(true, route_limit),
                                page_ledger_limit, price_bytes, scratch_fixed, scratch_per_record, page_bookkeeping_bytes);
                if (root_budget >= root_pages) {
                    pages = root_pages;
                    stream_atlas = root_atlas;
                    state.hlod_repriced_reserve_bytes = price_bytes; // The reserve this pool was priced with stays current.
                }
            }
            if (resize_root) {
                if (pages < root_pages || state.hlod_stream_atlas_records <= root_pages * stream_config.page_splats) {
                    return postpone_refinement();
                }
                bridge_root = true;
                pages = root_pages;
                instance_payload.region.reserved_records = region.records;
            }
            if (refining && !bridge_root && pages * stream_config.page_splats <= state.hlod_stream_atlas_records) { return no_larger_pool(); }
            // The first grid and its exact cost may only become available
            // in prepare_hlod_frame. Let the usual single refinement price
            // the final atlas after the grid is bound even without a brake.
            // Not in an edited world that draws nothing: what its views need is not known yet.
            const bool coarsest_known = state.hlod_committed_edit.is_null() || state.hlod_streamer.is_valid();
            bool provisional = bridge_root;
            if (awaiting_grid && !rebuild_beside && coarsest_known && pages > root_pages) {
                provisional = true;
                state.hlod_repriced_reserve_g = route_limit;
                state.hlod_repriced_reserve_bytes = frame_reserve;
                state.hlod_repriced_refine_open = true;
                pages = root_pages;
                instance_payload.region.reserved_records = region.records;
            }
            // Keep drawing the mandatory root while room for the final atlas is still held by
            // the previous grid. A second full-sized atlas may never fit alongside the first one.
            if (admitted && !rebuild_beside && coarsest_known && pages > root_pages &&
                    state.hlod_repriced_reserve_g == route_limit && state.hlod_repriced_refine_open &&
                    (state.hlod_attempt_view_need_bytes != 0 || state.hlod_route_ledger.retiring_bytes() != 0)) {
                provisional = true;
                pages = root_pages;
                instance_payload.region.reserved_records = region.records;
            }
            if (pages < root_pages && only_the_view_does_not_fit()) { return refuse_view(); }
            if (pages < root_pages) { refuse_unfit_world(); }
            // A pool without room for the root cannot draw the world: refused for memory (objects-only), never an allocation
            // failure of the streamer.
            if (pages > 0 && pages < root_pages) {
                state.hlod_reason = "hlod_candidate_memory_limit";
                return beside_brake(BrakeCause::CANDIDATE_MEMORY_LIMIT);
            }
            if (pages == 0 || pages * stream_config.page_splats > UINT32_MAX) {
                const bool atlas_bound = whole_atlas_bytes > atlas_limit;
                state.hlod_reason = atlas_bound ? "hlod_existing_atlas_limit" : "hlod_candidate_memory_limit";
                return beside_brake(atlas_bound ? BrakeCause::EXISTING_ATLAS_LIMIT : BrakeCause::CANDIDATE_MEMORY_LIMIT);
            }
            // An intermediate root intentionally stores the exact object
            // region. Only a final layout can fall back from a fixed tail.
            if (!provisional && tail_overflow) {
                hlod_warn_tail_overflow(state, instance_asset_generation);
            } else if (!provisional && tail_crowds_root) {
                WARN_PRINT_ONCE("HLOD tail reservation cannot leave a complete root run; using the legacy full rebuild layout.");
            }
            stream_config.atlas_pages = uint32_t(pages);
            stream_config.quantized = quantized;
            stream_config.position_bits = position_bits;
            stream_config.scale_bits = scale_bits;
            stream_records = uint32_t(pages * stream_config.page_splats);
            candidate_bytes = hlod_bundle_bytes(*input.ptr(), true, quantized, relative_capacity, row_count, region, stream_records);
        } else if (whole_atlas_bytes > atlas_limit) {
            state.hlod_reason = "hlod_existing_atlas_limit";
            return beside_brake(BrakeCause::EXISTING_ATLAS_LIMIT);
        }
        // Same decision as hlod_candidate_fits(): the HLOD-owned cap on the candidate, then the ledger. The reservation holds
        // until this block ends, on every path; the measurement after the build carries whatever was allocated.
        ledger.observe_device_bytes(transition_bytes ? MIN(device_bytes, route_limit - transition_bytes) : device_bytes);
        DeviceVramLedger::ScopedReservation candidate_reservation(ledger, DeviceVramLedger::POOL);
        bool seam_refused = false;
#ifdef TESTS_ENABLED
        seam_refused = test_hlod_publication_refuses(3);
#endif
        const bool over_owned_cap = candidate_bytes > hlod_owned_cap_for(streaming, route_limit);
        const bool over_cpu = state.hlod_prepared_snapshot.is_valid() && state.hlod_prepared_snapshot != input &&
                input->owned_cpu_bytes > GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT - state.hlod_prepared_snapshot->owned_cpu_bytes;
        if (seam_refused || over_owned_cap || over_cpu || candidate_bytes < handoff.bytes ||
                !candidate_reservation.acquire(candidate_bytes - handoff.bytes)) {
            if (refining) { return postpone_refinement(); }
            state.hlod_reason = "hlod_candidate_memory_limit";
            candidate_reservation.release();
            // Refused only together with the kept bundle (device bytes, or the CPU limit of a changed snapshot): that one is released
            // and the attempt retried without it.
            const uint64_t kept_bytes = rebuild_beside ? state.hlod_relative.bytes : 0u;
            const bool cpu_alone_fits = input->owned_cpu_bytes <= GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT;
            if (rebuild_beside && p_retry_allowed && !seam_refused && !over_owned_cap && cpu_alone_fits &&
                    kept_bytes <= device_bytes && candidate_bytes <= route_limit && device_bytes - kept_bytes <= route_limit - candidate_bytes) {
                if (keep_drawing()) { return Outcome::PUBLISHED; }
                release_hlod_resources();
                rebuild_beside = false;
                state.hlod_reason = "hlod_candidate_release_first";
                r_retry = true;
                return Outcome::ROUTE_REFUSED;
            }
            return beside_brake(BrakeCause::CANDIDATE_MEMORY_LIMIT);
        }
        HlodBundle relative;
        // Every world builds only the relative bundle (PR-11a-1 deleted the canonical full-leaf copy, path (c)).
        // The bundle is identified by the CAPTURED snapshot (their generation is its object id, which the prepared-contract check
        // compares), never by the edited one: an edited snapshot is a different object and the contract would never be current.
        // Edited worlds always stream (decide_hlod_route), so the whole-tree builder never sees one; refuse loudly if it ever does.
        if (!streaming && served->has_edits()) {
            state.hlod_reason = "hlod_edit_requires_streamed_route";
            candidate_reservation.release();
            return beside_brake(BrakeCause::EDIT_REQUIRES_STREAMED_ROUTE);
        }
        const HlodWorld input_world = HlodWorld::of(input);
        const bool built = hlod_build_bundle(this, rd, input_world, true, quantized, relative_capacity, position_bits, scale_bits, rows,
                instance_payload, relative, streaming, stream_records, nullptr, handoff.bytes ? &handoff : nullptr, &state.hlod_incoming,
                rebuild_beside ? &state.hlod_relative : nullptr);
        state.hlod_instance_region_extensions += uint64_t(built && instance_payload.takes_over);
        if (state.hlod_incoming.packed && !state.hlod_incoming.packed->data->is_paged()) { _drop_incoming_world(); } // Used up, or its atlas did not fit.
        if (built && streaming && served != input) {
            // An edited leaf may be larger than every captured one (up to 16,384 splats).
            relative.buffers.max_chunk_splats = hlod_dispatch_extent_for(relative.buffers.max_chunk_splats, *served.ptr());
        }
        // Candidate lifetime mirrors ResourceState: streamer drain precedes store
        // shutdown even on partial initialization or a failed readiness recheck.
        std::unique_ptr<PayloadPageStore> page_store;
        Ref<HlodNodeStreamer> streamer;
        auto discard_streamer = [&]() {
            if (streamer.is_valid()) {
                streamer->shutdown();
                streamer.unref();
            }
            if (page_store) {
                page_store->shutdown();
                page_store.reset();
            }
        };
        if (built && streaming) {
            const bool initialized = hlod_start_streamer(served, stream_config, uint64_t(input->get_instance_id()), rd->get_device_instance_id(), page_store, streamer);
            if (!initialized) {
                discard_streamer();
            } else {
                streamer->follow_views(state.hlod_streamer.is_valid() ? *state.hlod_streamer.ptr() : *streamer.ptr());
            }
        }
        if (!built || (streaming && streamer.is_null())) {
            const bool binding_range_refused = relative.binding_range_refused;
            discard_streamer();
            release_hlod_bundle(relative);
            state.hlod_reason = binding_range_refused ? "hlod_storage_buffer_range_exceeded" : "hlod_candidate_allocation_failed";
            candidate_reservation.release();
            if (refining) { return postpone_refinement(); }
            return beside_brake(BrakeCause::CANDIDATE_ALLOCATION_FAILED); // B2: practically no hold here (see above).
        }
        const SortBufferHandles handles = subsystem_state.sorting_pipeline->get_buffer_handles();
        uint64_t after_bytes = UINT64_MAX;
        if (!get_hlod_owned_byte_upper_bound(after_bytes)) { after_bytes = UINT64_MAX; }
        repriced_measurement(after_bytes);
        // PR-11a-3b-1: the readiness check is split. An identity or generation that moved while the candidate was built
        // (snapshot, device, sorter, rows, assets, grading, quantization, owner) discards the candidate and rebuilds once in
        // this frame; missing sort buffers or a route over its byte limit are not cured by a rebuild and keep the key below.
        const bool identity_changed =
#ifdef TESTS_ENABLED
                test_hlod_publication_refuses(5) ||
#endif
                !input->is_current() || input != state.hlod_snapshot || input->source_data != get_scene_state().gaussian_data ||
                rd != get_device_state().rd || subsystem_state.sorting_pipeline->get_sort_resource_device() != rd ||
                instance_generation != hlod_row_generation(director) ||
                instance_asset_generation != hlod_admitted_asset_generation(director) ||
                !object_detail_current(this, instance_payload.region, uint64_t(input->get_instance_id()), quantized) ||
                !hlod_settings_current(state, grading_generation, owner_key, quantized, position_bits, scale_bits, quantize_scales);
        if (identity_changed && p_retry_allowed) {
            discard_streamer();
            release_hlod_bundle(relative);
            state.hlod_reason = "hlod_candidate_identity_changed";
            if (refining) { return postpone_refinement(); }
            r_retry = true;
            return Outcome::ROUTE_REFUSED;
        }
        if (identity_changed || !handles.valid || handles.capacity < sort_capacity ||
                after_bytes > (transition_bytes ? gs_hlod_budget::sat_add(MAX(route_limit, device_bytes), transition_bytes) : route_limit)) {
            discard_streamer();
            release_hlod_bundle(relative);
            state.hlod_reason = "hlod_candidate_readiness_or_memory_failed";
            candidate_reservation.release();
            if (refining && !identity_changed && handles.valid && handles.capacity >= sort_capacity) { return postpone_refinement(); }
            // PR-11a-3b-2: a second identity change in one frame, or sort buffers / bytes a rebuild does not cure.
            return beside_brake(identity_changed ? BrakeCause::SAME_FRAME_REBUILD_FAILED : BrakeCause::CANDIDATE_READINESS_OR_MEMORY_FAILED);
        }
        PendingCandidate candidate;
        candidate.active = true;
        candidate.relative = relative;
        relative = HlodBundle();
        candidate.streaming = streaming;
        candidate.stream_records = stream_records;
        candidate.pool_reserve = pool_reserve;
        candidate.pool_reserve_g = route_limit;
        candidate.pool_pixels = pool_pixels;
        candidate.stream_atlas_bytes = streaming ? stream_atlas.bytes : 0u;
        candidate.stream_atlas_bound = uint8_t(streaming ? stream_atlas.bound : DeviceVramLedger::StreamedAtlasBound::NONE);
        candidate.page_store = std::move(page_store);
        candidate.streamer = streamer;
        candidate.snapshot = input;
        candidate.edited = served->has_edits();
        candidate.device_id = rd->get_device_instance_id();
        candidate.raw_asset_generation = director ? director->get_instance_asset_generation_for_renderer(this) : 0u;
        candidate.instance_generation = instance_generation;
        candidate.instance_asset_generation = instance_asset_generation;
        candidate.rows = row_count;
        candidate.region = instance_payload.region;
        candidate.row_data = rows;
        candidate.row_keys = row_keys;
        candidate.relative_capacity = relative_capacity;
        candidate.sort_capacity = sort_capacity;
        candidate.grading_generation = grading_generation;
        candidate.owner_key = owner_key;
        candidate.quantized = quantized;
        candidate.position_bits = position_bits;
        candidate.scale_bits = scale_bits;
        candidate.quantize_scales = quantize_scales;
        candidate.borrows_outputs = handoff.bytes != 0;
        candidate.bridge_root = bridge_root;
        candidate.refinement = refining && !bridge_root;
        candidate.resize_shrink = resize_root;
        candidate.refine_reserve = coarsest_reserve != UINT64_MAX && bridge_root ? coarsest_reserve
                : refining && !resize_root ? state.hlod_repriced_reserve_bytes : !bridge_root ? refine_reserve
                : pool_reserve == UINT64_MAX ? device_bytes - handoff.bytes : pool_reserve;
        candidate.start_usec = gs_hlod_route_clock::WallTime(OS::get_singleton()->get_ticks_usec());
        candidate.rebuild_reason = state.hlod_pending_rebuild_reason;
        state.hlod_candidate_build_usec_last = candidate.start_usec.since(gs_hlod_route_clock::WallTime(candidate_start));
        // Ready-Commit: a streamed candidate starts with an empty atlas and is committed only with its root. Until then the
        // accepted bundle draws, by the contract it was accepted with (the assets the candidate adds are held out), and the
        // candidate is polled once per frame and committed at the start of the first frame its root is resident.
        if (streaming && rebuild_beside && !refining && director && !streamer->is_base_resident()) {
            const LocalVector<uint64_t> added = hlod_added_assets(state.hlod_instance_region, candidate.region);
            if (gs_hlod_bundle::can_reuse_instance_region(state.hlod_instance_region, candidate.region, added)) {
                candidate.assets = added;
                state.hlod_pending_candidate = std::move(candidate);
                candidate = PendingCandidate();
                if (hold_kept_bundle()) {
                    poll_pending_candidate();
                    return Outcome::PUBLISHED;
                }
                if (!state.hlod_pending_candidate.active) {
                    // The publication failed and released both.
                    rebuild_beside = false;
                    state.hlod_reason = "hlod_candidate_identity_changed";
                    r_retry = p_retry_allowed;
                    return p_retry_allowed ? Outcome::ROUTE_REFUSED : beside_brake(BrakeCause::SAME_FRAME_REBUILD_FAILED);
                }
                // The kept bundle cannot draw (another change than the settings): the root is loaded in this frame.
                candidate = std::move(state.hlod_pending_candidate);
                state.hlod_pending_candidate = PendingCandidate();
                candidate.assets.clear();
            }
        }
        const bool world_released_by_repricing = state.hlod_repriced_reserve_g == route_limit && !rebuild_beside;
        // The accepted bundle of this world cannot draw any more (released first): the root is loaded in this frame, inside the
        // pool priced above and within a time bound. A root that misses it is counted and streams in. A first load replaces
        // nothing and streams its root in as well.
        const bool replaces = state.hlod_committed_world == uint64_t(input->get_instance_id()) || state.hlod_repriced_reserve_g == route_limit;
        if (streaming && replaces && !candidate.streamer->is_base_resident()) {
            HlodNodeStreamer::Buffers buffers;
            buffers.atlas = candidate.relative.buffers.atlas_gaussian_buffer;
            buffers.page_table = candidate.relative.buffers.hlod_page_table_buffer;
            buffers.page_owner = candidate.relative.buffers.hlod_page_owner_buffer;
            buffers.chunk_meta = candidate.relative.buffers.chunk_meta_buffer;
            buffers.quantization = candidate.relative.buffers.quantization_buffer;
            buffers.invalidate_content_range = hlod_invalidate_content_range;
            buffers.invalidation_context = this;
            // The pending candidate's counters (never blocking, review B1) stay its own; a failed prime is counted with them.
            const uint64_t prime_start = OS::get_singleton()->get_ticks_usec();
            if (!candidate.streamer->prime_root_now(rd, buffers, HLOD_REPRICED_ROOT_MAX_USEC)) { ++state.hlod_candidate_root_prime_failures; }
            // Review P-M1: the hitch the synchronous root costs (render stats hlod_repriced_root_prime_usec_last / _max).
            state.hlod_repriced_root_prime_usec_last = OS::get_singleton()->get_ticks_usec() - prime_start;
            state.hlod_repriced_root_prime_usec_max = MAX(state.hlod_repriced_root_prime_usec_max, state.hlod_repriced_root_prime_usec_last);
        }
        if (refining) {
            if (streaming && !candidate.streamer->is_base_resident()) { // A whole tree has no streamer and is complete.
                candidate.streamer->shutdown();
                if (candidate.page_store) { candidate.page_store->shutdown(); }
                release_hlod_bundle(candidate.relative);
                return postpone_refinement();
            }
            if (rows_latched && state.hlod_resize.eligible) {
                // Keep both bundles alive until this camera has drawn a cut
                // shared with the primed candidate. No ownership changes in
                // the server frame whose shadow passes used the old atlas.
                candidate.resize_frame = state.hlod_requested_view_server_frame;
                candidate.resize_build = state.hlod_bundle_builds;
                state.hlod_repriced_reserve_bytes = reserve_before;
                state.hlod_pending_candidate = std::move(candidate);
                if (publish_hlod_bundle(false)) { return published(); }
                hlod_drop_pending_candidate(this, false);
                return postpone_refinement();
            }
        }
        // Review H1, #1716: refine once after a pool was priced beside retiring bytes,
        // including one built on a later retry. A failed refinement keeps drawing the old pool.
        if (streaming && state.hlod_repriced_refine_open && (state.hlod_frame_over_budget_repricing || world_released_by_repricing)) {
            state.hlod_repriced_refine_open = false;
            state.hlod_repriced_refine_wait = 0;
            state.hlod_repriced_refine_frame = gs_hlod_route_clock::DeviceFrame(rd->get_captured_timestamps_frame());
            state.hlod_repriced_refine_retiring_bytes = state.hlod_route_ledger.retiring_bytes();
        }
        // Only now replace complete old bundles, the one kept for this rebuild included (PR-11a-3c1). No candidate wrote any
        // old RID.
        rebuild_beside = false;
        commit_hlod_candidate(candidate);
    }
    if (!publish_hlod_bundle(false)) { // Recheck after allocation before publication.
        return beside_brake(BrakeCause::PUBLICATION_FAILED);
    }
    return published();
}


bool GaussianSplatRenderer::hlod_world_route_available() const {
    const auto &state = get_resource_state();
    const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    // PR-11a-3c3 (plan section 2.3): a world whose admission against G was refused is not on the route (objects-only, every
    // caller): the error state of a first load, loud at load, until the snapshot, G, max_splats or the objects change.
    if (state.hlod_world_admission == gs_hlod_budget::WorldAdmission::REFUSED && state.hlod_snapshot.is_valid() &&
            state.hlod_world_admission_refused_snapshot == uint64_t(state.hlod_snapshot->get_instance_id())) { return false; }
    return state.hlod_snapshot.is_valid() && director &&
            director->has_hlod_world_submission(this, state.hlod_owner_key);
}

GaussianSplatRenderer::HlodPublishOutcome GaussianSplatRenderer::hlod_emergency_brake(gs_hlod_route_exit::BrakeCause p_cause, String &r_reason,
        bool p_allow_hold, bool p_allow_objects_only) {
    using gs_hlod_route_exit::BrakeAction;
    using gs_hlod_route_exit::Outcome;
    auto &state = get_resource_state();
    const char *cause = gs_hlod_route_exit::brake_cause_name(p_cause);
    ERR_FAIL_NULL_V(cause, Outcome::ROUTE_REFUSED);
    state.hlod_last_brake_cause = p_cause; // PR-11a-3c4: the backoff latch repeats this brake while it waits.
    state.hlod_last_brake_allow_hold = p_allow_hold;
    state.hlod_last_brake_allow_objects_only = p_allow_objects_only;
    using gs_hlod_route_exit::BrakeCause;
    if (p_cause == BrakeCause::CANDIDATE_MEMORY_LIMIT || p_cause == BrakeCause::EXISTING_ATLAS_LIMIT || p_cause == BrakeCause::STREAM_ATLAS_NO_LEDGER_SHARE) {
        hlod_give_up_transparent_order();
    }
#ifdef TESTS_ENABLED
    if (test_hlod_before_emergency_brake) {
        std::function<void()> hook = test_hlod_before_emergency_brake;
        test_hlod_before_emergency_brake = nullptr;
        hook();
    }
    state.hlod_test_brake_saw_stale_bundle = state.has_hlod_prepared_bundle() && !is_hlod_prepared_contract_current();
#endif
    // hlod_reason keeps the concrete cause the site set (the paged and runtime keys stay stable); the brake adds its own.
    const String concrete = state.hlod_reason;
    state.hlod_emergency_brake_reason = String(gs_hlod_route_exit::BRAKE_REASON_PREFIX) + cause;
    ++state.hlod_emergency_brake_frames;
    state.hlod_active = state.hlod_frame_active = false;
    if (!state.hlod_emergency_brake_warned_causes.has(cause)) {
        state.hlod_emergency_brake_warned_causes.insert(cause);
        WARN_PRINT(vformat("[GaussianSplatRenderer] HLOD emergency brake (%s): the route refused this frame's publication (%s). "
                           "It holds a current bundle, else draws the node instances without the world, else draws nothing; "
                           "never another route. See the render stats hlod_emergency_brake_reason and hlod_emergency_brake_frames.",
                cause, concrete));
    }
    r_reason = concrete;
    // A frame that latched its shadow rows publishes the bundle they name, or nothing (the shadow refusal of the caller takes it).
    const bool shadow_bound = hlod_shadow_rows_latched() || hlod_shadow_colour_refused();
    const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    // A retained objects-only bundle (the world path keeps it, #1670 review M1) is not held as the world's: the objects-only
    // branch below reuses it while it is current.
    const bool retained_objects_only = state.hlod_objects_only && p_allow_objects_only;
    const bool contract_current = p_allow_hold && !hlod_shadow_colour_refused() && !retained_objects_only && state.has_hlod_prepared_bundle() &&
            (shadow_bound ? hlod_prepared_contract_change().action == gs_hlod_bundle::ContractChangeAction::ROWS_ONLY : is_hlod_prepared_contract_current());
    const bool nodes = p_allow_objects_only && !shadow_bound && director && director->get_instance_count_for_renderer(this) > 0;
    BrakeAction action = gs_hlod_route_exit::brake_action(contract_current, nodes, hlod_edit_committed_here());
    if (action == BrakeAction::HELD) {
        // Owner decision 8 allows holding only a bundle whose contract is still current (B2): never a stale one.
        if (publish_hlod_bundle(false)) {
            state.hlod_frame_active = false;
            state.hlod_cpu_prepare_usec = 0;
            state.hlod_reason = concrete;
            state.hlod_emergency_brake_action = gs_hlod_route_exit::brake_action_name(action);
            return Outcome::PUBLISHED;
        }
        action = gs_hlod_route_exit::brake_action(false, nodes, hlod_edit_committed_here());
    }
    if (action == BrakeAction::OBJECTS_ONLY) {
        HlodObjectsOnlyRequest request;
        request.omit_world = hlod_world_route_available();
        String objects_reason;
        if (try_publish_hlod_objects_only_contract(objects_reason, request) > 0) {
            state.hlod_emergency_brake_action = gs_hlod_route_exit::brake_action_name(action);
            return Outcome::PUBLISHED;
        }
        action = BrakeAction::EMPTY;
    }
    // Owner decision 16: a brake that draws nothing although the scene has objects darkens them; counted per publication.
    const bool objects_dark = director && director->get_instance_count_for_renderer(this) > 0;
    state.hlod_objects_dark_frames += objects_dark ? 1u : 0u;
    // The nodes warn only when it lasts: freed memory comes back a few frames later, and the objects with it.
    static constexpr uint32_t DARK_STREAK_TO_WARN = 30;
    RenderingDevice *rd = get_device_state().rd;
    if (objects_dark && rd && (p_cause == BrakeCause::CANDIDATE_MEMORY_LIMIT || p_cause == BrakeCause::EXISTING_ATLAS_LIMIT) &&
            ++state.hlod_objects_dark_streak >= DARK_STREAK_TO_WARN) {
        gs_hlod_bundle::UndrawnObjects undrawn;
        undrawn.all_over_memory = true;
        undrawn.memory_limit = hlod_objects_only_cap_for(hlod_route_limit_of(state, rd));
        if (p_cause == BrakeCause::EXISTING_ATLAS_LIMIT) {
            const uint32_t atlas_override = gs::settings::get_uint(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u);
            undrawn.memory_limit = MIN(undrawn.memory_limit, hlod_route_ledger(state, rd).atlas_limit(atlas_override));
        }
        MutexLock lock(state.hlod_instance_refusal_mutex);
        hlod_set_undrawn_objects(state, undrawn);
    }
    state.hlod_active = state.hlod_frame_active = false;
    state.hlod_reason = concrete;
    state.hlod_emergency_brake_action = gs_hlod_route_exit::brake_action_name(BrakeAction::EMPTY);
    return Outcome::ROUTE_REFUSED;
}

// Lane G (audit Codex-4): G binds a route without a world too. A world takes the setting over only with its admission
// (apply_hlod_world_admission, review K-M1), so with no world installed nothing ever read it: a scene of node instances only
// priced with the device limit L whatever route_vram_budget_mb said. With no world, the setting applies as it reads.
static void hlod_adopt_route_budget_without_world(GaussianSplatRenderer *p_renderer) {
    auto &state = p_renderer->get_resource_state();
    RenderingDevice *rd = p_renderer->get_device_state().rd;
    if (!rd || state.hlod_snapshot.is_valid()) { return; }
    ProjectSettings *ps = ProjectSettings::get_singleton();
    const int64_t setting = ps ? int64_t(gs::settings::get_int(ps, gs_hlod_budget::ROUTE_VRAM_BUDGET_SETTING, 0)) : 0;
    if (setting == state.hlod_budget_g_setting_mb) { return; }
    const uint64_t device_limit = DeviceVramLedger::gs_limit_for_device(rd->get_device_memory_budget(), GaussianSplatHlodRuntimeData::UNKNOWN_HEAP_GS_BYTE_LIMIT);
    state.hlod_budget_g_setting_mb = setting;
    state.hlod_budget_g_source = gs_hlod_budget::route_budget(setting, device_limit).source;
    state.hlod_budget_g_refused_setting_mb = -1;
    hlod_route_ledger(state, rd);
}

int GaussianSplatRenderer::try_publish_hlod_objects_only_contract(String &r_reason, HlodObjectsOnlyRequest &r_request) {
    using gs_hlod_route_exit::BrakeCause;
    auto &state = get_resource_state();
    hlod_adopt_route_budget_without_world(this);
    r_request.applies = false;
    r_request.retry = false;
    r_request.no_render_target = false;
    r_request.brake = false;
    r_request.brake_cause = BrakeCause::COUNT;
    // A refusal by a resource: the caller's emergency brake names the cause (PR-11a-3b-2).
    auto brake = [&](BrakeCause p_cause) {
        r_request.brake = true;
        r_request.brake_cause = p_cause;
        return 0;
    };
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director) {
        if (state.hlod_objects_only) { release_hlod_resources(); }
        return 0;
    }
    // The generations the bundle records are read BEFORE its rows are collected (as the world publisher does): a node edited
    // in between then leaves the recorded generation behind the director's, so the readiness check below refuses the
    // candidate or the next refresh_hlod_instance_rows() re-uploads the rows. Read after, the old rows would carry the new
    // generation and never be uploaded again (Codex P1 on #1571).
    const uint64_t instance_generation = hlod_row_generation(director);
    const uint64_t instance_asset_generation = hlod_admitted_asset_generation(director);
    // The rows this bundle would hold: an empty row 0, then the visible node instances with data (the director's rule).
    gs_hlod_bundle::Rows rows;
    LocalVector<uint64_t> row_keys;
    hlod_build_admitted_rows(director, rows.instances, rows.grading, rows.asset_ids, row_keys, true);
#ifdef TESTS_ENABLED
    if (test_hlod_objects_only_after_rows) {
        std::function<void()> hook = test_hlod_objects_only_after_rows;
        test_hlod_objects_only_after_rows = nullptr;
        hook();
    }
#endif
    gs_hlod_objects_only::Inputs inputs;
    // The caller found the world path closed, or (PR-11a-3b-2) asks for the node instances without the world it cannot serve.
    inputs.world_route = r_request.omit_world && hlod_world_route_available();
    inputs.edit_omits_world = r_request.omit_world;
    inputs.node_rows = rows.count() > 0 ? rows.count() - 1u : 0u;
    inputs.world_submission = director->get_world_submission_hlod_reason_for_renderer(this, inputs.submission_reason,
            &inputs.world_renderable);
    inputs.snapshot = state.hlod_snapshot.is_valid();
    const gs_hlod_objects_only::Plan plan = gs_hlod_objects_only::plan(inputs);
    if (!plan.objects_only) {
        if (state.hlod_objects_only) { release_hlod_resources(); }
        state.hlod_world_producer_reason = String();
        return 0;
    }
    r_request.applies = true;
    // Owner decision 9 (PR-11a-3b-2): a frame without a usable render target is refused before anything is built.
    if (state.hlod_frame_without_render_target) {
        r_request.no_render_target = true;
        state.hlod_reason = HLOD_VIEW_NO_RENDER_TARGET;
        return 0;
    }
    state.hlod_world_producer_reason = plan.world_reason;
    // An omitted world is reported by its caller's reason (the edit blank or the emergency brake), not as a missing snapshot.
    if (!r_request.omit_world && !plan.world_reason.is_empty() && state.hlod_world_producer_warned_reason != plan.world_reason) {
        state.hlod_world_producer_warned_reason = plan.world_reason;
        WARN_PRINT(vformat("[GaussianSplatRenderer] The world draws nothing next to the node instances (%s): it has no HLOD runtime "
                           "snapshot, so the scene's objects take the HLOD route alone. The canonical routes did not draw it next to "
                           "nodes either. See the render stats hlod_world_producer_reason and hlod_world_producer_dropped_frames.",
                plan.world_reason));
    }
    auto published = [&]() {
        if (!publish_hlod_bundle(false)) { return 0; } // Recheck after allocation before publication.
        state.hlod_frame_active = false;
        state.hlod_cpu_prepare_usec = 0;
        state.hlod_reason = "prepared_awaiting_view_admission";
        r_reason = String();
        return 1;
    };
    if (state.hlod_objects_only && is_hlod_prepared_contract_current()) {
        state.hlod_objects_only_omits_world = r_request.omit_world;
        return published() ? 1 : brake(BrakeCause::PUBLICATION_FAILED);
    }
    if (state.has_hlod_prepared_bundle()) { release_hlod_resources(); }
    RenderingDevice *rd = get_device_state().rd;
    if (!rd || subsystem_state.sorting_pipeline.is_null() || subsystem_state.sorting_pipeline->get_sort_resource_device() != rd) {
        state.hlod_reason = "hlod_current_device_or_sort_resources_unavailable";
        return 0;
    }
    const bool quantized = g_quantization_config.per_chunk_quantization;
    const uint32_t position_bits = MIN(g_quantization_config.position_bits, GS_QUANTIZED_BITS_MAX);
    const uint32_t scale_bits = MIN(g_quantization_config.scale_bits, GS_QUANTIZED_BITS_MAX);
    const bool quantize_scales = g_quantization_config.quantize_scales;
    const uint64_t grading_generation = state.instance_grading_defaults_generation.load(std::memory_order_relaxed);
    const uint64_t owner_key = state.hlod_owner_key;
    LocalVector<InstanceAssetRegistration> registered;
    hlod_collect_admitted_assets(director, registered);
    HlodInstancePayload instance_payload;
    String pack_reason;
    if (!hlod_pack_instance_assets(registered, rows, 0u, quantized,
                object_detail_budget(this, 0, quantized), instance_payload, pack_reason)) {
        state.hlod_reason = pack_reason;
        return brake(BrakeCause::ROWS_UNAVAILABLE);
    }
    const gs_hlod_bundle::InstanceRegion &region = instance_payload.region;
    if (const char *rows_reason = gs_hlod_bundle::rows_refusal(rows, 0u, region)) {
        state.hlod_reason = rows_reason;
        return brake(BrakeCause::ROWS_UNAVAILABLE);
    }
    // No world floor without a world (P0 absent): the rows may fill the view cap. PR-11a-3c2 (M-c2-4 wiring): sized from the
    // objects-only reserve, so a max_splats change inside it rebuilds nothing.
    const uint32_t relative_capacity = hlod_splat_capacity(0u, HLOD_OBJECTS_ONLY_RESERVE_KEY, region, false);
    // A whole bundle, as a whole-tree world's: the relative bundle holds every row's whole asset (PR-11a-1 deleted the
    // canonical GPU-culled copy, path (c), that the views the route refuses used to draw).
    const uint32_t sort_capacity = relative_capacity;
    SortBufferHandles existing_sort = subsystem_state.sorting_pipeline->get_buffer_handles();
    if (!existing_sort.valid || existing_sort.capacity < sort_capacity) {
        if (sort_capacity > subsystem_state.sorting_pipeline->get_max_elements()) {
            subsystem_state.sorting_pipeline->rebuild_sorter(sort_capacity);
        }
        subsystem_state.sorting_pipeline->ensure_buffers(sort_capacity);
        existing_sort = subsystem_state.sorting_pipeline->get_buffer_handles();
    }
    if (!existing_sort.valid || existing_sort.capacity < sort_capacity) {
        state.hlod_reason = "hlod_sort_allocation_failed"; // A real allocation refusal, not a warm-up (PR-11a-3b-1).
        return brake(BrakeCause::SORT_ALLOCATION_FAILED);
    }
    DeviceVramLedger &ledger = hlod_route_ledger(state, rd);
    const uint64_t route_limit = ledger.limit();
#ifdef TESTS_ENABLED
    state.hlod_test_priced_limit[GaussianRenderFacadeState::ResourceState::HLOD_PRICING_OBJECTS_ONLY] = route_limit;
#endif
    const uint32_t atlas_override = gs::settings::get_uint(ProjectSettings::get_singleton(), "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0u);
    const uint64_t atlas_limit = ledger.atlas_limit(atlas_override);
    const uint64_t record_stride = quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
    // Tagged so the identity never equals a snapshot object id or a small counter of another publisher.
    const HlodWorld world = HlodWorld::absent((uint64_t(0x4F424AULL) << 40) | (++state.hlod_objects_only_serial & ((uint64_t(1) << 40) - 1u)));
    const uint32_t row_count = rows.count();
    uint64_t device_bytes = 0;
    if (!get_hlod_owned_byte_upper_bound(device_bytes)) {
        state.hlod_reason = !state.hlod_provision_reason.is_empty() ? state.hlod_provision_reason : String("resource_ledger_warmup_or_unavailable");
        return brake(BrakeCause::RESOURCE_LEDGER_UNAVAILABLE);
    }
    // PR-11a-3c4 (C-B3): the objects-only brake of a re-priced attempt is measured as that attempt is: against G minus all the
    // route's bytes, the world bundle it released and the device has not freed yet included (review H1, K2).
    const auto repriced_measurement = [&](uint64_t &r_bytes) {
        if (state.hlod_frame_over_budget_repricing) { r_bytes = gs_hlod_budget::sat_add(r_bytes, state.hlod_frame_over_budget_growth_bytes); }
    };
    repriced_measurement(device_bytes);
    const uint64_t candidate_bytes = hlod_bundle_bytes(world, true, quantized, relative_capacity, row_count, region);
    if (region.records * record_stride > atlas_limit) {
        state.hlod_reason = "hlod_existing_atlas_limit";
        return brake(BrakeCause::EXISTING_ATLAS_LIMIT);
    }
    // Owner decision 16 (Option B, K2 against decision 8): in a re-priced frame whose released bundle still retires, objects of
    // at most the margin (5 % of G) are priced against G minus the route's LIVE bytes, so they keep drawing; the route's bytes
    // (live + retiring + these) may exceed G by at most the margin, and only until the released bytes retire (frame delay + 1).
    // Objects over the margin are priced strictly, against G minus all the route's bytes (K2): dark until the retire window ends.
    const RouteOwnedLedger &route_ledger = state.hlod_route_ledger;
    uint64_t margin = route_limit / 20u;
#ifdef TESTS_ENABLED
    if (state.hlod_test_objects_only_margin_override != UINT64_MAX) { margin = state.hlod_test_objects_only_margin_override; }
#endif
    // A re-pricing for a view's grid growth is excluded: its larger grid is allocated after the pool shrank, within G, and an
    // objects-only bundle beside its retiring bytes put that grid's frames over G (measured: peak over G, the world dark longer).
    const bool retire_window = state.hlod_frame_over_budget_repricing && state.hlod_frame_over_budget_growth_bytes == 0 &&
            route_ledger.retiring_bytes() > 0;
    const bool beside_retiring = retire_window && candidate_bytes <= margin &&
            gs_hlod_budget::sat_add(device_bytes, candidate_bytes) <= gs_hlod_budget::sat_add(route_limit, margin);
    const uint64_t priced_bytes = beside_retiring ? device_bytes - MIN(device_bytes, route_ledger.retiring_bytes()) : device_bytes;
    // The reservation is made against the bytes the candidate is priced with; the full measurement is observed again after it.
    ledger.observe_device_bytes(priced_bytes);
    DeviceVramLedger::ScopedReservation candidate_reservation(ledger, DeviceVramLedger::POOL);
    const bool candidate_fits = ResidentAtlasBudget::hlod_candidate_fits(candidate_bytes, priced_bytes, route_limit, hlod_objects_only_cap_for(route_limit)) &&
            candidate_reservation.acquire(candidate_bytes);
    ledger.observe_device_bytes(device_bytes);
    const auto identity_has_changed = [&]() {
        return (!r_request.omit_world && hlod_world_route_available()) ||
                rd != get_device_state().rd || subsystem_state.sorting_pipeline->get_sort_resource_device() != rd ||
                instance_generation != hlod_row_generation(director) ||
                instance_asset_generation != hlod_admitted_asset_generation(director) ||
                !object_detail_current(this, instance_payload.region, 0, quantized) ||
                !hlod_settings_current(state, grading_generation, owner_key, quantized, position_bits, scale_bits, quantize_scales);
    };
    if (!candidate_fits) {
        // A shared asset splitting into two can need a larger atlas but
        // fewer projection slots than the old reserve. The reverse change
        // can require a larger projection. Retire a blocking buffer with
        // the old bundle, never admit the new one against predicted frees.
        const auto &tile = tile_renderer_state.renderer;
        const uint64_t records = MAX(region.records, region.reserved_records);
        const uint32_t bound = gs_hlod_bundle::draw_splat_bound(relative_capacity, true, region.row_splats);
        if (!r_request.omit_world && !inputs.world_submission && !inputs.snapshot && !state.has_hlod_prepared_bundle() &&
                !state.hlod_pending_candidate.active && !state.hlod_incoming.packed && !state.hlod_incoming.stream.active &&
                get_incoming_world_state() == IncomingWorldState::NONE && !hlod_shadow_rows_latched() && !hlod_shadow_colour_refused() &&
                !state.hlod_frame_over_budget_repricing && !state.hlod_frame_over_budget_held && tile.is_valid() &&
                tile->get_active_device() == rd && !identity_has_changed() && bound && records <= UINT32_MAX &&
                !ledger.snapshot().pending_bytes && candidate_bytes <= hlod_objects_only_cap_for(route_limit) &&
                tile->retire_blocking_hlod_projection(hlod_scratch_request(pipeline_features_effective, bound, uint32_t(records), region),
                        route_ledger.live_bytes(), route_limit - candidate_bytes)) {
            if (!get_hlod_owned_byte_upper_bound(device_bytes)) {
                state.hlod_reason = "resource_ledger_unavailable";
                return brake(BrakeCause::RESOURCE_LEDGER_UNAVAILABLE);
            }
            ledger.observe_device_bytes(device_bytes);
        }
        state.hlod_objects_only_margin_refusals += retire_window && !beside_retiring ? 1u : 0u;
        state.hlod_reason = "hlod_candidate_memory_limit";
        return brake(BrakeCause::CANDIDATE_MEMORY_LIMIT);
    }
    HlodBundle relative;
    const bool built = hlod_build_bundle(this, rd, world, true, quantized, relative_capacity, position_bits, scale_bits, rows, instance_payload,
            relative);
    if (!built) {
        const bool binding_range_refused = relative.binding_range_refused;
        release_hlod_bundle(relative);
        state.hlod_reason = binding_range_refused ? "hlod_storage_buffer_range_exceeded" : "hlod_candidate_allocation_failed";
        return brake(BrakeCause::CANDIDATE_ALLOCATION_FAILED);
    }
    const SortBufferHandles handles = subsystem_state.sorting_pipeline->get_buffer_handles();
    uint64_t after_bytes = UINT64_MAX;
    if (!get_hlod_owned_byte_upper_bound(after_bytes)) { after_bytes = UINT64_MAX; }
    repriced_measurement(after_bytes);
    // PR-11a-3b-1: split as in the world publisher. A world route that opened meanwhile is a route change and an identity or
    // generation that moved is rebuilt: both retry in this frame (the caller decides the route again). Missing sort buffers
    // or a route over its byte limit keep the key below.
    // PR-11a-3b-2: an objects-only bundle that omits the world it cannot serve is built with the world route open.
    const bool identity_changed = identity_has_changed();
    if (identity_changed && r_request.retry_allowed) {
        release_hlod_bundle(relative);
        state.hlod_reason = "hlod_candidate_identity_changed";
        r_request.retry = true;
        return 0;
    }
    // Decision 16: beside the retiring bytes, the live bytes stay within G and all of them within G plus the margin.
    const bool over_after = beside_retiring
            ? (after_bytes - MIN(after_bytes, route_ledger.retiring_bytes()) > route_limit || after_bytes > gs_hlod_budget::sat_add(route_limit, margin))
            : after_bytes > route_limit;
    if (identity_changed || !handles.valid || handles.capacity < sort_capacity || over_after) {
        release_hlod_bundle(relative);
        state.hlod_reason = "hlod_candidate_readiness_or_memory_failed";
        return brake(identity_changed ? BrakeCause::SAME_FRAME_REBUILD_FAILED : BrakeCause::CANDIDATE_READINESS_OR_MEMORY_FAILED);
    }
    release_hlod_resources();
    state.hlod_relative = std::move(relative);
    state.hlod_streaming = false;
    state.hlod_stream_atlas_records = 0;
    state.hlod_objects_only = true;
    state.hlod_objects_only_omits_world = r_request.omit_world;
    state.hlod_objects_only_generation = world.generation;
    state.hlod_instance_generation = instance_generation;
    state.hlod_instance_asset_generation = instance_asset_generation;
    state.hlod_instance_rows = row_count;
    if (state.hlod_instance_region.detail_divisor != instance_payload.region.detail_divisor) { clear_max_splats_refusal_latch(); }
    state.hlod_instance_region = instance_payload.region;
    state.hlod_instance_row_data = rows;
    state.hlod_instance_row_keys = row_keys;
    state.hlod_relative_capacity = relative_capacity;
    hlod_latch_splat_reserve(relative_capacity, HLOD_OBJECTS_ONLY_RESERVE_KEY); // PR-11a-3c2: the objects-only bundle's reserve.
    state.hlod_objects_only_margin_beside = beside_retiring ? margin : 0u;
    if (beside_retiring) {
        ++state.hlod_objects_only_margin_builds;
        state.hlod_objects_only_margin_bytes_max = MAX(state.hlod_objects_only_margin_bytes_max, candidate_bytes);
    }
    ++state.hlod_bundle_builds;
    hlod_record_bundle_build(state, gs_hlod_route_clock::RendererFrame(get_frame_state().frame_counter));
    state.hlod_grading_generation = grading_generation;
    state.hlod_prepared_owner_key = owner_key;
    state.hlod_position_bits = position_bits;
    state.hlod_scale_bits = scale_bits;
    state.hlod_quantize_scales = quantize_scales;
    return published() ? 1 : brake(BrakeCause::PUBLICATION_FAILED);
}

bool GaussianSplatRenderer::prepare_hlod_frame(const RenderFrameContext &p_context) {
    auto &state = get_resource_state();
    hlod_release_stale_refusal_latch(); // Review M1: a latch holds only under the LOD mode and residency it was refused with.
    publish_hlod_shadow_rows_snapshot(); // A new view without a row sync must not retain a stale "current" diagnostic.
    state.hlod_cut_telemetry.valid = false;
    if (state.hlod_streamer.is_valid()) {
        state.hlod_streamer->capture_placement_reserve(gs_hlod_runtime::CutHistory::Result());
    }
    state.hlod_frame_active = false;
    state.hlod_selected_nodes = state.hlod_selected_parents = state.hlod_visited_nodes = 0;
    state.hlod_drawn_nodes_paged = state.hlod_drawn_nodes_contiguous = 0;
    state.hlod_selected_splats = state.hlod_cpu_cut_usec = 0;
    state.hlod_cpu_prepare_usec = 0;
    state.hlod_estimated_records = 0.0;
    state.hlod_world_overlap_target_records = -1;
    state.hlod_world_overlap_refinement_limit = -1;
    state.hlod_world_overlap_seed_records = -1;
    state.hlod_world_overlap_admitted_records = -1;
    state.hlod_world_overlap_budget_records = -1.0;
    if (!state.has_hlod_prepared_bundle()) { return false; }
    // PR1b: this view's instance records exist only once the budget rule ran for it (below); until then a fallback idles
    // with no record at all, exactly as before.
    state.hlod_instance_draws.clear();
    bool instance_draws_ready = false;
    uint64_t instance_draws_origin_revision = 0;
    // The objects' part of this main view's shadow caster record (renderer/hlod_shadow_caster_plan.h), formed with the
    // instance records; published with the list that draws them, the world's cut or (idle streamed world) the objects alone.
    gs_shadow_caster::FrameRecord instance_casters;
    const gs_shadow_caster::FrameRecord previous_casters = state.hlod_shadow_caster_record;
    state.hlod_shadow_rows_entered_this_frame_not_cast = 0;
    bool instance_casters_ready = false;
    LocalVector<uint64_t> world_shadow_versions; // Versions already resolved by the selector; O(1) per drawn node.
    auto publish_shadow_casters = [&](uint32_t p_world_records, uint64_t p_world_record_splats) {
        gs_shadow_caster::FrameRecord &caster = state.hlod_shadow_caster_record;
        caster = instance_casters;
        caster.max_chunk_splats = state.hlod_relative.buffers.max_chunk_splats;
        caster.renderer_frame = get_frame_state().frame_counter;
        caster.bundle_builds = state.hlod_bundle_builds;
        caster.draw_list_upload = state.hlod_draw_list_uploads;
        gs_shadow_caster::complete_record(caster, p_world_records, p_world_record_splats);
        // An idle world's list was uploaded from instance_draws, not relative.draw_entries. Publish identities and
        // anchor-independent geometry for the list the next shadow pass draws, with the current bundle's row keys.
        const DrawnNodeGPU *draws = p_world_records ? state.hlod_relative.draw_entries.ptr() : state.hlod_instance_draws.ptr();
        caster.row_keys = state.hlod_instance_row_keys;
        caster.row_asset_ids = state.hlod_instance_row_data.asset_ids;
        caster.row_in_list.resize(caster.row_keys.size());
        for (uint32_t row = 0; row < caster.row_in_list.size(); ++row) { caster.row_in_list[row] = 0; }
        for (uint32_t draw = 0; draw < caster.draw_count; ++draw) {
            if (draws[draw].instance_id < caster.row_in_list.size()) { caster.row_in_list[draws[draw].instance_id] = 1; }
        }
        state.hlod_shadow_rows_entered_this_frame_not_cast = gs_shadow_caster::entered_rows(previous_casters, caster);
        publish_hlod_shadow_rows_snapshot();
        // Use the immutable source actually served by the streamed cut, including per-leaf edits.
        const Ref<GaussianSplatHlodRuntimeData> source = state.hlod_streaming && state.hlod_streamer.is_valid()
                ? state.hlod_streamer->get_data() : state.hlod_prepared_snapshot;
        // P0 absent: no world record exists (p_world_records == 0), so `source` is only the world node count, 0.
        const uint32_t source_nodes = source.is_valid() ? uint32_t(source->nodes.size()) : 0u;
        // Light-view object demand (hlod_shadow_light_view.h) names object chunks from the same base as this list.
        caster.object_chunk_base = source_nodes;
        LocalVector<gs_shadow_refresh::Geometry> geometry;
        geometry.resize(caster.draw_count);
        for (uint32_t i = 0; i < caster.draw_count; ++i) {
            const uint32_t chunk = draws[i].chunk_id;
            if (draws[i].instance_id == 0) {
                const auto &node = source->nodes[chunk];
                auto &g = geometry[i];
                Vector3 lo, hi;
                for (int axis = 0; axis < 3; ++axis) {
                    const double lower = node.exact_cell_center[axis] + double(node.topology.aabb_min[axis]);
                    const double upper = node.exact_cell_center[axis] + double(node.topology.aabb_max[axis]);
                    lo[axis] = real_t(lower);
                    hi[axis] = real_t(upper);
                    if (double(lo[axis]) > lower) { lo[axis] = std::nextafter(lo[axis], -std::numeric_limits<real_t>::infinity()); }
                    if (double(hi[axis]) < upper) { hi[axis] = std::nextafter(hi[axis], std::numeric_limits<real_t>::infinity()); }
                }
                g.bounds = gs_shadow_refresh::enclosing_bounds(lo, hi);
                // The node AABB contains its payload's three-sigma support (validated on load), so per-view caster
                // lists may cull by it (hlod_shadow_face_cull.h).
                g.support_kind = gs_shadow_face_cull::SUPPORT_WORLD_NODE_AABB;
                // Node slot + stable source epoch + per-node revision survive camera motion and unrelated leaf edits.
                g.payload = gs_shadow_refresh::hash_value(world_shadow_versions[i], source->source_epoch);
                g.chunk_key = chunk;
                // The same per-node payload the record's world_list_splats sums (complete_record).
                g.splats = node.topology.payload_count;
            } else {
                geometry[i] = state.hlod_relative.shadow_instance_geometry[chunk - source_nodes];
            }
        }
        state.hlod_shadow_content.publish(caster, draws, geometry);
    };
    // #1719: the world node is hidden in the tree. The renderer it shares with visible node instances is still called, so the
    // route itself leaves the world out: this view draws and casts no world record, and the prepared bundle, its snapshot and
    // its residency stay as they are, so showing the world again needs no rebuild. Its objects draw as in any frame.
    GaussianSplatSceneDirector *visibility_director = GaussianSplatSceneDirector::get_singleton();
    const bool world_hidden = visibility_director && !visibility_director->is_hlod_world_visible_for_renderer(this);
    if (p_context.pass_kind == RenderPassKind::MAIN_VIEW) {
        state.hlod_world_hidden = world_hidden;
        state.hlod_world_hidden_frames += world_hidden ? 1u : 0u;
    }
    // PR-11a-3c1 (ADR section 13.1): a main view of a world with a snapshot that ends, on any return below, without a world
    // record is counted once per frame (render stat hlod_world_absent_frames). A hidden world is not absent (#1719).
    struct WorldAbsentCount {
        GaussianRenderFacadeState::ResourceState &state;
        bool main_view;
        uint64_t frame;
        ~WorldAbsentCount() {
            if (main_view) { hlod_count_world_absent_frame(state, frame, state.hlod_world_draw_records != 0); }
        }
    } world_absent_count{ state, p_context.pass_kind == RenderPassKind::MAIN_VIEW && !world_hidden, state.hlod_main_view_sequence };
    if (p_context.pass_kind == RenderPassKind::MAIN_VIEW) {
        // The per-view budget outcome describes THIS main view only: a view that never reaches the budget rule refuses
        // nothing and draws no object, so no earlier view's refusal survives into it.
        state.hlod_world_draw_records = state.hlod_instance_draw_records = 0;
        state.clear_hlod_level_drawn();
        state.hlod_instance_visible_objects = state.hlod_instance_admitted_objects = state.hlod_instance_refused_objects = 0;
        state.hlod_instance_reserve_splats = 0;
        state.hlod_instance_reserve_records = 0.0;
        state.hlod_instance_view_frame = gs_hlod_route_clock::RendererFrame(get_frame_state().frame_counter);
        // Shadow casters draw only a list an ACTIVE main view uploaded; an idle or refused view rewrites or abandons it.
        state.hlod_shadow_caster_record = gs_shadow_caster::FrameRecord();
        state.hlod_shadow_record_world_drawn = false;
        MutexLock refusal_lock(state.hlod_instance_refusal_mutex);
        state.hlod_instance_refused_keys.clear();
        // A submitted world the objects-only bundle cannot draw (renderer/hlod_objects_only.h): counted per main view.
        if (!world_hidden && state.hlod_objects_only && !state.hlod_world_producer_reason.is_empty()) { ++state.hlod_world_producer_dropped_frames; }
        // #1313: this view's per-source counters start empty; a return below that neither draws nor refuses leaves the
        // view reported as incomplete, never as drawn. A hidden world is no source of this view (#1719).
        const uint32_t world_sources = (!world_hidden && (HlodWorld::prepared(state).present() ||
                (state.hlod_objects_only && !state.hlod_world_producer_reason.is_empty()))) ? 1u : 0u;
        const uint32_t rows = state.hlod_instance_row_keys.size();
        state.hlod_view_counters.begin(state.hlod_main_view_sequence, world_sources + (rows > 0 ? rows - 1u : 0u),
                hlod_unprepared_objects_in_view(p_context.world_to_camera_transform, p_context.cull_projection));
    }
    // Includes admission, scratch readiness, selection and draw-list upload on
    // every return. This CPU elapsed duration is distinct from selection-only
    // hlod_cpu_cut_usec and does not measure GPU execution or bundle creation.
    struct PrepareCpuTimer {
        uint64_t &elapsed;
        uint64_t start = OS::get_singleton()->get_ticks_usec();
        ~PrepareCpuTimer() { elapsed = OS::get_singleton()->get_ticks_usec() - start; }
    } prepare_timer{ state.hlod_cpu_prepare_usec };
    if (!publish_hlod_bundle(false)) { return false; }
    const Ref<GaussianSplatHlodRuntimeData> input = state.hlod_prepared_snapshot;
    // The world part of the prepared bundle. P0 absent (objects-only bundle, ADR one-route section 12.7): no snapshot, no
    // world node, no ViewSet, no world floor; the node instances are admitted from the whole view caps and drawn whole.
    const HlodWorld world = HlodWorld::prepared(state);
    // #1719: a hidden world takes the P0-absent path of this view (no ViewSet view, no world floor, no world cut, no world
    // caster) while `world` still describes the bundle's layout (its nodes come first in the chunk table).
    const bool world_present = world.present() && !world_hidden;
    // #1313 (GS-COMBINED-1 A1-A3): the per-source counters of this main view, read from the list it uploads: p_draws holds
    // p_world_records world records, then p_object_records object records (renderer/hlod_source_counters.h).
    bool objects_visibility_known = false; // This view's frustum test of the objects ran.
    uint32_t visible_objects = 0;
    // A submitted world the objects-only bundle cannot draw (hlod_world_producer_reason) is a dropped source of this view.
    const uint32_t world_producer_dropped = (!world_hidden && state.hlod_objects_only && !world_present &&
            !state.hlod_world_producer_reason.is_empty()) ? 1u : 0u;
    auto count_view_sources = [&](const DrawnNodeGPU *p_draws, uint32_t p_world_records, uint64_t p_world_splats,
                                      uint32_t p_object_records) {
        gs_hlod_sources::ViewCounters &counters = state.hlod_view_counters;
        counters.world_records = p_world_records;
        counters.world_drawn_splats = p_world_splats;
        counters.object_records = p_object_records;
        counters.row_keys = state.hlod_instance_row_keys;
        const LocalVector<gs_shadow_refresh::Geometry> &chunks = state.hlod_relative.shadow_instance_geometry;
        counters.object_splats_valid = gs_hlod_sources::count_object_drawn_splats(p_draws, p_world_records, p_object_records,
                world.nodes(), chunks.size(), counters.row_keys.size(), [&](uint32_t p_chunk) { return chunks[p_chunk].splats; },
                counters.row_drawn_splats);
    };
    // No world has a canonical copy to fall back to (PR-11a-1 deleted path (c), the GPU-culled whole-tree bundle a
    // whole-tree world drew here): every non-active frame draws no world splat (explicitly, with the reason) instead of a
    // partial cut or a whole-world copy, for a whole-tree world exactly as for a streamed or paged one.
    bool retry_denied_scratch = false;
    auto fallback = [&](const char *p_reason) {
        state.hlod_reason = p_reason;
        // Only a main/camera view that the route refused counts: shadow and manual passes are routine early exits.
        if (p_context.pass_kind == RenderPassKind::MAIN_VIEW) {
            if (!retry_denied_scratch) { state.hlod_first_overlap_return = {}; }
            note_hlod_view_refusal(p_reason);
        }
        if (hlod_edit_committed_here() && !state.hlod_reason.begins_with("hlod_edit_")) {
            state.hlod_reason = String("hlod_edit_route_unavailable:") + p_reason; // ADR 14.5.1: the reason names the cause.
        }
        // ADR 4.4: an idle world still draws the objects of this view (world records = 0) once their records are formed.
        const bool with_instances = instance_draws_ready && !state.hlod_instance_draws.is_empty();
        const bool objects_drawn = idle_hlod_bundle(with_instances, instance_draws_origin_revision) && with_instances &&
                p_context.pass_kind == RenderPassKind::MAIN_VIEW;
        if (objects_drawn) {
            state.hlod_instance_draw_records = state.hlod_instance_draws.size();
            // The objects this view still draws keep casting: their records are the whole uploaded list.
            if (instance_casters_ready) { publish_shadow_casters(0u, 0u); }
        }
        if (p_context.pass_kind == RenderPassKind::MAIN_VIEW) {
            // #1313: a refused view draws no world splat. Its objects count only when the idle list above drew them; the
            // world (when present) and every object this view did not draw are dropped sources. Objects whose visibility
            // this view never established are all counted (fail closed).
            gs_hlod_sources::ViewCounters &counters = state.hlod_view_counters;
            count_view_sources(objects_drawn ? state.hlod_instance_draws.ptr() : nullptr, 0u, 0u,
                    objects_drawn ? state.hlod_instance_draws.size() : 0u);
            counters.skip_reason = state.hlod_reason;
            const uint32_t submitted_objects = state.hlod_instance_row_keys.size() > 0 ? state.hlod_instance_row_keys.size() - 1u : 0u;
            counters.dropped_sources = (world_present ? 1u : 0u) + world_producer_dropped + counters.unprepared_objects +
                    (objects_drawn ? state.hlod_instance_refused_objects
                                   : (objects_visibility_known ? visible_objects : submitted_objects));
        }
        return false;
    };
    // One-route PR-7 (OD-3): public LOD-off is the world's leaves cut on this route (renderer/hlod_lod_off_cut.h): every
    // visible leaf at full detail, never a coarse parent, never thinned and never the canonical route. Over the view's caps
    // it is NOT_ADMITTED (below, after the selection). An objects-only bundle has no cut: its objects are drawn whole with
    // LOD on or off.
    const bool lod_off = world_present && !get_lod_enabled();
    // The refusal key of a LOD-off view whose leaves cut the caps refused (nullptr: drawn, or not LOD off).
    const char *lod_off_refusal = nullptr;
    // One-route PR-9: an orthographic main view takes the relative cut (CutRequest::orthographic). Only a test build can
    // refuse it as before, through the negative control GS_HLOD_ORTHO_REFUSAL_CONTROL=1 (no world splat since PR-11a-1).
#ifdef TESTS_ENABLED
    const bool ortho_refused = p_context.projection.is_orthogonal() &&
            OS::get_singleton()->get_environment("GS_HLOD_ORTHO_REFUSAL_CONTROL") == "1";
#else
    constexpr bool ortho_refused = false;
#endif
    // PR-11a-1: a multi-view (XR) main view has its own key and counter. The renderer skips such a viewport before any HLOD
    // frame (#1160, render_scene_instance, which counts it under the same key); this gate is the route's own check.
    if (p_context.pass_kind == RenderPassKind::MAIN_VIEW && p_context.render_buffers && p_context.render_buffers->get_view_count() != 1) {
        ++state.hlod_multiview_refused_views;
        return fallback(HLOD_VIEW_MULTIVIEW_UNSUPPORTED);
    }
    if (p_context.pass_kind != RenderPassKind::MAIN_VIEW || !p_context.render_data || !p_context.render_buffers ||
            ortho_refused || p_context.viewport_size.x <= 0 || p_context.viewport_size.y <= 0) {
        // A property of this view, never of the world's setup (MF-1). Painterly is not a reason here
        // any more (PR-11b, OD-4a): it is refused renderer-wide and the world keeps this route.
        return fallback("unsupported_view_or_material");
    }
    ProjectSettings *ps = ProjectSettings::get_singleton();
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    // Wind and effectors are per-row domains. Only a missing world submission refuses here.
    if (!director) { return fallback("hlod_world_submission_lost"); }
    if (world_present && !director->has_hlod_world_submission(this, state.hlod_owner_key)) {
        return fallback(world.paged() ? "hlod_paged_world_submission_lost" : "hlod_world_submission_lost");
    }
    const gs::settings::GSWindSettings wind_settings = gs::settings::get_wind_settings(ps);
    LocalVector<GaussianSplatSceneDirector::SphereEffectorSelection> wind_effectors;
    uint32_t scene_effector_count = 0;
    director->build_sphere_effector_payload_for_renderer(this, wind_effectors, &scene_effector_count);
    double effector_push = 0.0;
    uint32_t steady_push_mask = 0;
    for (uint32_t slot = 0; slot < wind_effectors.size(); ++slot) {
        const auto &effector = wind_effectors[slot];
        if (effector.enabled && effector.affect_position && effector.radius > 0.0f && std::isfinite(effector.strength)) {
            effector_push += std::abs(double(effector.strength));
            if (effector.steady_push && effector.strength != 0.0f) {
                steady_push_mask |= 1u << slot;
            }
        }
    }
    const auto project_effector = gs::settings::get_sphere_effector_settings(ps);
    const bool legacy_effector = wind_effectors.is_empty() && project_effector.enabled && project_effector.max_effectors > 0;
    if (legacy_effector && project_effector.affect_position && project_effector.radius > 0.0f && std::isfinite(project_effector.strength)) {
        effector_push = std::abs(double(project_effector.strength));
    }
    const gs_hlod_bundle::Rows &wind_rows = state.hlod_instance_row_data;
    const uint64_t wind_row_generation = state.hlod_instance_generation;
    const double wind_d_max = gs_wind::frame_displacement_bound(wind_settings,
            wind_rows.instances.ptr(), wind_rows.count(), effector_push, legacy_effector);
    if (!std::isfinite(wind_d_max)) { return fallback("hlod_wind_bound_invalid"); }
    auto row_displaced = [&](const InstanceDataGPU &row) {
        return (gs_wind::row_wind_enabled(wind_settings, row) && row.params[2] > 0.0f) ||
                (effector_push > 0.0 && (gs_wind::row_has_effectors(row) || (legacy_effector && row.effect_params[0] > 0.0f)));
    };
    Ref<TileRenderer> tile = tile_renderer_state.renderer;
    if (tile.is_null() || tile->get_active_device() != get_device_state().rd) { return fallback("tile_device_unavailable"); }
    // The route's sort mode before anything below prices or allocates the overlap storage (its key width depends on it),
    // and before prepare_hlod_scratch() requires it: no canonical frame sets it ahead of the route any more.
    tile->enter_hlod_route_sort_mode();
    // PR-11a-3c4: a frame the publication held for FRAME_OVER_BUDGET (the route's live bytes fit G; the excess is bytes the
    // device frees within its frame delay) draws with what it holds: those retiring bytes are not held against it, and it
    // grows nothing (optional headroom 0 below). Without this the held frame refused here and drew nothing.
    // Review L2 (PR #1677 round 1), Lane G (audit A2-3): the hold is a flag of the publication attempt that made it, reset by
    // the next attempt; never a renderer frame (frame_counter stands still across skipped frames, so a stale hold could apply
    // again). The light views read the same flag (hlod_light_view_physical_budget).
    // Owner decision 16: an objects-only bundle built beside retiring bytes (within the margin) draws like a held frame while
    // they retire: within G plus that margin, growing nothing.
    const bool objects_beside = state.hlod_objects_only && state.hlod_objects_only_margin_beside > 0 && state.hlod_route_ledger.retiring_bytes() > 0;
    if (!objects_beside) { state.hlod_objects_only_margin_beside = 0; } // Once retired, later retiring bytes are not its window.
    const bool replacing = state.hlod_pending_candidate.holds_accepted(); // Beside the accepted bundle: the same.
    const bool budget_hold = state.hlod_frame_over_budget_held || objects_beside || replacing;
    // The hold covers device-delayed frees only. Match the admission, stream policy and
    // overlap target against G even when the retained sorter is larger than R_F.
    const uint64_t route_limit = hlod_route_limit_bytes(state, get_device_state().rd);
    const uint64_t physical_limit = replacing ? MAX(route_limit, state.hlod_route_ledger.total()) : gs_hlod_budget::sat_add(route_limit,
            objects_beside ? state.hlod_objects_only_margin_beside : budget_hold ? state.hlod_route_ledger.retiring_bytes() : 0u);
#ifdef TESTS_ENABLED
    state.hlod_test_priced_limit[GaussianRenderFacadeState::ResourceState::HLOD_PRICING_FRAME] = route_limit;
#endif
    uint64_t route_bytes = 0;
    if (!get_hlod_owned_byte_upper_bound(route_bytes)) { return fallback("resource_ledger_unavailable"); }
    state.device_vram_ledger.admit_device_bytes(route_bytes);
    // PR-11a-3c3 (plan section 2.3): the device-wide measurement is a guard, not the basis of G. Above the device limit L
    // (foreign Godot buffers included) the route grows nothing this frame (no overlap growth, no larger grid) and holds what
    // it has; counted per main view (hlod_device_guard_frames), warned once. It proves nothing about the route's own bytes.
    bool device_guard = false;
    {
        RenderingDevice *guard_rd = get_device_state().rd;
        const uint64_t device_limit = DeviceVramLedger::gs_limit_for_device(guard_rd->get_device_memory_budget(),
                GaussianSplatHlodRuntimeData::UNKNOWN_HEAP_GS_BYTE_LIMIT);
        device_guard = state.hlod_device_bytes_last > device_limit;
        if (device_guard) { hlod_yield_unused_assets(true); } // This picture is whole: no gap for it.
        if (device_guard && p_context.pass_kind == RenderPassKind::MAIN_VIEW) {
            ++state.hlod_device_guard_frames;
            if (!state.hlod_device_guard_warned) {
                state.hlod_device_guard_warned = true;
                WARN_PRINT(vformat("[GaussianSplatRenderer] The device holds %d MiB, above the GS device limit of %d MiB (foreign buffers "
                                   "included); the HLOD route grows nothing until it falls (hlod_device_guard_frames).",
                        int64_t(state.hlod_device_bytes_last >> 20), int64_t(device_limit >> 20)));
            }
        }
    }
    // The headroom an optional growth may spend: none while the device guard holds.
    auto optional_headroom = [&](uint64_t p_mandatory) -> uint64_t {
        return device_guard || budget_hold ? 0u : ResidentAtlasBudget::hlod_optional_growth_headroom(route_limit, route_bytes, p_mandatory);
    };
    // #1472: the world's overlap seed, from its drawn budget and no longer from every leaf; the same value at every use
    // below and in provision_hlod_route_frame().
    const uint32_t world_overlap_seed = tile->clamp_hlod_overlap_records(
            gs_hlod_bundle::world_overlap_seed_records(world.leaves(), hlod_overlap_seed_budget(state.hlod_prepared_snapshot)));
    // The frame's scratch request (admitted by prepare_hlod_scratch below). The scratch covers the atlas the frame draws
    // from (its total_gaussians), not the tree's splat count; PR1b: plus the instance region at the atlas tail.
    const uint32_t total = ResidentAtlasBudget::hlod_relative_atlas_records(state.hlod_streaming, state.hlod_stream_atlas_records,
            world.leaves(), world.parents()) + uint32_t(MAX(state.hlod_instance_region.records, state.hlod_instance_region.reserved_records));
    const PipelineFeatureSet *features = p_context.deps.pipeline_features;
    if (!features) { return fallback("current_pipeline_features_unavailable"); }
    // hlod_resize.raster: the view is drawn into the whole of the grid it finds, whatever that one's size, and scaled.
    const bool scaled = state.hlod_resize.raster != Vector2i();
    const Vector2i drawn_size = scaled ? state.hlod_resize.raster : p_context.viewport_size;
    const Vector2i grid_size = scaled ? state.hlod_resize.raster : state.hlod_view_extent.grid_for(p_context.viewport_size);
    TileRenderer::RenderParams scratch_params = hlod_scratch_request(*features,
            gs_hlod_bundle::draw_splat_bound(state.hlod_relative.buffers.max_visible_splats,
                    state.hlod_objects_only, state.hlod_instance_region.row_splats), total, state.hlod_instance_region);
    scratch_params.viewport_size = grid_size; // Compared with the grid only (prepare_hlod_scratch).
    // The ledger order of this frame (ResidentAtlasBudget::hlod_optional_growth_headroom). Every step below allocates from
    // route_limit - route_bytes. The world's mandatory allocations still outstanding are set aside first: the view's tile
    // grid (streamed and paged worlds), the frame scratch and the ViewSet reservation of the views. The optional overlap
    // growths (measured overflow, objects' estimate) may only spend the rest, so they can never leave the scratch, the grid
    // or a view refused on every frame; refused, they only leave the storage as it is.
    // Price optional first-object slack against exactly the non-streamed
    // grid check below. A scaled live texture estimate can miss grid buffers
    // and compositor scratch, or even be zero before the first allocation.
    auto full_grid_price = [&]() {
        uint64_t view_pixels = 0;
        return MAX(tile->estimate_hlod_texture_bytes_for_viewport(grid_size),
                hlod_view_bytes_for_size(tile, subsystem_state.output_compositor.ptr(), get_device_state().rd, grid_size, view_pixels));
    };
    // With no placeholder grid the first sorter has no tile dimensions.
    // Charge and provision the actual cold grid first, then price the sorter
    // beside the measured textures. Never spend the same headroom twice.
    uint64_t cold_grid_buffers = 0;
    if (state.hlod_objects_only && !world_present && tile->get_provisioned_viewport() == Vector2i() &&
            !tile->get_allocated_overlap_capacity()) {
        if (route_bytes > physical_limit || full_grid_price() > MIN(physical_limit - route_bytes, state.device_vram_ledger.headroom())) {
            return fallback("hlod_view_size_memory_limit");
        }
        if (tile->resize(grid_size) != OK || tile->get_provisioned_viewport() != grid_size) {
            return fallback("hlod_view_provisioning_failed");
        }
        if (!get_hlod_owned_byte_upper_bound(route_bytes)) { return fallback("resource_ledger_unavailable"); }
        state.device_vram_ledger.admit_device_bytes(route_bytes);
        if (route_bytes > physical_limit) { return fallback("hlod_view_size_memory_limit"); }
    }
    // A previous attempt can have created the targets but failed to get a
    // sorter. Only the tile buffers remain outstanding in that case as well.
    if (state.hlod_objects_only && !world_present && !tile->get_allocated_overlap_capacity() &&
            tile->get_provisioned_viewport() == grid_size && tile->get_hlod_grid_texture_bytes(get_device_state().rd, grid_size)) {
        cold_grid_buffers = hlod_grid_buffer_bytes(grid_size, MAX(1, tile->get_tile_size()));
    }
    uint64_t reserved_cpu_bytes = 0;
    uint64_t non_grid_mandatory = 0;
    uint64_t mandatory_bytes = 0, pending_seed_bytes = 0;
    uint64_t prepared_grid_buffers = 0;
    {
        uint64_t grid_bytes = 0;
        // Every world kind since PR-11a-1: a whole-tree world used to size its tile grid in a canonical frame (path (c)).
        {
            uint64_t live_textures = 0;
            if (!tile->get_hlod_texture_byte_upper_bound(live_textures)) { return fallback("resource_ledger_unavailable"); }
            const Vector2i grid = tile->get_provisioned_viewport();
            const uint32_t overlap_now = tile->get_allocated_overlap_capacity();
            const uint32_t seed = overlap_now == 0 ? world_overlap_seed : 0u;
            pending_seed_bytes = uint64_t(seed) * tile->get_hlod_overlap_bytes_per_record();
            // Review H1 (K2): a resized grid is a full new allocation next to the retiring old one.
            grid_bytes = ResidentAtlasBudget::hlod_view_grid_outstanding_bytes(grid.x, grid.y, grid_size.x, grid_size.y,
                    overlap_now, 0u,
                    gs_hlod_budget::sat_add(hlod_route_streams(state, route_limit)
                                    ? hlod_view_need(state, tile, subsystem_state.output_compositor.ptr(), get_device_state().rd, grid_size)
                                    : full_grid_price(),
                            pending_seed_bytes));
        }
        // Each admitted view (and this one, if it is new) is charged its history and draw records against the same
        // headroom every frame (ViewSet::admit_view / select): node_budget = the world's nodes, one world instance.
        // The ViewSet holds the render views and the light views (one-route PR-5b): every one of them is charged here.
        const uint32_t views = MIN<uint32_t>(frame_context_manager.get_hlod_view_set().view_count() + 1u, RenderFrameContextManager::HLOD_MAX_ALL_VIEWS);
        const bool displaced_world = wind_rows.count() > 0 && row_displaced(wind_rows.instances[0]) && wind_d_max > 0.0;
        // P0 absent: no ViewSet view, so nothing is reserved for its history.
        const uint32_t claim_pages = state.hlod_streaming ? state.hlod_stream_atlas_records / HlodNodeStreamer::Config::DEFAULT_PAGE_SPLATS : 0u;
        const uint64_t histories = world_present ? hlod_view_reservation_bytes(world.nodes(), views, displaced_world, claim_pages) : 0u;
        // #1598: with the owner slots the registered views will hold (equal to transition_workspace_bytes() for one view).
        // #1601: and the slot of THIS view when it is new: it registers only after the optional growth below
        // (register_hlod_known_view), so the growth must not spend the bytes its admission needs.
        const uint64_t cpu_reservation = hlod_mandatory_cpu_reservation_bytes(histories, hlod_incoming_owner_views(p_context.render_buffers));
        reserved_cpu_bytes = cpu_reservation;
        if (cold_grid_buffers) { grid_bytes = cold_grid_buffers; }
        const uint64_t scratch = tile->get_hlod_scratch_outstanding_bytes(scratch_params);
        mandatory_bytes = ResidentAtlasBudget::hlod_mandatory_outstanding_bytes(grid_bytes, scratch, cpu_reservation);
        non_grid_mandatory = ResidentAtlasBudget::hlod_mandatory_outstanding_bytes(0u, scratch, cpu_reservation);
        // A streamed world's first common sorter must fit beside the
        // actual grid. Its conservative forecast may leave room only for
        // the exact request, permanently losing the shared growth window.
        // Prepare the fully priced grid first in that case, before even
        // measuring object demand (adaptive tiles may change its area).
        const auto &layout = state.hlod_requested_layout;
        RenderingDevice *rd = get_device_state().rd;
        if (pending_seed_bytes && state.hlod_streaming && world_present && state.hlod_instance_region.records &&
                hlod_matching_admission(state, route_limit) && layout.valid() && layout.extent == grid_size && rd &&
                layout.device == rd->get_device_instance_id() && layout.output == tile->get_hlod_grid_format() &&
                tile->get_active_device() == rd && hlod_held_scratch(subsystem_state.output_compositor.ptr(), rd, layout) &&
                grid_bytes <= state.device_vram_ledger.headroom() && optional_headroom(mandatory_bytes)) {
            const uint64_t window = uint64_t(world_overlap_seed) + world_overlap_seed / 10u;
            if (window <= UINT32_MAX && tile->get_hlod_overlap_storage_bytes(uint32_t(window)) >
                            optional_headroom(mandatory_bytes - pending_seed_bytes)) {
                if (tile->resize(grid_size) != OK || tile->get_provisioned_viewport() != grid_size) {
                    return fallback("hlod_view_provisioning_failed");
                }
                if (!get_hlod_owned_byte_upper_bound(route_bytes)) { return fallback("resource_ledger_unavailable"); }
                state.device_vram_ledger.admit_device_bytes(route_bytes);
                if (route_bytes > physical_limit) { return fallback("hlod_view_size_memory_limit"); }
                // The live ledger includes all textures and retirements.
                // Keep the remaining grid buffers, alignment, frame scratch,
                // CPU views and the seed itself outstanding. No credit for
                // a partial layout or a change of device.
                const bool complete = tile->get_hlod_grid_texture_bytes(rd, grid_size) && layout.output == tile->get_hlod_grid_format() &&
                        hlod_held_scratch(subsystem_state.output_compositor.ptr(), rd, layout);
                prepared_grid_buffers = complete ? gs_hlod_budget::sat_add(hlod_grid_buffer_bytes(grid_size, MAX(1, tile->get_tile_size())),
                        gs_hlod_budget::TEXTURE_ALIGNMENT_SLACK_BYTES) : grid_bytes - pending_seed_bytes;
                mandatory_bytes = ResidentAtlasBudget::hlod_mandatory_outstanding_bytes(
                        gs_hlod_budget::sat_add(pending_seed_bytes, prepared_grid_buffers),
                        tile->get_hlod_scratch_outstanding_bytes(scratch_params), cpu_reservation);
            }
        }
    }
    // Safe point for the overlap storage: the previous frames' measured overlap demand, before this frame's passes. It runs
    // before the per-view grid decision below, so that decision (and the seed) reads the grown capacity. Optional: only
    // from the headroom the mandatory allocations leave (an over-limit route grows nothing and is refused below).
    // #1709: this step and the two below only state what the storage must hold; it grows once, after the objects' step,
    // to the largest of the three. Grown one step at a time, the storage was reallocated up to three times in one frame
    // and every replaced allocation stayed on the device for the frame delay (191.8 MB beside 200 MB live in GS-COMBINED-1 B).
    const uint64_t overlap_headroom = optional_headroom(mandatory_bytes);
    const uint32_t measured_overlap = tile->get_hlod_overlap_overflow_request();
    // #1472, the same safe point: the storage is the cut's record budget, so a storage below the view's demand never
    // overflows; it holds the cut coarse. The last cut of this bundle named the record demand its cap alone refused
    // (below, after the selection): grow to it, with slack, else exactly. Optional like the growth above, clamped to the
    // configured cap like the seed; refused (headroom) or at the cap, the cut stays budget-bound and says so
    // (hlod_budget_bound_frames), and the demand is reported again by the next cut.
    // Codex F3: one attempt per growth, the slack first and the exact size inside the same attempt. A growth counts only
    // when the storage now holds the request; a failed attempt is counted apart. Any attempt may have changed the device
    // bytes, so it re-measures the ledger. False: the ledger is unavailable.
    // Review P-m6 (plan section 2.3): an admitted world's overlap storage grows at most to R_F, the overlap share its class F
    // reserved; the headroom against G alone would let it grow into the pool's W. The demand is kept per world
    // (hlod_overlap_demand_peak_records) so the next admission of the same world prices R_F from max(seed, measured). Never a
    // shrink: a request at or below the allocated storage is not a growth. A demand above R_F re-admits the world with the
    // measured peak first (readmit_hlod_world_for_overlap_demand: R_F = max(seed, measured) under the same G); only what
    // that admission still refuses is bounded.
    const bool rf_applies = hlod_matching_admission(state, route_limit);
    const auto rf_records_of = [&]() {
        return rf_applies ? uint32_t(MIN<uint64_t>(state.hlod_budget_classes.overlap_records, UINT32_MAX)) :
                            UINT32_MAX;
    };
    uint32_t rf_records = rf_records_of();
    bool rf_bound_counted = false;
    // The demand-driven requests (the world's cut, the objects' estimate): R_F bounds them, never the measured overflow.
    uint32_t demand_exact = 0, demand_padded = 0;
    uint32_t request_exact = 0, request_padded = 0; // The last request_overlap() call's own sizes, after the R_F bound.
    uint32_t world_exact = 0, world_padded = 0; // The world's request alone: the fallback when the combined one does not fit.
    bool world_demand_grows = false, objects_grow = false;
    uint32_t objects_exact = 0, objects_padded = 0; // The objects' own request, when they ask to grow.
    // The record limit of this view (gs_hlod_bundle::view_overlap_limit), from the max_splats of now: the storage's seed follows the
    // splat reserve, which an earlier, higher max_splats leaves larger. 0: none, the demand alone counts (hlod_pregrow_overlap).
    const bool streamed_admission = state.hlod_streaming && rf_applies && world_present &&
            state.hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM && state.hlod_snapshot.is_valid();
    // Never above what the bound bundle holds: a raised max_splats counts from its replacement on.
    const int max_splats = int(MIN<uint64_t>(uint64_t(MAX(1, get_performance_settings().max_splats)), state.hlod_relative_capacity));
    // C_view: the view's performance cap the objects reserve from (not the world's own data-count-clamped max_splats).
    const uint64_t splat_cap = MIN<uint64_t>(state.hlod_relative_capacity, MAX<uint64_t>(get_hlod_view_splat_cap(), gs_hlod_bundle::world_need_splats(world.leaves(), max_splats)));
    uint32_t view_limit = 0, overlap_cap = 0;
    if (streamed_admission) {
        // A draw uses the bound level. Only a proposed settings change needs
        // to test a replacement, never the per-view overlap estimate.
        const uint64_t world_min = hlod_world_min_for(get_lod_enabled(), hlod_prepared_reserve_key());
        const uint64_t view_cap = hlod_view_cap_for(state, max_splats);
        const uint32_t need = gs_hlod_bundle::reserve_need(world.leaves(), max_splats, view_cap,
                state.hlod_instance_region, true, world_min);
        const uint32_t reserve = gs_hlod_bundle::splat_reserve(need, view_cap);
        const uint32_t seed = tile->clamp_hlod_overlap_records(
                gs_hlod_bundle::world_overlap_seed_records(world.leaves(), int(MIN(reserve, uint32_t(INT32_MAX)))));
        overlap_cap = tile->clamp_hlod_overlap_records(uint32_t(MIN<uint64_t>(UINT32_MAX,
                gs_hlod_budget::overlap_cap_records(state.hlod_budget_classes.g, state.hlod_budget_classes.inputs.overlap_sort))));
        if (hlod_pregrow_overlap(seed)) {
            view_limit = gs_hlod_bundle::view_overlap_limit(gs_hlod_bundle::world_overlap_target(gs_hlod_bundle::world_demand_overlap_growth(seed + 1u)),
                    uint64_t(drawn_size.x) * uint64_t(drawn_size.y), overlap_cap);
        }
    }
    // Whether the storage may hold p_records for a complete cut. R_F follows it, but only while a pool priced with the rest of W
    // still holds the splat reserve. Not a demand the next admission has to price: the view asks again.
    const auto fund_view_records = [&](uint32_t p_records) {
        if (p_records > tile->get_allocated_overlap_capacity() && tile->get_hlod_overlap_storage_bytes(p_records) > overlap_headroom) { return false; }
        if (p_records <= rf_records) { return true; }
        gs_hlod_budget::ClassInputs inputs = state.hlod_budget_classes.inputs;
        inputs.overlap_records = p_records;
        gs_hlod_budget::Classes grown = gs_hlod_budget::budget_classes(inputs);
        if (grown.overlap_records < p_records ||
                !hlod_pool_keeps_reserve(state, *state.hlod_snapshot.ptr(), grown, state.hlod_budget_pool_stride_bytes,
                        hlod_max_pages_per_node(HlodWorld()))) { return false; } // The usual node size: no walk over the tree in a frame.
        grown.streamed_world_target = state.hlod_budget_classes.streamed_world_target;
        state.hlod_budget_classes = grown;
        ++state.hlod_overlap_readmissions;
        rf_records = rf_records_of();
        return true;
    };
    // An admission may price less than the storage already holds: what is there stays usable without a step back in detail.
    if (view_limit && tile->get_allocated_overlap_capacity() > rf_records) {
        fund_view_records(MIN(tile->get_allocated_overlap_capacity(), overlap_cap));
    }
    // p_priced: already priced, not measured. A complete cut's wish within its limit (fund_view_records()), or the target of the admission.
    // Counted as a demand, a target that holds the 10 % above the last peak raised the peak by them with every new admission (#2012).
    auto request_overlap = [&](uint32_t p_exact, uint32_t p_padded, bool p_priced = false) {
        const uint64_t peak_world = state.hlod_snapshot.is_valid() ? uint64_t(state.hlod_snapshot->get_instance_id()) : 0u;
        if (state.hlod_overlap_demand_peak_snapshot != peak_world) {
            state.hlod_overlap_demand_peak_snapshot = peak_world;
            state.hlod_overlap_demand_peak_records = 0;
        }
        if (!p_priced) {
            state.hlod_overlap_demand_peak_records = MAX<uint64_t>(state.hlod_overlap_demand_peak_records, p_exact);
            if (p_exact > rf_records && readmit_hlod_world_for_overlap_demand()) { rf_records = rf_records_of(); }
        }
        if (p_exact > rf_records) {
            if (!rf_bound_counted) {
                rf_bound_counted = true;
                ++state.hlod_overlap_rf_bound_frames;
            }
            p_exact = rf_records;
        }
        // A new admission can already fit in retained storage.
        if (tile->clamp_hlod_overlap_records(p_exact) <= tile->get_allocated_overlap_capacity()) { return false; }
        p_padded = MIN(MAX(p_padded, p_exact), MAX(rf_records, p_exact));
        demand_exact = MAX(demand_exact, p_exact);
        demand_padded = MAX(demand_padded, p_padded);
        request_exact = p_exact;
        request_padded = p_padded;
        return true;
    };
    const uint32_t target_records = state.hlod_streaming ? hlod_overlap_target(state, tile, route_limit, world_overlap_seed) : 0u;
    if (hlod_pregrow_overlap(world_overlap_seed) && target_records > tile->get_allocated_overlap_capacity() &&
            tile->get_hlod_overlap_storage_bytes(target_records) <= overlap_headroom) {
        world_demand_grows = request_overlap(target_records, target_records, true);
        world_exact = demand_exact;
        world_padded = demand_padded;
    }
    if (state.hlod_world_overlap_demand_records != 0 || state.hlod_world_overlap_wish_records != 0) {
        const bool same_build = state.hlod_world_overlap_demand_build == state.hlod_bundle_builds;
        const uint32_t wanted = same_build ? state.hlod_world_overlap_demand_records : 0u;
        const uint32_t wish = same_build && state.hlod_world_overlap_wish_records != UINT32_MAX ? state.hlod_world_overlap_wish_records : 0u;
        state.hlod_world_overlap_demand_records = state.hlod_world_overlap_wish_records = 0;
        uint32_t exact = wanted, padded = gs_hlod_bundle::world_demand_overlap_growth(wanted);
        if (wish != 0) {
            // The whole limit at once, so what the view draws does not depend on the storage. Where it does not fit, the need with
            // the slack that does (every growth allocates anew, so not a refinement at a time), else the need alone. Refused pairs
            // without a need beside them ask for nothing but the whole limit.
            if (fund_view_records(wish)) {
                padded = wish;
                if (tile->clamp_hlod_overlap_records(wanted) <= tile->get_allocated_overlap_capacity()) { exact = wish; }
            } else {
                padded = MIN(padded, wish);
                while (!fund_view_records(padded) && padded > wanted) {
                    const uint32_t slack = (padded - wanted) / 2u;
                    padded = slack > wanted / 32u ? wanted + slack : wanted;
                }
            }
        }
        // The current admission and physical high-water mark can differ.
        // Renew a missing admission even if no buffer needs to grow.
        if (exact != 0 && (exact > rf_records || tile->clamp_hlod_overlap_records(exact) > tile->get_allocated_overlap_capacity())) {
            world_demand_grows |= request_overlap(exact, padded, wish != 0);
            world_exact = demand_exact;
            world_padded = demand_padded;
        }
    }
    // PR1b: this view's visible node instances and their demand (ADR 4.5), computed here, at the same safe point, from
    // the same camera, frustum, focal length and tile area the world's ViewSpec uses below. Their overlap-record estimate
    // is held NEXT TO the world's: the storage grows to the world's seed rule plus the objects' estimate (priced against
    // the route's headroom; clamped like the seed), because it otherwise only grows on a measured overflow and a world cut
    // pinned coarse by the objects' reserve never overflows. A refused growth leaves the split below to decide.
    LocalVector<gs_hlod_bundle::ObjectDemand> demands;
    // The world's own record need: the storage it had before any growth for objects, or its seed rule if larger.
    double world_record_need = double(tile->get_allocated_overlap_capacity());
    auto &initial = state.hlod_first_overlap_return;
    bool first_replacement = false;
    auto exchange_object_records = [&](uint32_t p_exact) {
        auto &shrink = state.hlod_record_shrink;
        const uint32_t failures = tile->get_hlod_overlap_shrink_failures();
        if (tile->shrink_hlod_overlap_storage(p_exact)) {
            ++shrink.count;
            state.hlod_overlap_world_need.storage_records = tile->get_allocated_overlap_capacity();
            initial = {};
        } else if (tile->get_hlod_overlap_shrink_failures() != failures) {
            ++shrink.failures;
        }
        // Even a failed replacement can have retiring allocations.
        if (!get_hlod_owned_byte_upper_bound(route_bytes)) { return false; }
        state.device_vram_ledger.admit_device_bytes(route_bytes);
        return true;
    };
    {
        const gs_hlod_bundle::Rows &rows = state.hlod_instance_row_data;
        const gs_hlod_bundle::InstanceRegion &region = state.hlod_instance_region;
        if (rows.count() != state.hlod_instance_rows || state.hlod_instance_row_keys.size() != rows.count()) {
            return fallback("hlod_instance_rows_inconsistent");
        }
        const Transform3D view_to_world = p_context.world_to_camera_transform.affine_inverse();
        Plane view_frustum[6];
        for (uint32_t i = 0; i < 6; ++i) {
            view_frustum[i] = view_to_world.xform(p_context.cull_projection.get_projection_plane(Projection::Planes(i)));
        }
        const double view_focal = std::abs(double(p_context.cull_projection.columns[1][1])) * drawn_size.y * 0.5;
        const double view_tile_area = double(tile->get_tile_size()) * tile->get_tile_size();
        bool complete_estimate = true;
        double demand_records = 0.0, loaded_records = 0.0; // Of the objects in the view; of all, wherever the camera looks.
        for (uint32_t row = 1; row < rows.count(); ++row) {
            const int asset_index = region.find(rows.asset_ids[row]);
            if (asset_index < 0) { return fallback("hlod_instance_rows_inconsistent"); }
            const gs_hlod_bundle::InstanceAsset &asset = region.assets[asset_index];
            const InstanceDataGPU &r = rows.instances[row];
            const float scale = std::fabs(r.translation_scale[3]);
            const Vector3 translation(r.translation_scale[0], r.translation_scale[1], r.translation_scale[2]);
            const Quaternion rotation(r.rotation[0], r.rotation[1], r.rotation[2], r.rotation[3]);
            const Vector3 center = rotation.xform(asset.bounds_center * scale) + translation;
            gs_hlod_bundle::ObjectDemand demand;
            const double margin = row_displaced(r) ? wind_d_max : 0.0;
            const bool orthographic = p_context.cull_projection.is_orthogonal();
            if (view_limit && gs_hlod_bundle::object_view_demand(asset, center, scale, view_frustum, false, view_to_world.origin, view_focal,
                                      view_tile_area, demand.importance, demand.records, margin, orthographic) && std::isfinite(demand.records)) {
                loaded_records += demand.records;
            }
            // One-route PR-4: the frustum test is the main view's own, independent of the renderer's GPU-culler setting.
            // Off-screen nodes now keep their rows (they cast into light views); the main view must still not draw them.
            if (!gs_hlod_bundle::object_view_demand(asset, center, scale, view_frustum, true, view_to_world.origin,
                        view_focal, view_tile_area, demand.importance, demand.records, margin, orthographic)) {
                continue; // Outside this view: it reserves nothing and is not refused.
            }
            demand.instance_key = state.hlod_instance_row_keys[row];
            demand.row = row;
            demand.asset_index = uint32_t(asset_index);
            demand.splats = asset.splat_count;
            demand.chunks = asset.chunk_count;
            demands.push_back(demand);
            if (std::isfinite(demand.records)) { demand_records += demand.records; }
            else { complete_estimate = false; }
        }
        visible_objects = demands.size();
        objects_visibility_known = true;
        // The world's need is tracked apart from the storage (gs_hlod_bundle::world_overlap_need): the storage already
        // holds the objects' estimate of earlier frames, so it is not the world's need, and the requirement is absolute
        // (world need + this view's estimate, once). Unchanged content never grows it again.
        // #1709: the world's steps above no longer grow the storage first, so a storage they will grow is read as the size
        // they would have grown it to, slack included (as the grown storage was read before): the world's share of this
        // frame's single growth, and the same final size as growing step by step. Only a growth that fits the headroom
        // counts; a refused one leaves the storage, and so the world's need, as they are (Codex P2 on #1766).
        // The same plan gives the world's part of the one request below, so the size asked for and the share read here
        // cannot differ (a world slack the measured step already covers is not asked for, as it was not grown before).
        const gs_hlod_bundle::WorldOverlapGrowthPlan world_plan = gs_hlod_bundle::world_overlap_growth_plan(
                tile->get_allocated_overlap_capacity(), tile->clamp_hlod_overlap_records(measured_overlap),
                tile->clamp_hlod_overlap_records(world_exact), tile->clamp_hlod_overlap_records(world_padded),
                [&](uint32_t p_records) { return tile->get_hlod_overlap_storage_bytes(p_records) <= overlap_headroom; });
        const uint64_t world_storage = world_plan.storage;
        const uint64_t world_need = gs_hlod_bundle::world_overlap_need(state.hlod_overlap_world_need, world_storage,
                demands.is_empty() ? 0u : world_overlap_seed);
        world_record_need = double(world_need);
        if (!demands.is_empty()) {
            const uint32_t wanted = gs_hlod_bundle::world_plus_objects_overlap_records(world_need, demand_records);
            // A streamed cut uses min(storage, R_F) minus the objects. Ask for the joint demand even
            // when only the admission is short, as for the world above. request_overlap keeps a refusal
            // binding and reports no growth when the retained sorter already holds the request.
            const uint32_t held = tile->get_allocated_overlap_capacity();
            if (tile->clamp_hlod_overlap_records(wanted) > held || (streamed_admission && wanted > rf_records && wanted <= held)) {
                objects_grow = request_overlap(wanted, gs_hlod_bundle::world_plus_objects_overlap_growth(world_need, demand_records));
                if (objects_grow) {
                    objects_exact = request_exact;
                    objects_padded = state.hlod_streaming && rf_applies
                            ? gs_hlod_budget::first_object_window(world_overlap_seed, rf_records, objects_exact, request_padded)
                            : request_padded;
                }
            }
        }
        // #1709: the one growth of this frame, to the largest request, with the largest slack. Optional: only what the
        // outstanding mandatory allocations leave (see the ledger order above). The measured overflow is settled once the
        // storage holds it, as before.
        // When the combined request does not fit the headroom, a single one may, as each was tried on its own before: the
        // larger of the world's demand and the measured overflow first, then the smaller. A refusal for headroom allocates
        // nothing, so this is still at most one growth.
        // The request: the world's plan (measured overflow, then the world's demand) and the objects' own request.
        const uint32_t exact = MAX(world_plan.exact, objects_exact);
        const uint32_t padded = MAX(exact, MAX(world_plan.padded, objects_padded));
        auto initial_owner = [&]() {
            using Return = gs_hlod_objects_only::FirstOverlapReturn;
            // P0 absent: one visible row can use the entire splat and record caps.
            // Check every dimension of admit_objects before giving records back.
            Transform3D placement;
            if (!Return::single_static_object(rows.count(), demands.size(), rows.count() == 2 && row_displaced(rows.instances[1]),
                        scene_effector_count != 0 || !wind_effectors.is_empty() || legacy_effector) ||
                    !state.hlod_admission_refused_assets.is_empty() || demands[0].row != 1 || !demands[0].chunks ||
                    demands[0].chunks != region.row_chunks || demands[0].splats != region.row_splats ||
                    !gs_hlod_world_placement::row_transform(rows.instances[1], placement)) {
                return Return::Owner{};
            }
            return Return::Owner{ get_device_state().rd->get_device_instance_id(),
                tile->get_hlod_overlap_keys_id(), state.hlod_objects_only_generation, state.hlod_instance_generation,
                uint64_t(p_context.render_buffers->get_instance_id()), p_context.render_buffers->get_render_target().get_id(),
                grid_size, int(tile->get_tile_size()), p_context.world_to_camera_transform, p_context.render_projection,
                demands[0].instance_key, demands[0].splats, splat_cap, placement,
                state.hlod_bundle_builds, state.hlod_instance_asset_generation, rows.asset_ids[1] };
        };
        auto standalone = [&]() {
            return state.hlod_objects_only && !state.hlod_objects_only_omits_world && !world.present() && !state.hlod_snapshot.is_valid() &&
                    state.hlod_world_producer_reason.is_empty() && !state.hlod_pending_candidate.active && !state.hlod_incoming.packed &&
                    !state.hlod_incoming.stream.active && get_incoming_world_state() == IncomingWorldState::NONE &&
                    state.hlod_single_view_this_frame && !scaled && grid_size == p_context.viewport_size && wind_d_max == 0.0 &&
                    complete_estimate && !world_need && !world_plan.exact && !measured_overlap && !rf_applies;
        };
        bool grows = false;
        if (exact != 0 && tile->clamp_hlod_overlap_records(exact) > tile->get_allocated_overlap_capacity()) {
            grows = true;
            initial = {};
            // When the first common allocation includes the outstanding
            // seed it pays that mandatory item itself, once. Never credit
            // storage that is already bound (including a paged world's).
            const bool cold = tile->get_allocated_overlap_capacity() == 0;
            const bool initial_objects = cold && state.hlod_streaming && rf_applies && world_present &&
                    gs_hlod_budget::first_common_storage(world_overlap_seed, objects_exact);
            const uint64_t room = initial_objects
                    ? optional_headroom(mandatory_bytes - MIN(mandatory_bytes, pending_seed_bytes)) : overlap_headroom;
            uint32_t offered = cold && !initial_objects ? exact : padded;
            // Pure object startup has no world seed to credit. The object estimate
            // remains the admission demand. Only the optional allocation can grow.
            if (cold && state.hlod_objects_only && p_context.pass_kind == RenderPassKind::MAIN_VIEW &&
                    !rf_applies && !world_plan.exact && !world_need && !pending_seed_bytes && objects_exact == exact) {
                gs_hlod_objects_only::FirstOverlap first;
                first.objects_only = state.hlod_objects_only;
                first.world_submitted = world.present() || state.hlod_snapshot.is_valid() || !state.hlod_world_producer_reason.is_empty();
                first.world_omitted = state.hlod_objects_only_omits_world;
                first.handoff = state.hlod_pending_candidate.active || state.hlod_incoming.packed || state.hlod_incoming.stream.active ||
                        get_incoming_world_state() != IncomingWorldState::NONE;
                first.retiring_bytes = state.hlod_route_ledger.retiring_bytes();
                offered = first.offer(exact, objects_padded, [&](uint32_t p_records) {
                    if (tile->clamp_hlod_overlap_records(p_records) != p_records) { return false; }
                    // Creating the sorter also creates tile buffers for the old
                    // grid. On resize they retire beside the replacement grid.
                    const Vector2i grid = tile->get_provisioned_viewport();
                    const uint64_t transient = grid == Vector2i() || grid == grid_size ? 0u :
                            hlod_grid_buffer_bytes(grid, MAX(1, tile->get_tile_size()));
                    const uint64_t available = MIN(optional_headroom(0u), state.device_vram_ledger.headroom());
                    return first.fits(available, cold_grid_buffers ? cold_grid_buffers : full_grid_price(), gs_hlod_budget::sat_add(non_grid_mandatory, transient),
                            tile->get_hlod_overlap_storage_bytes(p_records));
                });
            }
            if (state.hlod_streaming && rf_applies && world_present && world_need == world_overlap_seed &&
                    objects_exact == exact && state.hlod_world_admission == gs_hlod_budget::WorldAdmission::STREAM) {
                // A paged view can already hold its seed. Its first joint
                // allocation must fit beside it, with no pending-seed credit.
                offered = gs_hlod_budget::first_combined_offer(world_overlap_seed, tile->get_allocated_overlap_capacity(),
                        rf_records, exact, offered, [&](uint32_t p_records) {
                            return tile->clamp_hlod_overlap_records(p_records) == p_records &&
                                    tile->get_hlod_overlap_storage_bytes(p_records) <= room;
                        });
            }
            TileRenderer::HlodOverlapGrowth growth = tile->ensure_hlod_overlap_capacity(exact, offered, room);
            if (growth == TileRenderer::HlodOverlapGrowth::REFUSED_HEADROOM) { hlod_yield_unused_assets(); }
            struct Single {
                uint32_t exact, padded;
                bool world;
            };
            Single singles[2] = { { world_exact, MAX(world_exact, world_padded), true }, { measured_overlap, measured_overlap, false } };
            if (singles[1].exact > singles[0].exact) { SWAP(singles[0], singles[1]); }
            bool counts_world = world_demand_grows, counts_objects = objects_grow;
            for (const Single &single : singles) {
                if (growth != TileRenderer::HlodOverlapGrowth::REFUSED_HEADROOM) { break; }
                if (single.exact == 0 || single.exact == exact || tile->clamp_hlod_overlap_records(single.exact) <= tile->get_allocated_overlap_capacity()) {
                    continue;
                }
                growth = tile->ensure_hlod_overlap_capacity(single.exact, cold ? single.exact : single.padded, overlap_headroom);
                counts_world = world_demand_grows && single.world;
                counts_objects = false;
            }
            if (growth == TileRenderer::HlodOverlapGrowth::GREW) {
                // Each counter counts the frames its own request grew the storage, as before; a growth both requested
                // counts in both.
                if (counts_world) { ++state.hlod_world_overlap_growths; }
                if (counts_objects) { ++state.hlod_instance_overlap_growths; }
                if (cold && counts_objects && offered > exact && standalone() && !tile->get_hlod_pending_overlap_serial()) {
                    initial.start(initial_owner(), exact, offered, tile->get_allocated_overlap_capacity(),
                            GaussianSplatting::GpuPassTiming::current_frame_serial());
                }
            }
            if (growth == TileRenderer::HlodOverlapGrowth::ALLOCATION_FAILED) { ++state.hlod_overlap_growth_failures; }
            if (growth == TileRenderer::HlodOverlapGrowth::GREW || growth == TileRenderer::HlodOverlapGrowth::ALLOCATION_FAILED) {
                if (!get_hlod_owned_byte_upper_bound(route_bytes)) { return fallback("resource_ledger_unavailable"); }
                state.device_vram_ledger.admit_device_bytes(route_bytes);
            }
        }
        tile->settle_hlod_overlap_overflow();
        // The tracked need follows the storage that exists: if this frame's growth left less than the world's share above
        // assumed (an allocation failure, or the single growth served another request), the need is read from it again.
        const uint64_t tracked_need = world_storage > tile->get_allocated_overlap_capacity() ?
                gs_hlod_bundle::world_overlap_need(state.hlod_overlap_world_need, tile->get_allocated_overlap_capacity(),
                        demands.is_empty() ? 0u : world_overlap_seed) :
                world_need;
        state.hlod_overlap_world_need.world_records = tracked_need;
        // The objects' admission of this frame (below) reads the same need: not the share a failed growth would have
        // given (Codex P2 on #1766).
        world_record_need = double(tracked_need);
        state.hlod_overlap_world_need.storage_records = tile->get_allocated_overlap_capacity();
        // #1727: the storage grew for what the view was: a larger one, near objects. Once it is spare for a while it is exchanged for the
        // size this view needs; its content is written anew in every frame. Not while two views of different size share it, not while a
        // smaller view draws into a larger grid (it may grow again), and only where both sizes fit beside each other.
        if (p_context.pass_kind == RenderPassKind::MAIN_VIEW) {
            auto &shrink = state.hlod_record_shrink;
            const bool drew_nothing = shrink.drew_nothing;
            shrink.drew_nothing = false; // Until this frame gets as far as to know it.
            shrink.target = !view_limit ? 0u : MAX(target_records, gs_hlod_bundle::record_storage_target(view_limit, loaded_records,
                    tile->get_hlod_overlap_measured_records(shrink.since_serial), overlap_cap));
            const uint32_t wanted_records = shrink.target;
            const uint32_t held = tile->get_allocated_overlap_capacity();
            const bool views_differ = state.hlod_views_differ_frame.is_set() && state.hlod_requested_view_server_frame.is_set() &&
                    state.hlod_requested_view_server_frame.since(state.hlod_views_differ_frame) <= 1u;
            const bool settled = !scaled && !views_differ && !grows &&
                    grid_size == p_context.viewport_size && tile->get_provisioned_viewport() == grid_size;
            // The one-shot return of unused first-object slack is separate
            // from a streamed pool's repeated, time-based exchanges. Keep the
            // mandatory work outstanding and charge both sorters in full.
            if (initial.original_exact && !grows) {
                const uint32_t demand = gs_hlod_bundle::world_plus_objects_overlap_records(0u, demand_records);
                if (!settled || !standalone() || initial.owner.buffers != uint64_t(p_context.render_buffers->get_instance_id()) ||
                        initial.owner.target != p_context.render_buffers->get_render_target().get_id()) {
                    initial = {};
                } else if (initial.owner.bundle != state.hlod_objects_only_generation) {
                    first_replacement = initial.replacement(initial_owner(), held, demand);
                    if (!first_replacement) { initial = {}; }
                } else if (drew_nothing) {
                    initial = {};
                } else if (initial.exact && initial.ready(initial_owner(), held, demand,
                                   GaussianSplatting::GpuPassTiming::current_frame_serial(), tile->get_hlod_pending_overlap_serial(),
                                   tile->get_hlod_async_overlap_serial(), tile->get_hlod_async_overlap_records()) &&
                        gs_hlod_bundle::record_storage_is_spare(held, initial.exact) && !state.hlod_route_ledger.retiring_bytes() &&
                        gs_hlod_objects_only::FirstOverlap::fits(MIN(optional_headroom(0u), state.device_vram_ledger.headroom()),
                                0u, mandatory_bytes, tile->get_hlod_overlap_storage_bytes(initial.exact))) {
                    if (!exchange_object_records(initial.exact)) { return fallback("resource_ledger_unavailable"); }
                }
            }
            const bool spare = settled && gs_hlod_bundle::record_storage_is_spare(held, wanted_records);
            const gs_hlod_route_clock::WallTime now(OS::get_singleton()->get_ticks_usec());
            if (held > shrink.left_records) {
                shrink.left_records = UINT32_MAX;
                shrink.spare_usec = gs_hlod_bundle::record_storage_next_wait(shrink.spare_usec, now.since(shrink.exchanged));
            }
            const bool pool_waits = shrink.pool_waits_since.is_set() && shrink.spare_usec == gs_hlod_bundle::RECORD_STORAGE_SPARE_USEC;
            if (!state.hlod_repriced_refine_frame.is_set()) {
                shrink.pool_waits_since = {};
            } else if (!shrink.pool_waits_since.is_set()) {
                shrink.pool_waits_since = now;
            }
            if (!spare) {
                shrink.spare_since = {};
            } else if (!shrink.spare_since.is_set()) {
                shrink.spare_since = now;
                shrink.since_serial = tile->get_frame_serial() + 1u; // Only frames from here on say what this view uses.
            } else if ((pool_waits || now.since(shrink.spare_since) >= shrink.spare_usec) &&
                    (drew_nothing || tile->has_hlod_overlap_measurement(shrink.since_serial)) && !state.hlod_pending_candidate.active &&
                    state.hlod_route_ledger.retiring_bytes() == 0 && tile->get_hlod_overlap_storage_bytes(wanted_records) <= overlap_headroom) {
                const uint32_t failures = tile->get_hlod_overlap_shrink_failures();
                if (tile->shrink_hlod_overlap_storage(wanted_records)) {
                    finish_hlod_record_shrink(view_limit);
                    rf_records = rf_records_of();
                    fund_view_records(MIN(tile->get_allocated_overlap_capacity(), overlap_cap));
                    world_record_need = double(state.hlod_overlap_world_need.world_records);
                } else if (tile->get_hlod_overlap_shrink_failures() != failures) { // Else it waits after an earlier failure.
                    ++shrink.failures;
                }
                if (!get_hlod_owned_byte_upper_bound(route_bytes)) { return fallback("resource_ledger_unavailable"); }
                state.device_vram_ledger.admit_device_bytes(route_bytes);
            }
        }
    }
    {
        // The one tile-grid provisioner, for every world kind: streamed (D1), V4 paged (E1) and, since PR-11a-1 deleted the
        // canonical frames of path (c) that used to size it, whole-tree worlds and objects-only bundles. No world runs a
        // canonical frame, and prepare_hlod_scratch() refuses every frame whose size differs from the tile grid. Resize the grid to
        // THIS view before admitting its scratch, per view and per frame (two views of different sizes alternate here).
        // provision_hlod_route_frame() keeps only the compositor scratch and the first overlap seed. This runs BEFORE the
        // route limit refusal: a smaller view must be able to shrink a grid an earlier, larger view pushed over the limit,
        // or the route would stay refused for good. #1619: a grid whose allocation was refused reports (0,0), so the next
        // frame resizes again (one priced attempt per view and frame) instead of keeping a grid it cannot draw with.
        const Vector2i view_size = grid_size;
        const Vector2i grid = tile->get_provisioned_viewport();
        uint64_t live_textures = 0;
        if (!tile->get_hlod_texture_byte_upper_bound(live_textures)) { return fallback("resource_ledger_unavailable"); }
        const uint32_t overlap_now = tile->get_allocated_overlap_capacity();
        // Seed the overlap storage only when no canonical warmup ever created it (from the world's drawn budget, #1472:
        // gs_hlod_bundle::world_overlap_seed_records); otherwise the resize keeps the capacity and rebuilds the grid-sized
        // buffers. It is capped at the configured max_overlap_records (as the allocation is) and priced at the real bytes
        // per record.
        const uint32_t seed = overlap_now == 0 ? world_overlap_seed : 0u;
        const uint64_t seed_bytes = uint64_t(seed) * tile->get_hlod_overlap_bytes_per_record();
        // Review H1 (PR #1677 round 1, K2): a resize allocates the new grid in full while the old one retires next to it for
        // the frame delay, so it is priced in full (not as the difference to the live textures), with the grid buffers and the
        // compositor scratch of the new size. Streamed worlds use the same price as the preflight above.
        const uint64_t wanted_bytes = gs_hlod_budget::sat_add(prepared_grid_buffers ? prepared_grid_buffers : hlod_route_streams(state, route_limit)
                                                   ? hlod_view_need(state, tile, subsystem_state.output_compositor.ptr(), get_device_state().rd, view_size)
                                                   : full_grid_price(),
                seed_bytes);
        live_textures = 0;
        const auto action = ResidentAtlasBudget::hlod_view_grid_action(grid.x, grid.y, view_size.x, view_size.y, overlap_now, live_textures,
                wanted_bytes, state.device_vram_ledger.headroom());
        if (action == ResidentAtlasBudget::HlodViewGridAction::REFUSE_MEMORY) {
            if (state.hlod_incoming.stream.active) { _refuse_incoming_world(); } // The view goes first.
            // Plan section 2.4 (resize growth): a streamed pool shrinks for the grid first. The next publication re-prices it
            // with these bytes counted (try_publish_hlod_resident_contract); this view is refused until then.
            if (state.hlod_streaming) {
                state.hlod_view_growth_bytes = MAX(state.hlod_view_growth_bytes, ResidentAtlasBudget::hlod_view_grid_outstanding_bytes(grid.x,
                        grid.y, view_size.x, view_size.y, overlap_now, live_textures, wanted_bytes));
            }
            return fallback("hlod_view_size_memory_limit");
        }
        // Review K-m1: the device guard does not hold the view grid. The grid must equal the view (prepare_hlod_scratch), so
        // holding it would leave the view empty; it is the frame's mandatory storage, priced against G below like any view.
        // The guard holds the optional growths (pool pages, overlap) instead.
        if (action == ResidentAtlasBudget::HlodViewGridAction::RESIZE && device_guard) { ++state.hlod_device_guard_grid_resizes; }
        if (action == ResidentAtlasBudget::HlodViewGridAction::RESIZE) {
            if (prepared_grid_buffers) {
                // Optional growth refused. Finish the mandatory seed
                // against the same grid, never resize it a second time.
                if (tile->ensure_hlod_overlap_capacity(seed, seed, seed_bytes) != TileRenderer::HlodOverlapGrowth::GREW) {
                    return fallback("hlod_view_provisioning_failed");
                }
            } else if (tile->provision_hlod_route(view_size, RD::DATA_FORMAT_MAX, seed) != OK) {
                return fallback("hlod_view_provisioning_failed");
            }
            if (!get_hlod_owned_byte_upper_bound(route_bytes)) { return fallback("resource_ledger_unavailable"); }
            state.device_vram_ledger.admit_device_bytes(route_bytes);
            // Over the limit after the resize: refuse this view. The targets stay, but the next smaller view shrinks them above.
            if (route_bytes > physical_limit) { return fallback("hlod_view_size_memory_limit"); }
        }
        if (cold_grid_buffers || prepared_grid_buffers || action == ResidentAtlasBudget::HlodViewGridAction::RESIZE) {
            // In the early-grid case ensure_hlod_overlap_capacity already
            // created the global sorter's tile buffers at this exact size.
            hlod_note_view_cost(state, tile, subsystem_state.output_compositor.ptr(), get_device_state().rd);
        }
    }
    if (route_bytes > physical_limit) { return fallback("route_memory_limit"); }
    // Mandatory: the frame scratch, from the headroom the optional growths above had to leave for it.
    // When building scratch, retain the bundle's normal growth reserve if
    // affordable. In particular crossing a power of two by one row must
    // not require two full projection buffers where one previously sufficed.
    // Price both alternatives without allocating either. The actual draw
    // bound remains the tighter one, even when the storage has spare slots.
    const uint32_t draw_bound = scratch_params.max_visible_splats;
    if (state.hlod_objects_only && draw_bound < state.hlod_relative.buffers.max_visible_splats &&
            tile->get_hlod_scratch_outstanding_bytes(scratch_params) != 0) {
        const uint64_t room = MIN(physical_limit - route_bytes, MIN(optional_headroom(reserved_cpu_bytes), state.device_vram_ledger.headroom()));
        scratch_params.max_visible_splats = state.hlod_relative.buffers.max_visible_splats;
        if (tile->get_hlod_scratch_outstanding_bytes(scratch_params) > room) {
            scratch_params.max_visible_splats = draw_bound;
        }
    }
    uint64_t denied_scratch = 0;
    if (!tile->prepare_hlod_scratch(scratch_params, physical_limit - route_bytes, &denied_scratch)) {
        // The bundle itself may have fit immediately, leaving no room
        // to grow a smaller projection beside its replacement (#1716).
        if (denied_scratch && state.hlod_objects_only && !state.hlod_objects_only_omits_world && !world_present &&
                !state.hlod_snapshot.is_valid() && state.hlod_world_producer_reason.is_empty() && !budget_hold &&
                !state.hlod_pending_candidate.active && !state.hlod_incoming.packed && !state.hlod_incoming.stream.active &&
                get_incoming_world_state() == IncomingWorldState::NONE && !hlod_shadow_rows_latched() && !hlod_shadow_colour_refused() &&
                !state.device_vram_ledger.snapshot().pending_bytes && tile->get_active_device() == get_device_state().rd &&
                tile->retire_blocking_hlod_projection(scratch_params, state.hlod_route_ledger.live_bytes(), route_limit)) {
            if (!get_hlod_owned_byte_upper_bound(route_bytes)) { return fallback("resource_ledger_unavailable"); }
            state.device_vram_ledger.admit_device_bytes(route_bytes);
        }
        if (first_replacement && denied_scratch) {
            // The new object has never drawn. The old bundle is gone and
            // this frame is already refused. Never spend the projected saving:
            // a later attempt still has to pass the real scratch admission.
            retry_denied_scratch = true;
            // COUNT is unreachable on a scratch refusal. The pipeline serial
            // still advances at frame preparation even though the tile serial stops.
            tile->expire_overlap_readback(GaussianSplatting::GpuPassTiming::current_frame_serial());
            if (!get_hlod_owned_byte_upper_bound(route_bytes)) { return fallback("resource_ledger_unavailable"); }
            state.device_vram_ledger.admit_device_bytes(route_bytes);
            // #1716 may already have released a projection buffer. Let that
            // and all previous allocations retire before deciding what blocks us.
            if (!state.hlod_route_ledger.retiring_bytes() && !tile->get_hlod_pending_overlap_serial() &&
                    gs_hlod_objects_only::FirstOverlapReturn::resolves_denial(
                            MIN(optional_headroom(0u), state.device_vram_ledger.headroom()), denied_scratch, mandatory_bytes,
                            tile->get_hlod_overlap_live_storage_bytes(), tile->get_hlod_overlap_storage_bytes(initial.original_exact))) {
                if (!exchange_object_records(initial.original_exact)) { return fallback("resource_ledger_unavailable"); }
            }
        }
        return fallback("tile_capacity_warmup_or_memory_limit");
    }
    if (first_replacement) { initial = {}; }
    if (!get_hlod_owned_byte_upper_bound(route_bytes) || route_bytes > physical_limit) { return fallback("prepared_route_memory_limit"); }
    state.device_vram_ledger.admit_device_bytes(route_bytes);
    report_hlod_ledger_categories(state, world.leaves(), world.parents(), *tile.ptr(), splat_shadow_caster ? splat_shadow_caster->get_owned_buffer_bytes() : 0u);
    const uint32_t records = tile->get_allocated_overlap_capacity();
    if (records == 0) { return fallback("overlap_capacity_unavailable"); }
    state.hlod_overlap_capacity_records = records;
    const double tau = double(state.hlod_tau_px > 0 ? state.hlod_tau_px : gs::settings::get_hlod_tau_px(ps)) * get_lod_bias();
    if (!std::isfinite(tau) || tau <= 0.0) { return fallback("invalid_tau"); }
    // The renderer no longer keeps histories of its own: gs_hlod_runtime::ViewSet owns every per-view cut,
    // keyed by the RenderSceneBuffersRD id and lifetime epoch (RenderFrameContextManager::select_hlod_view).
    // Policy (tau, tile area, caps) invalidation lives in ViewSet; the single-asset scope is one instance.
    HlodViewIdentity identity;
    if (world_present && !RenderFrameContextManager::acquire_hlod_identity(p_context.render_buffers, identity)) {
        state.hlod_view_epoch = 0;
        return fallback("complete_view_history_unavailable");
    }
    if (world_present) { state.hlod_view_epoch = identity.epoch; }
    using gs_hlod_runtime::SelectionSnapshot;
    SelectionSnapshot &snapshot = frame_context_manager.get_hlod_snapshot();
    struct SnapshotRelease { RenderFrameContextManager &manager; ~SnapshotRelease() { manager.release_hlod_snapshot_data(); } } snapshot_release{ frame_context_manager };
    gs_hlod_runtime::ViewSpec spec;
    const Transform3D camera_to_world = p_context.world_to_camera_transform.affine_inverse();
    spec.camera = camera_to_world.origin;
    // Godot only provides a float camera transform here, so this is origin + float camera (double add): precise
    // only as far as that float, hence the contract that the origin stays near the camera (see ViewSpec).
    // `camera_precise` is filled once the snapshot origin is known, below.
    spec.frustum_enabled = get_frustum_culling();
    for (uint32_t i = 0; i < 6; ++i) {
        spec.frustum[i] = camera_to_world.xform(p_context.cull_projection.get_projection_plane(Projection::Planes(i)));
    }
    // max_render_distance (lod_max_distance as typed; lod_bias acts through tau here) moves the cut's far plane in
    // (renderer/hlod_view_distance_limit.h); never for an orthographic view. The selector reads the planes only with
    // frustum culling on; the record estimate never reads the far plane.
    spec.frustum[Projection::PLANE_FAR] = gs_hlod_view_distance::far_plane_at_limit(spec.frustum[Projection::PLANE_FAR],
            spec.camera, double(get_hlod_view_distance_limit()), p_context.cull_projection.is_orthogonal());
    // Perspective: the focal length in pixels. Orthographic (PR-9): the same expression is the pixels per metre,
    // columns[1][1] = 2 / (top - bottom), so f = height_px / (top - bottom).
    spec.focal_pixels = std::abs(double(p_context.cull_projection.columns[1][1])) * drawn_size.y * 0.5;
    spec.orthographic = p_context.cull_projection.is_orthogonal();
    spec.tau_pixels = tau;
    spec.resolvable_pixels = gs_hlod_runtime::kResolvableSplatPixels;
    spec.crossfade = gs::settings::get_hlod_crossfade_enabled(ps);
    spec.fade_frames = spec.crossfade ? gs_hlod_runtime::kDefaultFadeFrames : 0u;
    if (lod_off) { gs_hlod_lod_off::apply_leaves_policy(spec); } // The selector's own cut at the smallest threshold.
    if (state.hlod_streaming) {
        // Plan the streamer's demand in atlas pages (ancestors of the cut included), not in splats.
        spec.page_splats = HlodNodeStreamer::Config::DEFAULT_PAGE_SPLATS;
        spec.page_budget = state.hlod_stream_atlas_records / spec.page_splats;
        spec.page_generation = state.hlod_bundle_builds;
        spec.page_frame = state.hlod_requested_view_server_frame;
    }
    spec.tile_area = double(tile->get_tile_size()) * tile->get_tile_size();
    // The drawn set can never exceed what the atlas holds (ADR 6.5: the effective budget is the minimum of the
    // configured cap and the allocated capacity). A streamed atlas is smaller than the cut cap, so a refinement
    // that could not be resident is refused by the selector instead of being requested and evicted again.
    //
    // PR1b, the budget rule (ADR 4.5; renderer/hlod_world_instances.h). The view's performance caps are the view splat cap
    // C_view and the overlap-record cap. The world keeps the floor F of each; the visible objects reserve their
    // need from the rest FIRST, in a deterministic order (screen importance, ties by the stable instance key), and an
    // object that does not fit is refused whole, with a reason and a counter, never drawn partially. The world cut then
    // gets the caps minus the reserve, never less than F. The draw list holds the world's nodes plus every row's chunks,
    // so it never refuses an object. Without node instances the caps are exactly what they were.
    const uint32_t world_nodes = world.nodes();
    gs_hlod_bundle::Admission admission;
    uint64_t object_splat_limit = 0;
    {
        const gs_hlod_bundle::InstanceRegion &region = state.hlod_instance_region;
        gs_hlod_bundle::ObjectShare share;
        // PR-11a-3c2 (C-M5): the world keeps its coarsest cut under this budget (the validation's), the objects get the rest.
        state.hlod_world_min_frame = world_present ? hlod_world_min_splats() : gs_hlod_bundle::WORLD_MIN_UNKNOWN;
        share.splats = gs_hlod_bundle::object_share_splats(splat_cap, world_present, state.hlod_world_min_frame);
        object_splat_limit = share.splats;
        share.nodes = region.row_chunks;
        share.records = gs_hlod_bundle::object_share_records(double(tile->clamp_hlod_overlap_records(UINT32_MAX)), double(records),
                world_record_need, world_present);
        gs_hlod_bundle::admit_objects(demands.ptr(), demands.size(), share, admission);
    }
    auto &first_return = state.hlod_first_overlap_return;
    if (first_return.exact && (admission.admitted.size() != 1 || !admission.refused.is_empty() ||
                                      admission.splats != first_return.owner.splats)) {
        first_return = {}; // No later COUNT may use this frame as a full-object sample.
    }
    state.hlod_instance_visible_objects = demands.size();
    state.hlod_instance_admitted_objects = admission.admitted.size();
    state.hlod_instance_refused_objects = admission.refused.size();
    state.hlod_instance_reserve_splats = admission.splats;
    state.hlod_instance_reserve_records = admission.records;
    state.hlod_instance_view_frame = gs_hlod_route_clock::RendererFrame(get_frame_state().frame_counter);
    state.hlod_instance_reserve_refusal_frames += admission.refused.is_empty() ? 0u : 1u;
    state.hlod_objects_dark_streak = 0;
    {
        gs_hlod_bundle::UndrawnObjects undrawn; // Each node warns about itself (GaussianSplatNode3D).
        for (const gs_hlod_bundle::ObjectDemand &demand : demands) { undrawn.view_splats += demand.splats; }
        MutexLock refusal_lock(state.hlod_instance_refusal_mutex);
        state.hlod_instance_refused_keys.clear();
        for (uint32_t index : admission.refused) {
            state.hlod_instance_refused_keys.push_back(demands[index].instance_key);
            undrawn.refused_splats += demands[index].splats;
        }
        undrawn.over_view = state.hlod_instance_refused_keys;
        undrawn.over_view.sort();
        undrawn.over_memory = state.hlod_instance_admission_refused_keys;
        undrawn.over_memory.sort();
        if (!undrawn.over_view.is_empty()) { undrawn.splat_limit = object_splat_limit; }
        if (!undrawn.over_memory.is_empty()) { undrawn.memory_limit = state.hlod_objects_only ? hlod_objects_only_cap_for(route_limit) : route_limit; }
        hlod_set_undrawn_objects(state, undrawn);
    }
    gs_hlod_bundle::world_view_caps(world.leaves(), max_splats, splat_cap, state.hlod_streaming, state.hlod_stream_atlas_records, double(records),
            admission, spec.caps.splat_budget, spec.caps.record_budget);
    // The view's whole limit beside the admitted objects, and what the storage holds of it.
    const uint32_t full_records = MIN(overlap_cap, gs_hlod_bundle::world_plus_objects_overlap_records(view_limit, admission.records));
    const uint32_t held_records = MIN(records, rf_records);
    // A previous view may have grown the physical storage. Limit the
    // world's share without touching the actual admission of objects.
    if (streamed_admission) {
        spec.caps.record_budget = MIN(spec.caps.record_budget, MAX(0.0, double(rf_records) - admission.records));
        spec.set_streamed_overlap(records, rf_records, view_limit);
        spec.refinement_record_limit = view_limit;
        // Share only the funded common window outside the visible
        // objects' growth allowance. If they leave, their space is
        // available immediately. Bootstrap keeps its full admitted cap.
        // Nothing is to share once the storage holds the whole limit beside them.
        if (world_record_need > 0.0 && world_record_need < spec.caps.record_budget && !(view_limit && full_records <= held_records)) {
            const uint32_t current = gs_hlod_budget::current_world_share(world_overlap_seed, rf_records, records,
                    uint32_t(world_record_need), gs_hlod_bundle::world_plus_objects_overlap_growth(0u, admission.records));
            spec.refinement_record_limit = view_limit ? MIN(view_limit, current) : current;
        }
    }
    spec.caps.node_budget = world_nodes;
    // One-route PR-8: the world's placement, from the row the shaders read (row 0). The ViewSet selects in the world's
    // own frame and forms each record's offset R s c + T - camera from it; the identity row gives exactly the identity.
    Transform3D world_frame_transform;
    if (world_present && (wind_rows.count() == 0 || !gs_hlod_world_placement::row_transform(wind_rows.instances[0], world_frame_transform) ||
                !gs_hlod_world_placement::placeable(world_frame_transform))) {
        return fallback("unsupported_instance_transform_domain");
    }
    // #1719 (review of #1775): only a view that cuts the world is a known view. A hidden world acquires no identity (above), and
    // a registration with the default one was a phantom owner slot under a constant key.
    if (world_present && state.hlod_streaming && state.hlod_streamer.is_valid()) {
        // Package F1: the streamer checks a staged edit's replacement cut against the caps of the views it knows, in the
        // world's frame (the frame the ViewSet selects in).
        gs_hlod_runtime::CutRequest known_view;
        known_view.frustum_enabled = spec.frustum_enabled;
        if (!gs_hlod_runtime::view_in_instance_frame(world_frame_transform, spec.camera, spec.frustum, spec.frustum_enabled,
                    known_view.camera, known_view.frustum)) {
            return fallback("hlod_view_failed");
        }
        known_view.focal_pixels = spec.focal_pixels;
        known_view.orthographic = spec.orthographic;
        if (spec.orthographic) {
            // Pixels per metre of the world's own frame (as ViewSet::select() forms it per instance).
            known_view.focal_pixels = spec.focal_pixels * double(world_frame_transform.basis.get_column(0).length());
        }
        known_view.tau_pixels = spec.tau_pixels;
        known_view.resolvable_pixels = spec.resolvable_pixels;
        known_view.crossfade = spec.crossfade;
        known_view.fade_frames = spec.fade_frames;
        known_view.record_budget = spec.caps.record_budget;
        // Edit feasibility uses a cold cut, without a moving camera's allowance.
        known_view.refinement_record_limit = spec.refinement_record_limit;
        known_view.tile_area = spec.tile_area;
        known_view.splat_budget = spec.caps.splat_budget;
        known_view.node_budget = spec.caps.node_budget;
        known_view.page_splats = spec.page_splats;
        known_view.page_budget = spec.page_budget;
        // Keyed by the view's real HLOD identity: a constant key made the second viewport overwrite the first.
        if (!register_hlod_known_view(identity, known_view)) {
            // PR-5b review: never admitted unregistered (no edit feasibility, no owner slot): refused, with the reason.
            return fallback("hlod_view_registration_refused");
        }
    }
    // One asset, one identity-placed instance holding the whole view's caps. The GPU-side sort/record/draw
    // buffers and the payload are already inside the route ledger above (route_bytes), so the ViewSet
    // budget is the remaining headroom and charges only what it allocates on the CPU (histories, draw records).
    snapshot.hierarchy_revision = world_present ? input->source_revision : 0u;
    // The render-frame origin and its revision come from the module's origin context (the director), so a shift
    // invalidates this view's cut in ViewSet::select(). The GPU consumes the per-draw camera-relative offset of each
    // record (DrawnNodeGPU), formed in double against this origin; every frame-dependent cache of the route is keyed
    // on the same revision (hlod_origin_revision).
    //
    // The fallback below stays until the end-of-stack GPU gate has captured a far-origin near-detail frame, a
    // multi-view frame and an origin shift on a real device. The CPU side (offsets in double, record layout, keys,
    // the GLSL camera-relative function against a double reference) is tested, but the shifted-origin GPU frame is
    // not: this route never draws a frame it could not verify. Removing the guard is this one line.
    snapshot.origin = gs_world_frame::PreciseCoord();
    snapshot.origin_revision = 0;
    if (const GaussianSplatSceneDirector *origin_director = GaussianSplatSceneDirector::get_singleton()) {
        origin_director->get_world_origin(snapshot.origin, snapshot.origin_revision);
    }
    if (snapshot.origin != gs_world_frame::PreciseCoord()) { return fallback("hlod_world_origin_shifted"); }
    {
        const double camera_delta[3] = { double(spec.camera.x), double(spec.camera.y), double(spec.camera.z) };
        spec.camera_precise_valid = snapshot.origin.translated(camera_delta, spec.camera_precise);
    }
    // PR1b: the admitted objects' draw records, one per (row, chunk), after the world's. The payload is asset-local, so the
    // offset is T - camera, formed in double against the same origin (and revision) as the world's offsets.
    for (uint32_t index : admission.admitted) {
        const gs_hlod_bundle::ObjectDemand &demand = demands[index];
        if (!spec.camera_precise_valid) { return fallback("hlod_instance_camera_frame_invalid"); }
        const InstanceDataGPU &r = state.hlod_instance_row_data.instances[demand.row];
        Vector3 offset;
        if (!gs_hlod_bundle::instance_camera_offset(Vector3(r.translation_scale[0], r.translation_scale[1], r.translation_scale[2]),
                    snapshot.origin, spec.camera_precise, offset)) {
            return fallback("hlod_instance_offset_invalid");
        }
        gs_hlod_bundle::append_instance_draws(state.hlod_instance_region, world_nodes, demand.row, demand.asset_index, offset,
                state.hlod_instance_draws);
    }
    instance_draws_ready = true;
    instance_draws_origin_revision = snapshot.origin_revision;
    {
        // Shadow casters: which rows cast (row 0 = the world's own cast_shadow), and the admitted objects' splats among them.
        LocalVector<uint64_t> caster_keys;
        if (hlod_shadow_rows_latched() && previous_casters.row_casts.size() == state.hlod_instance_row_keys.size()) {
            instance_casters.row_casts = previous_casters.row_casts;
        } else {
            // P0 absent: row 0 is the empty row and never casts (no world record exists to cast).
            const bool world_casts = director->collect_hlod_shadow_caster_keys_for_renderer(this, caster_keys) && world_present;
            gs_shadow_caster::build_row_casts(state.hlod_instance_row_keys, world_casts, caster_keys, instance_casters.row_casts);
        }
        instance_casters.instance_records = state.hlod_instance_draws.size();
        instance_casters.instance_splats = gs_shadow_caster::admitted_instance_splats(state.hlod_instance_region, demands.ptr(),
                demands.size(), admission, instance_casters.row_casts);
        // The payload layout of the relative bundle the casters read, and the bit depths it was packed with (A7b, #1593).
        instance_casters.quantized = state.hlod_relative.quantized;
        instance_casters.position_bits = state.hlod_position_bits;
        instance_casters.scale_bits = state.hlod_scale_bits;
        instance_casters.camera = spec.camera; // The objects' offsets were formed against it (above).
        // The world's placement its records' offsets are formed for: a shadow pass after a move re-forms them
        // (gs_hlod_world_placement::reform_offset, renderer/hlod_shadow_light_view.h).
        instance_casters.world_row = wind_rows.count() > 0 ? wind_rows.instances[0] : InstanceDataGPU{};
        instance_casters.origin_revision = snapshot.origin_revision;
        instance_casters_ready = true;
    }
#ifdef TESTS_ENABLED
    // Test-only: a world held idle, with this view's objects formed (the state a loading cut is in, or since PR-11a-1 any
    // refusal of a whole-tree world after the objects were admitted).
    if (world_present && state.hlod_test_hold_world_idle.load(std::memory_order_acquire)) {
        return fallback("hlod_test_world_held_idle");
    }
#endif
    // P0 absent: no world cut. The frame's draw list is the admitted objects' records alone.
    uint32_t selected_count = 0;
    uint64_t world_record_splats = 0;
    Ref<GaussianSplatHlodRuntimeData> served = input;
    auto &bundle = state.hlod_relative;
    if (world_present) {
        snapshot.budget = gs_hlod_runtime::ResidencyBudget();
        // A FRAME_OVER_BUDGET hold (above): the retiring bytes are not held against this view's histories either.
        snapshot.budget.physical_bytes = replacing ? hlod_light_view_physical_budget() : gs_hlod_budget::sat_add(
                state.device_vram_ledger.headroom(), budget_hold ? state.hlod_route_ledger.retiring_bytes() : 0u);
        snapshot.assets.resize(1);
        snapshot.instances.resize(1);
        if (state.hlod_streaming) {
            // The publication boundary of a staged edit: commit, adopt, then select, structurally (one function, tested).
            served = hlod_stream_commit_boundary();
            if (served.is_null()) {
                // A failed commit part-way: the bundle cannot be trusted. Release; the rebuild serves the last COMMITTED
                // snapshot (hlod_committed_edit), and until then the world draws nothing (hlod_edit_blanks_frame).
                state.hlod_edit_event = "hlod_edit_commit_unusable";
                release_hlod_resources();
                state.hlod_reason = "hlod_edit_commit_unusable";
                return false;
            }
        }
        // Key, served snapshot, resident mask and the transition charge (#1598: the owner slot of the view registered above).
        form_hlod_world_snapshot_asset(served, snapshot.assets.write[0]);
        gs_hlod_runtime::SnapshotInstance &instance = snapshot.instances.write[0];
        instance.instance_key = 1;
        instance.asset_index = 0;
        // The world node's placement (row 0, one-route PR-8); the identity row gives the identity placement, world ==
        // asset frame (the tree origin is double).
        if (!gs_hlod_world_placement::row_placement(wind_rows.instances[0], snapshot.origin, instance.placement)) {
            return fallback("unsupported_instance_transform_domain");
        }
        instance.caps = spec.caps;
        instance.displacement_margin = wind_rows.count() > 0 && row_displaced(wind_rows.instances[0]) ? wind_d_max : 0.0;
        instance.steady_push_active = steady_push_mask != 0 && gs_wind::row_has_effectors(wind_rows.instances[0], steady_push_mask);
#ifdef TESTS_ENABLED
        // FORCING control: leaves the runtime scenario's visible-image assertion intact.
        if (OS::get_singleton()->get_environment("GODOTGS_TEST_DISABLE_WIND_BOUND_INFLATION") == "1") {
            instance.displacement_margin = 0.0;
        }
#endif
        if (streamed_admission && world_overlap_seed != UINT32_MAX) {
            state.hlod_world_overlap_target_records = view_limit ? view_limit : rf_records;
            state.hlod_world_overlap_refinement_limit = spec.refinement_record_limit;
            state.hlod_world_overlap_seed_records = world_overlap_seed;
            state.hlod_world_overlap_admitted_records = rf_records;
            state.hlod_world_overlap_budget_records = spec.refinement_record_limit ?
                    MIN(spec.caps.record_budget, double(spec.refinement_record_limit)) : spec.caps.record_budget;
        }
        const uint64_t start = OS::get_singleton()->get_ticks_usec();
        // The new streamer has only its primed root. Both atlases must
        // contain the exact list that the next shadow publication can use.
        // Keep all caps and normal bootstrap checks. If no such cut exists,
        // abandon the candidate and let the full old residency serve the view.
        const bool shared_root = state.hlod_pending_candidate.resize_frame.is_set();
        if (shared_root) { snapshot.assets.write[0].resident = state.hlod_pending_candidate.streamer->resident_mask(); }
        HlodViewOutcome outcome = frame_context_manager.select_hlod_view(identity, input->get_instance_id(), snapshot, spec);
        if (shared_root && (!outcome.active() || outcome.record_count != 1 || outcome.records[0].node != 0)) {
            state.hlod_resize.release_first = state.hlod_view_extent.allocated;
            ++state.hlod_resize.cancelled;
            hlod_drop_pending_candidate(this, false);
            snapshot.assets.write[0].resident = state.hlod_streamer->resident_mask();
            outcome = frame_context_manager.select_hlod_view(identity, input->get_instance_id(), snapshot, spec);
        }
        state.hlod_cpu_cut_usec = OS::get_singleton()->get_ticks_usec() - start;
        if (streamed_admission && outcome.view.used_funded_limit) {
            const double paid = view_limit ? MIN(spec.caps.record_budget, double(view_limit)) : spec.caps.record_budget;
            state.hlod_world_overlap_refinement_limit = view_limit;
            state.hlod_world_overlap_budget_records = paid;
            // Do not request another allocation or readmission for a
            // refinement already paid for by this view.
            gs_hlod_bundle::recognize_used_world_records(state.hlod_overlap_world_need, outcome.view.funded_records, records, paid);
        }
        // #1472: what the record cap alone refused this cut (a refinement, a residency demand or the root), as the storage
        // that would admit it next to the objects' reserve. The next frame's safe point grows the storage to it (above).
        // A complete cut that refused a loaded pair of blended levels names no demand, and the count does not say which cap refused it:
        // pages, splats, nodes or records. A guess: records, once the cut fills half of its record cap. Wrong above it, the storage
        // grows once for nothing; wrong below it, a single pair that costs the other half stays out.
        const bool complete = outcome.view.worst_status == gs_hlod_runtime::CutHistory::COMPLETE;
        const double pair_budget = spec.refinement_record_limit ? MIN(spec.caps.record_budget, double(spec.refinement_record_limit)) : spec.caps.record_budget;
        const bool pairs_refused = streamed_admission && complete && outcome.view.fade_refused > 0 &&
                outcome.view.estimated_records > 0.5 * gs_hlod_runtime::kRecordAdmissionFactor * pair_budget;
        if (outcome.view.record_demand > 0.0 || pairs_refused) {
            uint32_t need = outcome.view.record_demand <= 0.0 ? 0u : streamed_admission && spec.refinement_record_limit
                    ? gs_hlod_bundle::streamed_world_record_request(state.hlod_overlap_world_need, outcome.view.record_demand,
                            admission.records, records, rf_records, view_limit)
                    : gs_hlod_bundle::world_demand_overlap_records(outcome.view.record_demand, admission.records);
            // A complete cut can only ask for refinements within its limit, and would like the storage to hold all of it.
            // A missing bootstrap can ask for its cheapest admissible frontier.
            uint32_t wish = 0;
            if (!complete) {
                wish = UINT32_MAX; // Mandatory: no other view's wish turns this demand into an optional one.
            } else if (view_limit) {
                need = MIN(need, full_records);
                if (full_records > held_records) {
                    wish = MIN(overlap_cap, gs_hlod_bundle::world_plus_objects_overlap_growth(view_limit, admission.records));
                }
            } else if (need == 0) {
                wish = MIN(overlap_cap, gs_hlod_bundle::world_demand_overlap_growth(held_records)); // No limit: a step at a time.
            }
            state.hlod_world_overlap_wish_records = MAX(state.hlod_world_overlap_wish_records, wish);
            state.hlod_world_overlap_demand_records = MAX(state.hlod_world_overlap_demand_records, need);
            state.hlod_world_overlap_demand_build = state.hlod_bundle_builds;
        }
        gs_hlod_runtime::CutHistory::Result diagnostic_cut;
        const gs_hlod_runtime::CutHistory *diagnostic_history = frame_context_manager.get_hlod_view_set().cut_diagnostics(
                RenderFrameContextManager::hlod_view_key(identity), instance.instance_key, diagnostic_cut);
        if (outcome.view.view_key == RenderFrameContextManager::hlod_view_key(identity) && diagnostic_history &&
                diagnostic_cut.status != gs_hlod_runtime::CutHistory::INVALID) {
            state.hlod_cut_telemetry.capture(*diagnostic_history, diagnostic_cut, world_nodes,
                    outcome.active() ? outcome.records : nullptr, outcome.active() ? outcome.record_count : 0u);
        }
        if (state.hlod_streaming) {
            state.hlod_streamer->capture_placement_reserve(
                    diagnostic_history && outcome.view.view_key == RenderFrameContextManager::hlod_view_key(identity) ?
                    diagnostic_cut : gs_hlod_runtime::CutHistory::Result());
            // Desired(view) is demand only: it requests, it never makes anything drawable. It is available while the
            // view is still loading, which is exactly when the coarse frontier has to be requested.
            uint32_t desired_count = 0;
            const gs_hlod_runtime::DesiredRecord *desired = frame_context_manager.get_hlod_view_set().desired(
                    RenderFrameContextManager::hlod_view_key(identity), desired_count);
            HlodNodeStreamer::Buffers stream_buffers;
            stream_buffers.atlas = state.hlod_relative.buffers.atlas_gaussian_buffer;
            stream_buffers.page_table = state.hlod_relative.buffers.hlod_page_table_buffer;
            stream_buffers.page_owner = state.hlod_relative.buffers.hlod_page_owner_buffer;
            stream_buffers.chunk_meta = state.hlod_relative.buffers.chunk_meta_buffer;
            stream_buffers.quantization = state.hlod_relative.buffers.quantization_buffer;
            stream_buffers.invalidate_content_range = hlod_invalidate_content_range;
            stream_buffers.invalidation_context = this;
            state.hlod_streamer->update(get_device_state().rd, stream_buffers, desired, desired_count,
                    outcome.active() ? outcome.records : nullptr, outcome.active() ? outcome.record_count : 0u,
                    RenderFrameContextManager::hlod_view_key(identity));
            state.hlod_edit_event = state.hlod_streamer->get_telemetry().edit_event;
#ifdef TESTS_ENABLED
            hlod_edit_probe_step();
#endif
            ++state.hlod_stream_frames;
            if (outcome.active()) {
                ++state.hlod_stream_ready_frames;
                if (state.hlod_stream_first_ready_frame == 0) { state.hlod_stream_first_ready_frame = uint32_t(state.hlod_stream_frames); }
            } else {
                ++state.hlod_stream_loading_frames;
            }
        }
        if (state.hlod_incoming.stream.active) {
            const GaussianSplatHlodRuntimeData &next_world = **state.hlod_incoming.stream.snapshot;
            const int next_max_splats = hlod_next_world_max_splats(next_world);
            gs_hlod_runtime::ViewSpec next_spec = spec;
            gs_hlod_bundle::world_view_caps(next_world.leaf_count, next_max_splats,
                    MIN<uint64_t>(state.hlod_incoming.stream.relative_capacity, MAX<uint64_t>(get_hlod_view_splat_cap(), gs_hlod_bundle::world_need_splats(next_world.leaf_count, next_max_splats))),
                    true, state.hlod_incoming.stream.stream_records, double(records), admission, next_spec.caps.splat_budget, next_spec.caps.record_budget);
            next_spec.caps.record_budget = MIN(next_spec.caps.record_budget, spec.caps.record_budget);
            next_spec.caps.node_budget = uint32_t(next_world.nodes.size());
            _load_incoming_view(RenderFrameContextManager::hlod_view_key(identity), snapshot, next_spec);
        }
        // One-route PR-7 (OD-3): a LOD-off view draws its complete leaves cut or no world splat at all. A cut that still
        // names an interior node because a cap refused part of it, or a view the caps admit no frontier for, is
        // NOT_ADMITTED: counted, warned once, drawn with its admitted objects only (no world record), never thinned and
        // never handed to the canonical route. A streamed world whose leaves are still loading waits, as any loading cut.
        if (lod_off) {
            gs_hlod_lod_off::Verdict verdict = gs_hlod_lod_off::Verdict::LEAVES; // A loading or failed view keeps its reason below.
            if (outcome.active()) {
                const bool diagnostics = diagnostic_history && outcome.view.view_key == RenderFrameContextManager::hlod_view_key(identity) &&
                        diagnostic_cut.status != gs_hlod_runtime::CutHistory::INVALID;
                // The verdict reads the FINAL cut against the instance's caps, never budget_bound: the selector sets that for
                // an over-cap root and keeps it after its bootstrap refined to a frontier that fits (Codex review of #1583).
                // No diagnostics of this view's cut: it cannot be checked, so it is refused (fail closed).
                gs_hlod_lod_off::CutFacts facts = gs_hlod_lod_off::final_cut_facts(diagnostic_cut, instance.caps.splat_budget,
                        instance.caps.node_budget, instance.caps.record_budget);
                facts.diagnostics = facts.diagnostics && diagnostics;
                facts.demand_truncated = outcome.view.desired_truncated;
                // LOADING only where the selector demanded the missing children of every interior node it kept (MISS_DEMANDED),
                // never for a miss a cap blocked (Codex review of #1583): that demands nothing and would wait for ever.
                // Against `served`, the snapshot this cut was selected from (#1586): hlod_lod_off_verdict() reads it.
                verdict = hlod_lod_off_verdict(outcome.record_count,
                        [&](uint32_t i) { return outcome.records[i].node; },
                        [&](uint32_t p_node) { return diagnostics && gs_hlod_lod_off::miss_demanded(*diagnostic_history, p_node); },
                        facts);
                if (verdict == gs_hlod_lod_off::Verdict::LOADING) {
                    // The streamer must be making progress on that demand; the same stall rule as a loading view below.
                    const bool streaming = state.hlod_streaming && state.hlod_streamer.is_valid();
                    if (streaming && state.hlod_streamer->root_failed()) { return fallback("hlod_stream_root_load_failed"); }
                    const HlodNodeStreamer::Telemetry *t = streaming ? &state.hlod_streamer->get_telemetry() : nullptr;
                    if (t && t->stall_frames < 60) { return fallback("hlod_stream_loading"); }
                    if (t && t->blocked_groups_this_frame > 0) { return fallback("hlod_stream_node_load_failed"); }
                    // A whole-tree bundle holds every node (nothing loads), or the demand stalled waiting for page capacity.
                    verdict = gs_hlod_lod_off::Verdict::NOT_ADMITTED;
                }
            } else if (outcome.view.readiness == gs_hlod_runtime::ViewSet::NOT_ADMITTED && !outcome.view.reservation_exceeded) {
                verdict = gs_hlod_lod_off::Verdict::NOT_ADMITTED;
                state.hlod_budget_bound_frames += outcome.fallback.budget_bound_frames;
            } else if (outcome.view.readiness == gs_hlod_runtime::ViewSet::LOADING && state.hlod_streaming && state.hlod_streamer.is_valid() &&
                    !state.hlod_streamer->root_failed() && state.hlod_streamer->get_telemetry().stall_frames >= 60 &&
                    state.hlod_streamer->get_telemetry().blocked_groups_this_frame == 0) {
                // A bootstrap still missing residency whose demand stalled waiting for page capacity: the leaves cut does not
                // fit the atlas (the LOD-on view reports hlod_stream_not_admitted_atlas_budget here).
                verdict = gs_hlod_lod_off::Verdict::NOT_ADMITTED;
            }
            lod_off_refusal = gs_hlod_lod_off::hlod_lod_off_refusal_reason(verdict);
            if (lod_off_refusal) {
                ++state.hlod_lod_off_not_admitted_frames;
                note_hlod_view_refusal(lod_off_refusal, false); // Its own warning follows.
                WARN_PRINT_ONCE(vformat("[GaussianSplatRenderer] LOD off: the world's leaves cut does not fit this view's caps (%s); the view "
                                        "draws no world splats instead of a thinner cut. See render stats hlod_lod_off_not_admitted_frames "
                                        "and hlod_reason.", lod_off_refusal));
            }
        }
        // Every non-success readiness or admission result is a refused view with an explicit reason (no world splat is
        // drawn, PR-11a-1); an active cut is only ever a READY (complete) view, never an empty or partial one.
        if (!lod_off_refusal && !outcome.active()) {
            if (served->has_edits() && outcome.view.edit_forced) { ++state.hlod_edit_forced_frames; }
            if (served->has_edits() && state.hlod_streaming && !state.hlod_streamer->root_failed() &&
                    outcome.view.readiness != gs_hlod_runtime::ViewSet::FAILED && outcome.view.edit_forced) {
                // The replacement cut of an edited world is not drawable yet: say so with a reason of its own (P2-3).
                const HlodNodeStreamer::Telemetry &edit_t = state.hlod_streamer->get_telemetry();
                if (outcome.view.readiness == gs_hlod_runtime::ViewSet::LOADING && edit_t.stall_frames < 60) {
                    return fallback("hlod_edit_replacement_loading");
                }
                return fallback("hlod_edit_replacement_not_admitted");
            }
            state.hlod_budget_bound_frames += outcome.fallback.budget_bound_frames;
            state.hlod_root_dropped_frames += outcome.fallback.root_dropped_frames;
            if (outcome.fallback.root_dropped_frames) {
                WARN_PRINT_ONCE("HLOD found no complete frontier within the admission caps; the view draws no world splats. See hlod_root_dropped_frames and hlod_reason.");
            }
            if (state.hlod_streaming) {
                // Loading, not admitted and failed are different states (ADR 14.2); a stalled or failed stream
                // must not read as an ordinary load.
                const HlodNodeStreamer::Telemetry &t = state.hlod_streamer->get_telemetry();
                if (state.hlod_streamer->root_failed()) { return fallback("hlod_stream_root_load_failed"); }
                if (outcome.view.readiness == gs_hlod_runtime::ViewSet::LOADING) {
                    if (t.stall_frames < 60) { return fallback("hlod_stream_loading"); }
                    // A stalled child has either failed its load (ADR 14.2) or is waiting for page capacity.
                    if (t.blocked_groups_this_frame > 0) { return fallback("hlod_stream_node_load_failed"); }
                    return fallback("hlod_stream_not_admitted_atlas_budget");
                }
            }
            return fallback(outcome.fallback.reason);
        }
        // Draw records are ordered by NodeKey, not by selection order. The GPU treats the list as a lookup table
        // (depth_compute stores the chunk index per splat, tile_binning reads entries[index]); no consumer depends
        // on entry order, and the splat order itself comes from an atomic append plus the depth sort.
        if (served->has_edits() && outcome.view.edit_forced) { ++state.hlod_edit_forced_frames; } // A drawn cut that replaced a stale ancestor.
        selected_count = lod_off_refusal ? 0u : outcome.record_count; // A refused LOD-off view draws no world record.
        if (selected_count > world_nodes || uint64_t(selected_count) + state.hlod_instance_draws.size() > uint64_t(bundle.draw_entries.size())) {
            return fallback("hlod_view_failed");
        }
        uint32_t test_nonresident_node = UINT32_MAX;
#ifdef TESTS_ENABLED
        if (state.hlod_streaming && selected_count > 0 && GSSplatIdentityTestControl::force_nonresident_draw.load()) {
            for (uint32_t node = 1; node < world_nodes; ++node) {
                if (state.hlod_streamer->get_residency().state(node) != gs_hlod_runtime::NodeResidency::ABSENT) { continue; }
                const ChunkMetaGPU cleared = {};
                if (get_device_state().rd->buffer_update(bundle.buffers.chunk_meta_buffer, node * sizeof(ChunkMetaGPU), sizeof(cleared), &cleared) == OK) {
                    test_nonresident_node = node;
                }
                break;
            }
        }
#endif
        auto actual_draw_node = [&](uint32_t i) { return i == 0 && test_nonresident_node != UINT32_MAX ? test_nonresident_node : outcome.records[i].node; };
        if (state.hlod_streaming) {
            // Absence of a signal is not a pass: re-check that every drawn node is resident-ready before its record
            // reaches the GPU. The selector only sees resident nodes, so a miss here is a contract violation.
            for (uint32_t i = 0; i < selected_count; ++i) {
                if (state.hlod_streamer->get_residency().state(actual_draw_node(i)) != gs_hlod_runtime::NodeResidency::RESIDENT) {
                    ++state.hlod_stream_nonresident_drawn;
#ifdef TESTS_ENABLED
                    if (actual_draw_node(i) == test_nonresident_node) { continue; }
#endif
                    return fallback("hlod_stream_drawn_node_not_resident");
                }
            }
        }
        state.clear_hlod_level_drawn();
        world_shadow_versions.resize(selected_count);
        for (uint32_t i = 0; i < selected_count; ++i) {
            world_shadow_versions[i] = gs_shadow_refresh::hash_value(outcome.records[i].version.content_revision,
                    outcome.records[i].version.bake_rule_revision);
            const uint32_t node = actual_draw_node(i);
            // The ViewSet formed camera_offset in double for snapshot.origin_revision; every world record names the
            // world's row (row 0, placed by the world node's transform, one-route PR-8). BV-04b: the record carries the node's HLOD level (height) so the
            // emit pass can count records per splat per level.
            const uint32_t level = input->nodes[node].topology.height;
            bundle.draw_entries.write[i] = gs_hlod_gpu::make_drawn_node(gs_hlod_bundle::WORLD_ROW, node, outcome.records[i].camera_offset, level,
                    outcome.records[i].fade);
            const uint32_t level_slot = gs_hlod_level_stat_slot(level);
            state.hlod_level_drawn_nodes[level_slot]++;
            state.hlod_level_drawn_splats[level_slot] += input->nodes[node].topology.payload_count;
            state.hlod_selected_parents += !input->nodes[node].topology.is_leaf() ? 1u : 0u;
        }
        for (uint32_t i = 0; i < selected_count; ++i) {
            world_record_splats += input->nodes[outcome.records[i].node].topology.payload_count;
        }
        state.hlod_selected_nodes = selected_count;
        state.hlod_selected_splats = lod_off_refusal ? 0u : outcome.view.selected_splats;
        state.hlod_estimated_records = outcome.view.estimated_records;
        state.hlod_visited_nodes = uint32_t(std::min<uint64_t>(outcome.view.visited_nodes, UINT32_MAX));
        state.hlod_budget_bound_frames += outcome.view.budget_bound ? 1u : 0u;
    } // world_present
    const uint32_t instance_records = state.hlod_instance_draws.size();
    if (uint64_t(selected_count) + instance_records > uint64_t(bundle.draw_entries.size())) { return fallback("hlod_view_failed"); }
    // #1674 (high priority): the GPU emits one splat ref per splat of every listed record into buffers sized for the bundle's
    // capacity (the splat refs, max_visible_splats) and sorts them in the sort buffers. A list that names more splats than
    // either holds, because the capacity the bundle was built with disagrees with the contract the frame drew from, would
    // write past them. It is refused (nothing drawn this frame, objects included, counted and keyed), never drawn.
    {
        uint64_t list_splats = world_record_splats + state.hlod_instance_reserve_splats;
#ifdef TESTS_ENABLED
        list_splats += state.hlod_test_capacity_skew.load(std::memory_order_acquire);
#endif
        const SortBufferHandles sort_handles = subsystem_state.sorting_pipeline->get_buffer_handles();
        if (list_splats > uint64_t(draw_bound) || !sort_handles.valid || list_splats > uint64_t(sort_handles.capacity)) {
            ++state.hlod_capacity_mismatch_frames;
            ERR_PRINT_ONCE(vformat("[GaussianSplatRenderer] HLOD draw list names %d splats, more than the draw bound (%d) or sort buffers (%d) "
                                   "hold; the frame is refused instead of writing past them (hlod_capacity_contract_mismatch, #1674).",
                    int64_t(list_splats), int64_t(draw_bound), int64_t(sort_handles.valid ? sort_handles.capacity : 0u)));
            state.hlod_instance_draws.clear();
            instance_draws_ready = false;
            return fallback("hlod_capacity_contract_mismatch");
        }
    }
    // The objects' records follow the world's: one draw list, one depth sort (record order is a lookup table, not a draw
    // order; the depth sort orders world and object splats together).
    for (uint32_t k = 0; k < instance_records; ++k) {
        bundle.draw_entries.write[selected_count + k] = state.hlod_instance_draws[k];
    }
    const uint32_t draw_count = selected_count + instance_records;
    RenderingDevice *rd = get_device_state().rd;
    // Upload to the relative candidate only; no canonical RID is modified.
    const uint32_t counters[3] = { draw_count, 0u, 0u };
    if ((draw_count && rd->buffer_update(bundle.buffers.visible_chunk_buffer, 0,
                draw_count * sizeof(DrawnNodeGPU), bundle.draw_entries.ptr()) != OK) ||
            rd->buffer_update(bundle.buffers.counter_buffer, 0, sizeof(counters), counters) != OK) {
        return fallback("draw_list_upload_failed");
    }
    bundle.draw_list_signature = hlod_draw_list_signature(bundle.draw_entries.ptr(), draw_count);
    ++state.hlod_draw_list_uploads;
    bundle.buffers.hlod_draw_count = draw_count;
    state.hlod_world_draw_records = selected_count;
    state.hlod_instance_draw_records = instance_records;
    // The uploaded offsets are valid for exactly this revision; publish_hlod_bundle() copies it into the buffers the
    // sort and tile caches key on.
    bundle.buffers.hlod_origin_revision = snapshot.origin_revision;
    state.hlod_origin_revision = snapshot.origin_revision;
    if (!publish_hlod_bundle(true)) { return false; }
#ifdef TESTS_ENABLED
    state.hlod_test_frame_content_generation = state.hlod_relative.buffers.hlod_content_generation;
#endif
    if (state.hlod_instance_generation != wind_row_generation) {
        // A main-thread row edit raced selection. Its new amplitude was not bounded by this cut.
        return fallback("hlod_wind_rows_changed_during_selection");
    }
    // Streamed world nodes passed fail-closed page-table publication; instance tails remain contiguous.
    state.hlod_drawn_nodes_paged = state.hlod_streaming ? selected_count : 0u;
    state.hlod_drawn_nodes_contiguous = instance_records + (state.hlod_streaming ? 0u : selected_count);
    state.hlod_drawn_nodes_paged_total += state.hlod_drawn_nodes_paged;
    state.hlod_drawn_nodes_contiguous_total += state.hlod_drawn_nodes_contiguous;
    state.hlod_frame_active = true;
    state.hlod_reason = lod_off_refusal ? lod_off_refusal : "active";
    if (p_context.pass_kind == RenderPassKind::MAIN_VIEW) { state.hlod_record_shrink.drew_nothing = draw_count == 0 && !lod_off_refusal; }
    if (p_context.pass_kind == RenderPassKind::MAIN_VIEW && instance_casters_ready) {
        // The next frame's shadow passes draw exactly this list (renderer/hlod_shadow_caster_plan.h): its offsets were
        // formed against spec.camera, its objects are the admitted ones.
        publish_shadow_casters(selected_count, world_record_splats);
        // The world was drawn by this view (an active cut, possibly empty in its frustum): its light views may cast it.
        state.hlod_shadow_record_world_drawn = world_present;
    }
    if (p_context.pass_kind == RenderPassKind::MAIN_VIEW) {
        // #1313: the list uploaded above, world records first. A LOD-off view whose leaves cut was refused drew no world
        // record: its world is a dropped source and its key is the skip reason.
        gs_hlod_sources::ViewCounters &counters = state.hlod_view_counters;
        count_view_sources(bundle.draw_entries.ptr(), selected_count, world_record_splats, instance_records);
        counters.skip_reason = lod_off_refusal ? String(lod_off_refusal) : String("none");
        counters.dropped_sources = admission.refused.size() + ((lod_off_refusal && world_present) ? 1u : 0u) + world_producer_dropped +
                counters.unprepared_objects;
    }
    return true;
}

bool GaussianSplatRenderer::get_hlod_device_byte_measurement(uint64_t &r_bytes) const {
    // RD buffer_memory is decremented only when _free_pending_resources actually
    // destroys its retired buffer (rendering_device.cpp). This device-wide superset
    // includes shared/common/retired buffers once; it is not process VRAM.
    RenderingDevice *rd = get_device_state().rd;
    if (!rd || tile_renderer_state.renderer.is_null()) { return false; }
    uint64_t textures = 0;
    if (!tile_renderer_state.renderer->get_hlod_texture_byte_upper_bound(textures)) { return false; }
    const OutputCompositor *compositor = subsystem_state.output_compositor.ptr();
    uint64_t scratch = 0;
    if (!compositor || !compositor->get_hlod_scratch_byte_upper_bound(rd, scratch)) { return false; }
    if (scratch > UINT64_MAX - textures) { return false; }
    textures += scratch;
    textures = gs_hlod_budget::sat_add(textures, get_resource_state().hlod_transparent_order.live_bytes);
    uint64_t buffers = rd->get_memory_usage(RD::MEMORY_BUFFERS);
#ifdef TESTS_ENABLED
    buffers = gs_hlod_budget::sat_add(buffers, get_resource_state().hlod_test_foreign_device_bytes.load(std::memory_order_acquire));
#endif
    if (textures > UINT64_MAX - buffers) { return false; }
    r_bytes = buffers + textures;
    return true;
}

bool GaussianSplatRenderer::get_hlod_owned_byte_upper_bound(uint64_t &r_bytes) const {
    // PR-11a-3c3 (plan section 4, K2): the route's own bytes. The availability is the device-wide measurement's (the tile
    // texture and compositor ledgers must be valid): the route's sources read the same ledgers.
    RenderingDevice *rd = get_device_state().rd;
    uint64_t device_bytes = 0;
    if (!rd || !get_hlod_device_byte_measurement(device_bytes)) { return false; }
    const auto &state = get_resource_state();
    RouteOwnedLedger &ledger = state.hlod_route_ledger;
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs && rs->is_on_render_thread()) {
        const uint64_t start = OS::get_singleton()->get_ticks_usec();
        const gs_hlod_route_clock::DeviceFrame frame(rd->get_captured_timestamps_frame());
        if (state.hlod_route_ledger_device != rd->get_device_instance_id()) {
            // Review K-m4: bytes counted on another device are not this one's.
            ledger.clear();
            state.hlod_route_ledger_device = rd->get_device_instance_id();
        }
        const Ref<TileRenderer> &tile = tile_renderer_state.renderer;
        const uint64_t bundle_live = state.hlod_bundle_allocated_bytes > state.hlod_retired_bytes
                ? state.hlod_bundle_allocated_bytes - state.hlod_retired_bytes : 0u;
        ledger.observe(RouteOwnedLedger::BUNDLE, bundle_live, state.hlod_retired_bytes, frame);
        const Ref<GPUSortingPipeline> &sorter = subsystem_state.sorting_pipeline;
        if (sorter.is_valid()) {
            uint64_t sort_bytes = 0;
            // A sorter in a legacy cross-device mode reports nothing: it is not the route's then.
            if (!sorter->get_allocated_buffer_bytes(sort_bytes)) { sort_bytes = 0; }
            sort_bytes += sorter->get_external_sort_buffer_bytes(); // Review P-M3: external sort buffers count as SORT.
            ledger.observe(RouteOwnedLedger::SORT, sort_bytes, sorter->get_retired_buffer_bytes(), frame);
        }
        ledger.observe(RouteOwnedLedger::TILE_BUFFERS, tile->get_hlod_route_buffer_bytes(), tile->get_hlod_route_buffer_retired_bytes(), frame);
        ledger.observe(RouteOwnedLedger::HLOD_SCRATCH, tile->get_hlod_scratch_live_bytes(), tile->get_hlod_scratch_retired_bytes(), frame);
        // Review P-m2: the measurement above reconciled the tile texture and compositor ledgers this call; their live bytes are
        // read without a second reconcile.
        const uint64_t textures = tile->get_hlod_texture_live_bytes_unreconciled();
        const OutputCompositor *compositor = subsystem_state.output_compositor.ptr();
        const uint64_t compositor_bytes = compositor ? compositor->get_hlod_scratch_live_bytes_unreconciled() : 0u;
        ledger.observe(RouteOwnedLedger::TARGET_TEXTURES, textures, tile->get_hlod_texture_freed_bytes(), frame);
        ledger.observe(RouteOwnedLedger::COMPOSITOR, compositor_bytes, compositor ? compositor->get_hlod_scratch_freed_bytes() : 0u, frame);
        ledger.observe(RouteOwnedLedger::SHADOW_CASTER, splat_shadow_caster ? splat_shadow_caster->get_owned_buffer_bytes() : 0u,
                splat_shadow_caster ? splat_shadow_caster->get_freed_buffer_bytes() : 0u, frame);
        auto &order = state.hlod_transparent_order;
        if (rd == RenderingDevice::get_singleton()) { hlod_reconcile_transparent_order(order, rd); }
        ledger.observe(RouteOwnedLedger::TRANSPARENT_ORDER, order.live_bytes, order.freed_bytes, frame);
        // Review L3 (PR #1677 round 1): the frame index is the engine's drawn-frame count read when the device began the frame
        // (RenderingDevice::_begin_frame). With the renderer on its own thread the main thread can be one frame ahead, so the
        // index can advance by two between two device frames; the retire window keeps one frame of margin for that.
        ledger.expire(frame, rd->get_frame_delay() + 1u);
        // The foreign bytes beside the peak: everything the device holds (buffers and textures, retiring ones included, as
        // the route's own count does) less the route's bytes. The guard keeps its basis (device_bytes).
        uint64_t device_all = gs_hlod_budget::sat_add(rd->get_memory_usage(RD::MEMORY_BUFFERS), rd->get_memory_usage(RD::MEMORY_TEXTURES));
#ifdef TESTS_ENABLED
        device_all = gs_hlod_budget::sat_add(device_all, state.hlod_test_foreign_device_bytes.load(std::memory_order_acquire));
#endif
        ledger.sample(device_all);
        state.hlod_device_bytes_last = device_bytes;
        state.hlod_route_measure_usec_last = OS::get_singleton()->get_ticks_usec() - start;
        state.hlod_route_measure_usec_max = MAX(state.hlod_route_measure_usec_max, state.hlod_route_measure_usec_last);
        if (state.hlod_route_measure_frame != frame) {
            if (state.hlod_route_measure_frame.is_set()) {
                state.hlod_route_measure_prev_frame_usec = state.hlod_route_measure_frame_usec;
                state.hlod_route_measure_prev_frame_calls = state.hlod_route_measure_frame_calls;
                state.hlod_route_measure_frame_usec_max = MAX(state.hlod_route_measure_frame_usec_max, state.hlod_route_measure_frame_usec);
            }
            state.hlod_route_measure_frame = frame;
            state.hlod_route_measure_frame_usec = 0;
            state.hlod_route_measure_frame_calls = 0;
        }
        state.hlod_route_measure_frame_usec += state.hlod_route_measure_usec_last;
        ++state.hlod_route_measure_frame_calls;
    }
    r_bytes = ledger.total();
    return true;
}

#ifdef TESTS_ENABLED
uint64_t GaussianSplatRenderer::test_hlod_grid_buffer_bytes(const Vector2i &p_size, int p_tile_size) {
    return hlod_grid_buffer_bytes(p_size, uint64_t(p_tile_size));
}

void GaussianSplatRenderer::test_set_hlod_object_admission_limit_override(int64_t p_bytes) {
    get_resource_state().hlod_test_object_admission_limit_override.store(p_bytes > 0 ? uint64_t(p_bytes) : 0u, std::memory_order_release);
}

void GaussianSplatRenderer::test_set_hlod_route_limit_override(int64_t p_bytes) {
    get_resource_state().hlod_test_route_limit_override.store(p_bytes > 0 ? uint64_t(p_bytes) : 0u, std::memory_order_release);
}

void GaussianSplatRenderer::test_set_hlod_own_view_grids(bool p_enabled) {
    get_resource_state().hlod_test_own_view_grids.store(p_enabled, std::memory_order_release);
}

Vector2i GaussianSplatRenderer::test_get_hlod_view_grid() const {
    return tile_renderer_state.renderer.is_valid() ? tile_renderer_state.renderer->get_provisioned_viewport() : Vector2i();
}

void GaussianSplatRenderer::test_set_hlod_foreign_device_bytes(int64_t p_bytes) {
    get_resource_state().hlod_test_foreign_device_bytes.store(p_bytes > 0 ? uint64_t(p_bytes) : 0u, std::memory_order_release);
}

void GaussianSplatRenderer::test_set_hlod_capacity_skew(int64_t p_splats) {
    get_resource_state().hlod_test_capacity_skew.store(p_splats > 0 ? uint64_t(p_splats) : 0u, std::memory_order_release);
}

uint64_t GaussianSplatRenderer::test_get_hlod_external_sort_bytes() const {
    const Ref<GPUSortingPipeline> &sorter = subsystem_state.sorting_pipeline;
    return sorter.is_valid() ? sorter->get_external_sort_buffer_bytes() : 0u;
}

void GaussianSplatRenderer::test_reset_hlod_route_peak() {
    get_resource_state().hlod_route_ledger.reset_peak();
}

Dictionary GaussianSplatRenderer::test_get_hlod_budget_classes() const {
    const auto &state = get_resource_state();
    const auto &classes = state.hlod_budget_classes;
    Dictionary out;
    out["g"] = int64_t(classes.g);
    out["o"] = int64_t(classes.o);
    out["f"] = int64_t(classes.f);
    out["w"] = int64_t(classes.w);
    out["overlap"] = int64_t(classes.overlap);
    out["margin"] = int64_t(classes.margin);
    out["admission"] = gs_hlod_budget::world_admission_name(state.hlod_world_admission);
    out["reason"] = state.hlod_world_admission_reason;
    return out;
}

void GaussianSplatRenderer::test_set_storage_buffer_range_override(int64_t p_bytes) {
    get_resource_state().hlod_test_storage_buffer_range_override.store(p_bytes > 0 ? uint64_t(p_bytes) : 0u, std::memory_order_release);
}

void GaussianSplatRenderer::test_set_hlod_hold_world_idle(bool p_hold) {
    get_resource_state().hlod_test_hold_world_idle.store(p_hold, std::memory_order_release);
}

bool GaussianSplatRenderer::test_set_per_chunk_quantization(bool p_enabled) {
    const bool previous = g_quantization_config.per_chunk_quantization;
    g_quantization_config.per_chunk_quantization = p_enabled;
    return previous;
}

void GaussianSplatRenderer::test_set_transparent_order_failing_texture(int p_texture) {
    ERR_FAIL_COND(p_texture < -1 || p_texture >= gs_transparent_order::TEXTURE_COUNT);
    gs_transparent_order::stats().test_failing_texture.store(p_texture, std::memory_order_relaxed);
}

void GaussianSplatRenderer::test_set_hlod_publication_failure(int p_failure, bool p_one_shot) {
    ERR_FAIL_COND(p_failure < 0 || p_failure > 9);
    get_resource_state().hlod_test_failure_hits.store(0, std::memory_order_relaxed);
    get_resource_state().hlod_test_failure_one_shot.store(p_one_shot, std::memory_order_relaxed);
    get_resource_state().hlod_test_failure.store(p_failure, std::memory_order_release);
}

void GaussianSplatRenderer::test_force_path_b_once() {
    get_resource_state().hlod_test_force_path_b.store(true, std::memory_order_release);
}

bool GaussianSplatRenderer::test_take_forced_path_b() {
    return get_resource_state().hlod_test_force_path_b.exchange(false, std::memory_order_acq_rel);
}

int64_t GaussianSplatRenderer::test_get_hlod_publication_failure_hits() const {
    return int64_t(get_resource_state().hlod_test_failure_hits.load(std::memory_order_relaxed));
}

bool GaussianSplatRenderer::test_hlod_publication_refuses(int p_failure) {
    auto &state = get_resource_state();
    if (state.hlod_test_failure.load(std::memory_order_acquire) != p_failure) { return false; }
    state.hlod_test_failure_hits.fetch_add(1, std::memory_order_relaxed);
    if (state.hlod_test_failure_one_shot.load(std::memory_order_relaxed)) { state.hlod_test_failure.store(0, std::memory_order_release); }
    return true;
}

void GaussianSplatRenderer::_test_cancel_hlod_publication_observation() {
    Ref<HlodPublicationObservation> observation = test_hlod_observation;
    test_hlod_observation.unref();
    if (observation.is_valid()) { observation->cancel(); }
}

void GaussianSplatRenderer::HlodPublicationObservation::_fail_locked(const String &p_error) {
    if (failed || cancelled) { return; }
    failed = true;
    complete = true;
    result["error"] = p_error;
    result["fatal"] = true;
    result["readback_complete"] = false;
}

void GaussianSplatRenderer::HlodPublicationObservation::fail(const String &p_error) {
    MutexLock lock(mutex);
    _fail_locked(p_error);
}

void GaussianSplatRenderer::HlodPublicationObservation::cancel() {
    MutexLock lock(mutex);
    cancelled = true;
    complete = true;
    result["error"] = "publication_readback_cancelled";
    result["fatal"] = true;
    result["readback_complete"] = false;
}

Callable GaussianSplatRenderer::HlodPublicationObservation::make_callback(
        const Ref<HlodPublicationObservation> &p_observation, int p_slot) {
    if (p_observation.is_null()) { return Callable(); }
    MutexLock lock(p_observation->mutex);
    // Binding the Ref pins only the box until RD releases its queued Callable.
    // No lookup of the releasing renderer/device is needed by a late callback.
    return callable_mp_static(&HlodPublicationObservation::_readback).bind(
            p_observation, int64_t(p_observation->request_id), p_slot, int64_t(p_observation->device_id));
}

void GaussianSplatRenderer::HlodPublicationObservation::_readback(const Vector<uint8_t> &p_bytes,
        const Ref<HlodPublicationObservation> &p_observation, int64_t p_request_id, int p_slot, int64_t p_device_id) {
    if (p_observation.is_null()) { return; }
    MutexLock lock(p_observation->mutex);
    HlodPublicationObservation &observation = *p_observation.ptr();
    if (observation.cancelled || observation.failed || p_request_id <= 0 ||
            observation.request_id != uint64_t(p_request_id) || observation.device_id != uint64_t(p_device_id)) { return; }
    if (p_slot < 0 || p_slot >= 4 || (observation.received_mask & (1u << p_slot)) != 0 ||
            uint64_t(p_bytes.size()) != observation.expected_bytes[p_slot]) {
        observation._fail_locked("publication_readback_incomplete_or_duplicate");
        return;
    }
    // Only actual callback bytes populate observed fields. Expected bytes and all
    // route/source/frame metadata were frozen before the four GPU copies.
    const String hex = String::hex_encode_buffer(p_bytes.ptr(), p_bytes.size());
    if (p_slot < 3) {
        static const char *keys[3] = { "atlas_hex", "instance_hex", "grading_hex" };
        observation.result[keys[p_slot]] = hex;
    } else {
        GaussianSplatting::IndirectDispatchLayout header = {};
        memcpy(&header, p_bytes.ptr(), sizeof(header));
        Dictionary gpu_count = observation.result["gpu_sort_count"];
        gpu_count["header_hex"] = hex;
        gpu_count["header_bytes"] = p_bytes.size();
        gpu_count["dispatch_x"] = header.dispatch_x;
        gpu_count["dispatch_y"] = header.dispatch_y;
        gpu_count["dispatch_z"] = header.dispatch_z;
        gpu_count["element_count"] = header.element_count;
        gpu_count["overflow_flag"] = header.overflow_flag;
        gpu_count["unclamped_total"] = header.unclamped_total;
        observation.result["gpu_sort_count"] = gpu_count;
    }
    observation.received_mask |= 1u << p_slot;
    if (observation.received_mask == 15u) {
        observation.result["readback_complete"] = true;
        observation.result["readback_completed_mask"] = observation.received_mask;
        observation.complete = true;
    }
}

Dictionary GaussianSplatRenderer::test_observe_hlod_publication(int64_t p_request_id) {
    Dictionary result;
    // Explicit TESTS-only snapshots of a bounded main-view fixture. Submit with
    // request_id=0, then poll that request while the normal frame loop advances.
    RenderingServer *server = RenderingServer::get_singleton();
    if (!server || !server->is_on_render_thread()) { result["error"] = "render_thread_required"; return result; }
    if (teardown_resources_started.load(std::memory_order_acquire)) { result["error"] = "renderer_teardown"; return result; }
    if (p_request_id != 0) {
        const Ref<HlodPublicationObservation> observation = test_hlod_observation;
        if (observation.is_null()) { result["error"] = "publication_readback_request_mismatch"; result["fatal"] = true; return result; }
        {
            MutexLock lock(observation->mutex);
            if (p_request_id < 0 || observation->request_id != uint64_t(p_request_id)) {
                result["error"] = "publication_readback_request_mismatch"; result["fatal"] = true; return result;
            }
            result["observation_request_id"] = p_request_id;
            result["pending"] = !observation->complete;
            if (!observation->complete) { return result; }
            result = observation->result.duplicate(true);
            result["pending"] = false;
            result["readback_poll_renderer_frame"] = int64_t(get_frame_state().frame_counter);
        }
        test_hlod_observation.unref();
        // A completed historical snapshot cannot certify a newly installed source
        // or device. Frame/content serials may advance normally during async work;
        // their frozen values still identify the copied frame, never the poll frame.
        const auto &state = get_resource_state();
        const Ref<GaussianData> source = get_scene_state().gaussian_data;
        RenderingDevice *device = get_device_state().rd;
        auto *director = GaussianSplatSceneDirector::get_singleton();
        if (!result.has("error") && (!device || !director || source.is_null() ||
                int64_t(device->get_device_instance_id()) != int64_t(result["device_instance_id"]) ||
                int64_t(source->get_instance_id()) != int64_t(result["source_data_id"]) ||
                int64_t(source->get_content_revision()) != int64_t(result["source_revision"]) ||
                state.hlod_snapshot.is_null() || !state.hlod_snapshot->is_current() ||
                int64_t(state.hlod_snapshot->get_instance_id()) != int64_t(result["input_source_generation"]) ||
                int64_t(director->get_instance_generation_for_renderer(this)) != int64_t(result["current_instance_generation"]) ||
                int64_t(state.instance_grading_defaults_generation.load(std::memory_order_relaxed)) != int64_t(result["current_grading_generation"]))) {
            result["error"] = "publication_readback_identity_changed";
        }
        return result;
    }
    if (test_hlod_observation.is_valid()) { result["error"] = "publication_readback_busy"; result["fatal"] = true; return result; }
    const uint64_t copy_renderer_frame = get_frame_state().frame_counter;
    result["copy_renderer_frame"] = int64_t(copy_renderer_frame);
    const auto &state = get_resource_state();
    const auto &bound = get_instance_pipeline_buffers();
    RenderingDevice *rd = get_device_state().rd;
    const Ref<GaussianData> source = get_scene_state().gaussian_data;
    // PR-11a-1: the HLOD route's bound bundle is always the relative one (path (c), the canonical copy, is gone). Its atlas
    // is checked only for a whole-tree world without objects: the leaves (node-relative, as packed) then the parents.
    const Ref<GaussianSplatHlodRuntimeData> prepared = state.hlod_prepared_snapshot;
    const bool hlod_bound = bound.hlod_relative;
    if (!rd || rd != server->get_rendering_device() || source.is_null() || source->get_count() == 0 || source->get_count() > 64 ||
            bound.quantization_required || !bound.atlas_gaussian_buffer.is_valid() || !rd->buffer_is_valid(bound.atlas_gaussian_buffer) ||
            (hlod_bound && (state.hlod_streaming || state.hlod_objects_only || prepared.is_null() || prepared->is_paged() ||
                                   prepared->has_edits() || state.hlod_instance_region.records != 0 ||
                                   prepared->leaf_count != uint32_t(source->get_count())))) {
        result["error"] = "current_small_raw_whole_tree_fixture_required";
        return result;
    }
    GaussianData::SaveSnapshot snapshot;
    if (source->capture_save_snapshot(snapshot) != OK) { result["error"] = "source_snapshot_failed"; return result; }
    Vector<uint8_t> expected;
    const uint32_t count = snapshot.get_gaussians().size();
    if (count == 0 || count > 64) { result["error"] = "current_small_raw_whole_tree_fixture_required"; return result; }
    const uint32_t parent_count = hlod_bound ? prepared->parent_count : 0u;
    if (!gs_resize_or_fail(expected, uint64_t(count + parent_count) * sizeof(PackedGaussian), "HLOD test expected raw bytes")) {
        result["error"] = "expected_payload_allocation_failed"; return result;
    }
    // The relative bundle packs a leaf's position relative to its node's exact cell center (gs_hlod_pack::pack_node):
    // the expected leaf records come from the SOURCE data with that same subtraction, never from the bundle's packer.
    LocalVector<const double *> leaf_center;
    leaf_center.resize(count);
    for (uint32_t i = 0; i < count; ++i) { leaf_center[i] = nullptr; }
    if (hlod_bound) {
        for (const auto &node : prepared->nodes) {
            if (!node.topology.is_leaf()) { continue; }
            const uint64_t first = node.topology.payload_first;
            if (first + node.topology.payload_count > count) { result["error"] = "current_small_raw_whole_tree_fixture_required"; return result; }
            for (uint32_t i = 0; i < node.topology.payload_count; ++i) { leaf_center[uint32_t(first) + i] = node.exact_cell_center; }
        }
    }
    SHCompressionMetrics metrics;
    const uint32_t high_count = snapshot.get_sh_high_order_count();
    // The source payload itself (absolute positions, as the resident direct publisher packs it): the identity a refused
    // and a recovered publication share although their bound atlases differ (PR-11a-1).
    Vector<uint8_t> source_payload;
    if (!gs_resize_or_fail(source_payload, uint64_t(count) * sizeof(PackedGaussian), "HLOD test source payload")) {
        result["error"] = "expected_payload_allocation_failed"; return result;
    }
    for (uint32_t i = 0; i < count; ++i) {
        PackedGaussian packed = {};
        pack_gaussian(snapshot.get_gaussians()[i], packed, metrics,
                high_count ? snapshot.get_sh_high_order().ptr() + uint64_t(i) * high_count : nullptr,
                snapshot.get_sh_first_order_count(), high_count);
        memcpy(source_payload.ptrw() + uint64_t(i) * sizeof(packed), &packed, sizeof(packed));
    }
    result["source_payload_hex"] = String::hex_encode_buffer(source_payload.ptr(), source_payload.size());
    for (uint32_t i = 0; i < count; ++i) {
        Gaussian g = snapshot.get_gaussians()[i];
        if (hlod_bound) {
            if (!leaf_center[i]) { result["error"] = "current_small_raw_whole_tree_fixture_required"; return result; }
            for (int a = 0; a < 3; ++a) { g.position[a] = float(double(g.position[a]) - leaf_center[i][a]); }
        }
        PackedGaussian packed = {};
        pack_gaussian(g, packed, metrics,
                high_count ? snapshot.get_sh_high_order().ptr() + uint64_t(i) * high_count : nullptr,
                snapshot.get_sh_first_order_count(), high_count);
        memcpy(expected.ptrw() + uint64_t(i) * sizeof(packed), &packed, sizeof(packed));
    }
    // The parents (interior payload, node-relative in the snapshot already) after the leaves, as the bundle orders them.
    for (uint32_t i = 0; i < parent_count; ++i) {
        PackedGaussian packed = {};
        const uint32_t index = count + i;
        pack_gaussian(prepared->gaussian(index), packed, metrics, prepared->high_order_count ? prepared->sh(index) : nullptr,
                prepared->sh_first_order_count(), prepared->high_order_count);
        memcpy(expected.ptrw() + uint64_t(index) * sizeof(packed), &packed, sizeof(packed));
    }
    result["source_leaf_hex"] = String::hex_encode_buffer(expected.ptr(), expected.size());
    result["source_data_id"] = int64_t(source->get_instance_id());
    result["device_instance_id"] = int64_t(rd->get_device_instance_id());
    result["source_revision"] = int64_t(snapshot.get_content_revision());
    result["source_leaf_count"] = count;
    result["source_first_order_count"] = snapshot.get_sh_first_order_count();
    result["source_high_order_count"] = high_count;
    result["bound_atlas_count"] = bound.atlas_gaussian_count;
    result["bound_parent_count"] = parent_count;
    result["input_source_generation"] = state.hlod_snapshot.is_valid() ? int64_t(state.hlod_snapshot->get_instance_id()) : int64_t(0);
    result["input_current"] = state.hlod_snapshot.is_valid() && state.hlod_snapshot->is_current();
    result["prepared_source_generation"] = state.hlod_prepared_snapshot.is_valid() ? int64_t(state.hlod_prepared_snapshot->get_instance_id()) : int64_t(0);
    result["prepared_current"] = is_hlod_prepared_contract_current();
    result["failure_mode"] = state.hlod_test_failure.load(std::memory_order_acquire);
    result["failure_hits"] = int64_t(state.hlod_test_failure_hits.load(std::memory_order_relaxed));
    LocalVector<InstanceDataGPU> instances;
    LocalVector<InstanceGradingGPU> grading;
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director || !bound.instance_buffer.is_valid() || !bound.instance_grading_buffer.is_valid()) {
        result["error"] = "current_instance_contract_missing"; return result;
    }
    if (instance_contract_shape == "hlod_relative") {
        // The HLOD bundle's own rows (PR1b: row 0 the world, rows 1..N the node instances), packed as uploaded. Without node
        // instances this is the one world row build_instance_buffer_for_renderer gives.
        gs_hlod_bundle::Rows hlod_rows;
        LocalVector<uint64_t> hlod_keys;
        hlod_build_admitted_rows(director, hlod_rows.instances, hlod_rows.grading, hlod_rows.asset_ids, hlod_keys);
        if (gs_hlod_bundle::rows_refusal(hlod_rows, state.hlod_prepared_snapshot.is_valid() ? uint64_t(state.hlod_prepared_snapshot->nodes.size()) : 0u,
                    state.hlod_instance_region) != nullptr) {
            result["error"] = "current_hlod_rows_unpackable"; return result;
        }
        gs_hlod_bundle::pack_instance_rows(hlod_rows, state.hlod_instance_region, instances);
        if (!prepare_region_override_rows(instances)) { return Dictionary(); }
        grading = hlod_rows.grading;
    } else {
        director->build_instance_buffer_for_renderer(this, instances, false);
        // Mirror update_instance_buffer(): the region-override segment base (lod.y)
        // is written before upload on this route too (package C).
        if (!prepare_region_override_rows(instances)) { return Dictionary(); }
        director->build_instance_grading_buffer_for_renderer(this, grading, false);
    }
    if (instance_contract_shape != "hlod_relative") {
        // Ordinary resident publication adds its remap generation in placement_pad[1].
        // This is not source payload and is intentionally different from the
        // direct HLOD identity shim; compare each route's complete actual ABI.
        if (!instance_asset_remap.valid || instances.size() != 1) {
            result["error"] = "current_resident_remap_missing"; return result;
        }
        instances[0].ids[0] = 0u;
        instances[0].placement_pad[1] = instance_asset_remap.generation == 0 ? 1u : uint32_t(instance_asset_remap.generation & uint64_t(UINT32_MAX));
    }
    result["expected_instance_hex"] = String::hex_encode_buffer(reinterpret_cast<const uint8_t *>(instances.ptr()), instances.size() * sizeof(InstanceDataGPU));
    result["expected_grading_hex"] = String::hex_encode_buffer(reinterpret_cast<const uint8_t *>(grading.ptr()), grading.size() * sizeof(InstanceGradingGPU));
    result["current_instance_generation"] = int64_t(director->get_instance_generation_for_renderer(this));
    result["current_grading_generation"] = int64_t(state.instance_grading_defaults_generation.load(std::memory_order_relaxed));
    result["relative_capacity"] = MIN<uint32_t>(count, MAX(1, get_performance_settings().max_splats));
    // The frame has already restored the idle bundle. Use the RID captured
    // on the actual sort route, not the currently bound count buffer.
    const RID count_buffer = state.hlod_test_sort_count_buffer;
    const RID expected_count_buffer = state.hlod_frame_active
            ? state.hlod_relative.buffers.instance_count_buffer : bound.instance_count_buffer;
    if (state.hlod_test_sort_frame != get_frame_state().frame_counter ||
            state.hlod_test_sort_source != uint64_t(source->get_instance_id()) ||
            state.hlod_snapshot.is_null() ||
            state.hlod_test_sort_input_generation != uint64_t(state.hlod_snapshot->get_instance_id()) ||
            state.hlod_test_sort_device != rd->get_device_instance_id() ||
            state.hlod_test_sort_relative != state.hlod_frame_active ||
            (state.hlod_frame_active && state.hlod_test_sort_content_generation != state.hlod_test_frame_content_generation) ||
            !count_buffer.is_valid() || count_buffer != expected_count_buffer ||
            get_resource_owner(count_buffer, nullptr) != rd || !rd->buffer_is_valid(count_buffer) ||
            subsystem_state.sorting_pipeline.is_null()) {
        result["error"] = "current_resident_sort_count_provenance_required"; return result;
    }
    Dictionary gpu_count;
    gpu_count["count_buffer_rid"] = int64_t(count_buffer.get_id());
    gpu_count["renderer_frame"] = int64_t(state.hlod_test_sort_frame);
    gpu_count["pass_frame"] = int64_t(state.hlod_test_sort_pass_frame);
    gpu_count["source_data_id"] = int64_t(state.hlod_test_sort_source);
    gpu_count["input_source_generation"] = int64_t(state.hlod_test_sort_input_generation);
    gpu_count["device_instance_id"] = int64_t(state.hlod_test_sort_device);
    gpu_count["content_generation"] = int64_t(state.hlod_test_sort_content_generation);
    gpu_count["relative"] = state.hlod_test_sort_relative;
    result["gpu_sort_count"] = gpu_count;
    Dictionary async_count;
    async_count["valid"] = subsystem_state.sorting_pipeline->_test_get_last_instance_visible_splat_count_valid();
    async_count["sample_pass_frame"] = int64_t(subsystem_state.sorting_pipeline->_test_get_last_instance_visible_splat_count_frame());
    async_count["element_count"] = subsystem_state.sorting_pipeline->get_last_instance_visible_splat_count();
    result["async_sort_count"] = async_count;
    result["stats"] = get_render_stats().duplicate(true);
    result["rendered_content"] = has_rendered_content();
    const RID buffers[4] = { bound.atlas_gaussian_buffer, bound.instance_buffer, bound.instance_grading_buffer, count_buffer };
    // Preserve whole-buffer coverage (size=0), not a matching prefix of an
    // oversized buffer. Every callback must have the complete expected ABI size.
    for (const RID &buffer : buffers) {
        if (get_resource_owner(buffer, nullptr) != rd || !rd->buffer_is_valid(buffer)) {
            result["error"] = "publication_readback_buffer_owner_mismatch"; return result;
        }
    }
    if (test_hlod_observation_serial >= uint64_t(INT64_MAX)) { result["error"] = "publication_request_id_exhausted"; result["fatal"] = true; return result; }
    const uint64_t request_id = ++test_hlod_observation_serial;
    result["observation_request_id"] = int64_t(request_id);
    Ref<HlodPublicationObservation> observation;
    observation.instantiate();
    observation->request_id = request_id;
    observation->device_id = rd->get_device_instance_id();
    observation->expected_bytes[0] = expected.size();
    observation->expected_bytes[1] = uint64_t(instances.size()) * sizeof(InstanceDataGPU);
    observation->expected_bytes[2] = uint64_t(grading.size()) * sizeof(InstanceGradingGPU);
    observation->expected_bytes[3] = sizeof(GaussianSplatting::IndirectDispatchLayout);
    observation->result = result.duplicate(true);
    test_hlod_observation = observation;
    // Do not hold the box mutex across RD calls: staging pressure can deliver
    // an earlier callback while a new transfer is being queued.
    for (int slot = 0; slot < 4; ++slot) {
        const Callable callback = HlodPublicationObservation::make_callback(observation, slot);
        const Error error = rd->buffer_get_data_async(buffers[slot], callback, 0, 0);
        if (error != OK) {
            observation->fail("publication_readback_submission_failed");
            break;
        }
    }
    if (get_frame_state().frame_counter != copy_renderer_frame) {
        observation->fail("renderer_frame_changed_during_publication_copy");
    }
    Dictionary pending;
    pending["pending"] = true;
    pending["observation_request_id"] = int64_t(request_id);
    return pending;
}

Dictionary GaussianSplatRenderer::test_hlod_foreign_device_publication() {
    Dictionary result;
    RenderingServer *server = RenderingServer::get_singleton();
    if (!server || !server->is_on_render_thread() || !is_hlod_prepared_contract_current()) {
        result["error"] = "current_prepared_render_thread_fixture_required"; return result;
    }
    RenderingDevice *original = get_device_state().rd;
    RenderingDevice *other = server ? server->create_local_rendering_device() : nullptr;
    if (!other) { result["error"] = "second_real_device_unavailable"; return result; }
    result["original_device"] = int64_t(original->get_device_instance_id());
    result["foreign_device"] = int64_t(other->get_device_instance_id());
    // A real different current RD must never bind buffers owned by the first.
    // No foreign dispatch is submitted. Restore the device before its teardown;
    // the normal next frame must rebuild/recover on the actual main-view device.
    get_device_state().rd = other;
    result["publication_succeeded"] = publish_hlod_bundle(false);
    result["prepared_retained"] = get_resource_state().hlod_prepared_snapshot.is_valid();
    get_device_state().rd = original;
    memdelete(other);
    return result;
}

Ref<Resource> GaussianSplatRenderer::test_bake_hlod_small_leaf_fixture(const Ref<GaussianData> &p_data) {
    ERR_FAIL_COND_V(p_data.is_null() || p_data->get_count() < 3 || p_data->get_count() > 64, Ref<Resource>());
    GaussianData::SaveSnapshot snapshot;
    ERR_FAIL_COND_V(p_data->capture_save_snapshot(snapshot) != OK, Ref<Resource>());
    gs_hlod::BakeInput input;
    input.gaussians = snapshot.get_gaussians().ptr();
    input.count = snapshot.get_gaussians().size();
    input.sh_first_order_count = snapshot.get_sh_first_order_count();
    input.sh_high_order_count = snapshot.get_sh_high_order_count();
    input.sh_high_order = snapshot.get_sh_high_order().is_empty() ? nullptr : snapshot.get_sh_high_order().ptr();
    gs_hlod::BakeParams params;
    params.leaf_max_splats = 2; // Existing baker's fixture parameter; quality algorithm/thresholds unchanged.
    gs_hlod::BakeResult baked;
    String reason;
    ERR_FAIL_COND_V_MSG(!gs_hlod::bake_world(input, params, baked, &reason), Ref<Resource>(), reason);
    Vector<StaticChunk> chunks;
    ERR_FAIL_COND_V(!GaussianSplatWorld::build_hlod_leaf_chunks(baked.tree, chunks), Ref<Resource>());
    Ref<GaussianData> leaves;
    leaves.instantiate();
    leaves->set_gaussian_payload(baked.leaf_gaussians, baked.leaf_sh_high_order,
            input.sh_first_order_count, input.sh_high_order_count, snapshot.get_2d_mode(), snapshot.get_antialiased());
    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_gaussian_data(leaves);
    world->set_static_chunks(chunks);
    world->set_hlod_tree(std::move(baked.tree));
    return world;
}
#endif // TESTS_ENABLED

// ---------------------------------------------------------------------------------------------------------------------
// Package F1: editable regions on the streamed HLOD route (internal API; see gaussian_splat_renderer.h).
// ---------------------------------------------------------------------------------------------------------------------

Ref<GaussianSplatHlodRuntimeData> GaussianSplatRenderer::get_hlod_served_snapshot() const {
    const auto &state = get_resource_state();
    if (state.hlod_streaming && state.hlod_streamer.is_valid() && state.hlod_streamer->is_active()) {
        return state.hlod_streamer->get_data();
    }
    return Ref<GaussianSplatHlodRuntimeData>();
}

bool GaussianSplatRenderer::stage_hlod_edit(const Ref<GaussianSplatHlodRuntimeData> &p_edited, String &r_reason) {
    auto &state = get_resource_state();
    if (!state.hlod_streaming || state.hlod_streamer.is_null() || !state.hlod_streamer->is_active()) {
        r_reason = "hlod_edit_requires_streamed_route";
        state.hlod_edit_event = r_reason;
        return false;
    }
    switch (state.hlod_streamer->stage_edit(p_edited)) {
        case HlodNodeStreamer::EDIT_STAGED: r_reason = "hlod_edit_staged"; break;
        case HlodNodeStreamer::EDIT_REJECTED_BUSY: r_reason = "hlod_edit_busy"; break;
        case HlodNodeStreamer::EDIT_REJECTED_DATA: r_reason = "hlod_edit_snapshot_mismatch"; break;
        case HlodNodeStreamer::EDIT_REJECTED_NO_SPACE: r_reason = "hlod_edit_no_space"; break;
        case HlodNodeStreamer::EDIT_REJECTED_INFEASIBLE: r_reason = "hlod_edit_replacement_cut_infeasible"; break;
        case HlodNodeStreamer::EDIT_REJECTED_NO_VIEW: r_reason = "hlod_edit_no_registered_view"; break;
        case HlodNodeStreamer::EDIT_REJECTED_LINEAGE: r_reason = "hlod_edit_lineage"; break;
    }
    state.hlod_edit_event = r_reason;
    publish_unsaved_hlod_edits(); // The world may be hidden before the next frame.
    return r_reason == "hlod_edit_staged";
}

bool GaussianSplatRenderer::hlod_edit_committed_here() const {
    const auto &state = get_resource_state();
    return state.hlod_committed_edit.is_valid() && state.hlod_edit_owner_key == state.hlod_owner_key &&
            state.hlod_edit_world_key == state.hlod_world_key;
}

GaussianSplatRenderer::HlodRouteDecision GaussianSplatRenderer::decide_hlod_route(bool p_committed_edit, bool p_served_has_edits, bool p_paged,
        bool p_should_stream, const char *p_streaming_unsupported, String &r_reason) {
    if (p_committed_edit && !p_served_has_edits) {
        r_reason = "hlod_edit_rebase_refused";
        return HlodRouteDecision::REFUSE;
    }
    if (p_served_has_edits && p_streaming_unsupported != nullptr) {
        r_reason = String("hlod_edit_requires_streamed_route:") + p_streaming_unsupported;
        return HlodRouteDecision::REFUSE;
    }
    const bool streaming = (p_paged || p_served_has_edits || p_should_stream) && p_streaming_unsupported == nullptr;
    return streaming ? HlodRouteDecision::BUILD_STREAMED : HlodRouteDecision::BUILD_WHOLE_TREE;
}

GaussianSplatRenderer::HlodEditFrame GaussianSplatRenderer::decide_hlod_edit_frame(bool p_committed_here, bool p_blanks_frame, int p_hlod_result,
        bool p_has_other_instances) {
    // A result <= 0 means the HLOD route did not publish this frame (idle failed, sort buffers invalid, not taken...): the canonical
    // copy would then be the UNEDITED world even where a streamer is alive.
    if (!p_committed_here || (!p_blanks_frame && p_hlod_result > 0)) {
        return HlodEditFrame::PUBLISH;
    }
    return p_has_other_instances ? HlodEditFrame::PUBLISH_WITHOUT_EDITED_WORLD : HlodEditFrame::SKIP_FRAME;
}

String GaussianSplatRenderer::compose_hlod_edit_blank_reason(const String &p_cause) {
    if (p_cause.begins_with("hlod_edit_")) {
        return p_cause;
    }
    return p_cause.is_empty() || p_cause == "active" ? String("hlod_edit_route_unavailable") : String("hlod_edit_route_unavailable:") + p_cause;
}

bool GaussianSplatRenderer::hlod_committed_edit_applies_to(const Ref<GaussianSplatHlodRuntimeData> &p_capture) const {
    const auto &state = get_resource_state();
    if (state.hlod_committed_edit.is_null() || p_capture.is_null() || !hlod_edit_committed_here()) {
        return false;
    }
    // The same world replaced in place (reimport): its content revision moved. A paged <-> resident switch (the world was
    // materialized by a cut toggle) is not a content change and keeps the edit.
    return !(state.hlod_committed_edit->is_paged() == p_capture->is_paged() && state.hlod_committed_edit->source_revision != p_capture->source_revision);
}

uint32_t GaussianSplatRenderer::hlod_dispatch_extent_for(uint32_t p_current, const GaussianSplatHlodRuntimeData &p_data) {
    uint32_t extent = p_current;
    for (int n = 0; n < p_data.nodes.size(); ++n) {
        extent = MAX(extent, p_data.nodes[n].topology.payload_count);
    }
    return extent;
}

Ref<GaussianSplatHlodRuntimeData> GaussianSplatRenderer::adopt_hlod_served_snapshot() {
    auto &state = get_resource_state();
    Ref<GaussianSplatHlodRuntimeData> served = state.hlod_streamer->get_data();
    if (served->has_edits() && state.hlod_committed_edit != served) {
        state.hlod_committed_edit = served;
        state.hlod_edit_owner_key = state.hlod_prepared_owner_key;
        state.hlod_edit_world_key = state.hlod_world_key;
        // An edited leaf may be larger than every captured one (up to 16,384 splats). The rebuild path raises the extent
        // for an edited snapshot; the live commit must do the same before the new cut is published.
        state.hlod_relative.buffers.max_chunk_splats = hlod_dispatch_extent_for(state.hlod_relative.buffers.max_chunk_splats, *served.ptr());
    }
    return served;
}

Ref<GaussianSplatHlodRuntimeData> GaussianSplatRenderer::hlod_stream_commit_boundary() {
    auto &state = get_resource_state();
    HlodNodeStreamer::Buffers frame_buffers;
    frame_buffers.atlas = state.hlod_relative.buffers.atlas_gaussian_buffer;
    frame_buffers.page_table = state.hlod_relative.buffers.hlod_page_table_buffer;
    frame_buffers.page_owner = state.hlod_relative.buffers.hlod_page_owner_buffer;
    frame_buffers.chunk_meta = state.hlod_relative.buffers.chunk_meta_buffer;
    frame_buffers.quantization = state.hlod_relative.buffers.quantization_buffer;
    frame_buffers.invalidate_content_range = hlod_invalidate_content_range;
    frame_buffers.invalidation_context = this;
    // The publication boundary of a staged edit is inside begin_frame(): commit first.
    state.hlod_streamer->begin_frame(get_device_state().rd, &frame_buffers);
    if (!state.hlod_streamer->is_active()) {
        return Ref<GaussianSplatHlodRuntimeData>(); // A failed commit part-way: the caller releases the bundle.
    }
    return adopt_hlod_served_snapshot();
}

gs_hlod_lod_off::Verdict GaussianSplatRenderer::hlod_lod_off_verdict(uint32_t p_count, const std::function<uint32_t(uint32_t)> &p_node_of,
        const std::function<bool(uint32_t)> &p_demanded, const gs_hlod_lod_off::CutFacts &p_facts) const {
    const auto &state = get_resource_state();
    // The streamer's data changes only at its begin_frame() commit, so after hlod_stream_commit_boundary() this is the
    // snapshot it returned (`served` in prepare_hlod_frame), the one the selector cut.
    const Ref<GaussianSplatHlodRuntimeData> &selected_from = state.hlod_streaming && state.hlod_streamer.is_valid()
            ? state.hlod_streamer->get_data() : state.hlod_prepared_snapshot;
    if (selected_from.is_null()) {
        return gs_hlod_lod_off::Verdict::NOT_ADMITTED;
    }
    return gs_hlod_lod_off::classify(*selected_from.ptr(), p_count, p_node_of, p_demanded, p_facts);
}

bool GaussianSplatRenderer::register_hlod_known_view(const HlodViewIdentity &p_identity, const gs_hlod_runtime::CutRequest &p_request) {
    auto &state = get_resource_state();
    if (state.hlod_streamer.is_null()) { return true; }
    return sync_hlod_known_view(*state.hlod_streamer.ptr(),
            [this](uint64_t p_key) { return frame_context_manager.is_hlod_view_live(p_key); }, p_identity, p_request);
}

// #1598: the streamed world's CPU transition charge at one of prepare_hlod_frame's two charge sites.
enum class HlodTransitionChargeSite { MANDATORY_HEADROOM, ASSET_PAYLOAD };

static uint64_t hlod_transition_charge(const GaussianRenderFacadeState::ResourceState &p_state, HlodTransitionChargeSite p_site,
        uint32_t p_incoming_views = 0) {
    if (!p_state.hlod_streaming || p_state.hlod_streamer.is_null()) { return 0; }
#ifdef TESTS_ENABLED
    // Wiring MUTATION control (Codex P1 on #1600), a runtime switch: the named site charges transition_workspace_bytes(),
    // the slots that already exist, as before #1598. Values: headroom, payload, both. The publisher gate in
    // test_hlod_editable_regions.cpp ("#1598 ... publisher") must then turn red.
    if (OS::get_singleton()) {
        const String mutation = OS::get_singleton()->get_environment("GODOTGS_TEST_HLOD_PUBLISHER_TRANSITION_CHARGE");
        const char *site = p_site == HlodTransitionChargeSite::MANDATORY_HEADROOM ? "headroom" : "payload";
        if (mutation == "both" || mutation == site) { return p_state.hlod_streamer->transition_workspace_bytes(); }
    }
#endif
    return p_state.hlod_streamer->admission_workspace_bytes(p_incoming_views);
}

uint64_t GaussianSplatRenderer::hlod_mandatory_cpu_reservation_bytes(uint64_t p_histories, uint32_t p_incoming_views) const {
    const uint64_t transitions = hlod_transition_charge(get_resource_state(), HlodTransitionChargeSite::MANDATORY_HEADROOM, p_incoming_views);
    return transitions > UINT64_MAX - p_histories ? UINT64_MAX : p_histories + transitions;
}

uint32_t GaussianSplatRenderer::hlod_incoming_owner_views(RenderSceneBuffersRD *p_buffers) const {
    const auto &state = get_resource_state();
    if (!state.hlod_streaming || state.hlod_streamer.is_null() || !p_buffers) { return 0; }
    HlodViewIdentity identity;
    if (!RenderFrameContextManager::acquire_hlod_identity(p_buffers, identity)) { return 0; }
    return hlod_incoming_owner_views(RenderFrameContextManager::hlod_view_key(identity));
}

uint32_t GaussianSplatRenderer::hlod_incoming_owner_views(uint64_t p_view_key) const {
    const auto &state = get_resource_state();
    if (!state.hlod_streaming || state.hlod_streamer.is_null()) { return 0; }
#ifdef TESTS_ENABLED
    // #1601 FORCING control, a runtime switch: the mandatory headroom ignores a view that registers later in the frame (as
    // before the fix). The ordered publisher gate (test_hlod_editable_regions.cpp, "#1601") must then turn red.
    if (OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_HLOD_HEADROOM_IGNORES_INCOMING_VIEWS") == "1") { return 0; }
#endif
    for (uint32_t i = 0; i < state.hlod_streamer->registered_view_count(); ++i) {
        if (state.hlod_streamer->registered_view_key(i) == p_view_key) { return 0; }
    }
    return 1;
}

void GaussianSplatRenderer::form_hlod_world_snapshot_asset(const Ref<GaussianSplatHlodRuntimeData> &p_served,
        gs_hlod_runtime::SnapshotAsset &r_asset) const {
    const auto &state = get_resource_state();
    r_asset.asset_key = state.hlod_prepared_owner_key;
    r_asset.data = p_served;
    r_asset.bake_rule_revision = 0;
    // Whole-tree bundle: everything it holds is resident. Streamed bundle: only nodes the streamer has validated and
    // completely uploaded (resident-ready) are visible to the selector, so a cut can only name drawable nodes.
    if (state.hlod_streaming) {
        r_asset.resident = state.hlod_streamer->resident_mask();
    } else {
        r_asset.resident.clear();
    }
    // Shared CPU transition metadata is charged once through the existing asset ledger, not job B or RD bytes.
    // #1598: the owner slot a newly registered view's first update() makes is charged here, before the ViewSet admits
    // the view, so a tree near its budget refuses that view now instead of refusing an admitted view a frame later.
    r_asset.payload_bytes = hlod_transition_charge(state, HlodTransitionChargeSite::ASSET_PAYLOAD);
}

bool GaussianSplatRenderer::register_hlod_light_view(uint64_t p_view_key, const gs_hlod_runtime::CutRequest &p_request) {
    auto &state = get_resource_state();
    return state.hlod_streamer.is_null() || state.hlod_streamer->register_view(p_view_key, p_request);
}

bool GaussianSplatRenderer::sync_hlod_known_view(HlodNodeStreamer &r_streamer, const std::function<bool(uint64_t)> &p_view_live,
        const HlodViewIdentity &p_identity, const gs_hlod_runtime::CutRequest &p_request) {
    const uint64_t key = RenderFrameContextManager::hlod_view_key(p_identity);
    for (uint32_t i = r_streamer.registered_view_count(); i-- > 0;) {
        const uint64_t other = r_streamer.registered_view_key(i);
        if (other != key && !p_view_live(other)) { r_streamer.unregister_view(other); }
    }
    return r_streamer.register_view(key, p_request);
}

bool GaussianSplatRenderer::hlod_edit_served() const {
    const auto &state = get_resource_state();
    if (state.hlod_committed_edit.is_null() || !state.hlod_streaming || state.hlod_streamer.is_null() || !state.hlod_streamer->is_active()) {
        return false;
    }
    const Ref<GaussianSplatHlodRuntimeData> &data = state.hlod_streamer->get_data();
    return data.is_valid() && data->edit_revision == state.hlod_committed_edit->edit_revision &&
            data->source_world == state.hlod_committed_edit->source_world;
}

void GaussianSplatRenderer::release_hlod_committed_edit() {
    auto &state = get_resource_state();
    state.hlod_committed_edit.unref();
    state.hlod_edited_base_source = 0;
    state.hlod_edit_owner_key = 0;
    state.hlod_edit_world_key = 0;
}

void GaussianSplatRenderer::reconcile_hlod_committed_edit() {
    auto &state = get_resource_state();
    if (state.hlod_committed_edit.is_valid() &&
            (state.hlod_edit_owner_key != state.hlod_owner_key || state.hlod_edit_world_key != state.hlod_world_key)) {
        release_hlod_committed_edit(); // A different node or a different world: the edit does not apply.
    }
}

bool GaussianSplatRenderer::hlod_edit_blanks_frame(String &r_reason) const {
    // True when this world has committed edits that the current route does not serve: every route that is not the streamed
    // HLOD route serving the committed snapshot would redisplay the OLD content (or an unedited rebuild would).
    if (!hlod_edit_committed_here() || hlod_edit_served()) {
        return false;
    }
    const auto &state = get_resource_state();
    // The cause is the route's own reason; an hlod_edit_* reason (this one, from the last frame) is not a cause, so it is
    // never wrapped again.
    r_reason = compose_hlod_edit_blank_reason(state.hlod_reason);
    return true;
}

#ifdef TESTS_ENABLED
// Builds the box-deletion edit of one probe phase on the served snapshot and stages it. Leaves already edited are skipped,
// so a second box edits other leaves. Returns the result string (a stats key value).
static String hlod_edit_probe_stage(GaussianSplatRenderer *p_renderer, const String &p_box, bool p_fail_commit) {
    // GS_HLOD_EDIT_MODE=recolor paints every splat of the touched leaves red instead of deleting the splats inside the box:
    // an edit whose effect is large and unmistakable at any distance (frame classification in the probe).
    const bool recolor = OS::get_singleton()->get_environment("GS_HLOD_EDIT_MODE") == "recolor";
    auto &state = p_renderer->get_resource_state();
    const Vector<String> parts = p_box.split(",");
    if (parts.size() != 6) {
        return "bad_box";
    }
    Vector3 lo(parts[0].to_float(), parts[1].to_float(), parts[2].to_float());
    Vector3 hi(parts[3].to_float(), parts[4].to_float(), parts[5].to_float());
    const Ref<GaussianSplatHlodRuntimeData> served = state.hlod_streamer->get_data();
    LocalVector<gs_hlod_runtime::LeafEdit> edits;
    uint64_t deleted = 0;
    for (uint32_t n = 0; n < uint32_t(served->nodes.size()) && edits.size() < gs_hlod_runtime::kMaxEditedLeaves; ++n) {
        const auto &node = served->nodes[n];
        if (node.topology.child_count != 0 || served->find_edited(n) != nullptr) { continue; }
        // Sphere / box overlap on the leaf's bounds.
        const Vector3 c = node.bounds_center;
        const Vector3 nearest = c.clamp(lo, hi);
        if (c.distance_to(nearest) > node.topology.radius) { continue; }
        gs_hlod_runtime::LeafEdit edit;
        edit.node = n;
        Vector<Gaussian> all;
        Vector<Vector3> all_sh;
        if (served->is_paged()) {
            String why;
            if (served->paged_source->read_node_payload(n, all, all_sh, why) != OK) { continue; }
        } else {
            for (uint32_t i = 0; i < node.topology.payload_count; ++i) {
                all.push_back(served->gaussian(node.topology.payload_first + i));
                const Vector3 *sh = served->sh(node.topology.payload_first + i);
                for (uint32_t k = 0; sh && k < served->high_order_count; ++k) { all_sh.push_back(sh[k]); }
            }
        }
        uint64_t inside = 0;
        for (int64_t i = 0; recolor && i < all.size(); ++i) {
            const Vector3 q = all[i].position;
            inside += (q.x >= lo.x && q.x <= hi.x && q.y >= lo.y && q.y <= hi.y && q.z >= lo.z && q.z <= hi.z) ? 1u : 0u;
        }
        if (recolor && inside == 0) { continue; } // Only leaves that actually hold splats of the box are repainted.
        for (int64_t i = 0; recolor && i < all.size(); ++i) {
            Gaussian g = all[i];
            g.sh_dc = Color(1.0f, 0.0f, 0.0f, 1.0f);
            edit.gaussians.push_back(g);
            for (uint32_t k = 0; k < served->high_order_count; ++k) { edit.sh.push_back(Vector3()); }
        }
        for (int64_t i = 0; !recolor && i < all.size(); ++i) {
            const Vector3 p = all[i].position;
            if (p.x >= lo.x && p.x <= hi.x && p.y >= lo.y && p.y <= hi.y && p.z >= lo.z && p.z <= hi.z) { continue; }
            edit.gaussians.push_back(all[i]);
            for (uint32_t k = 0; k < served->high_order_count; ++k) { edit.sh.push_back(all_sh[i * served->high_order_count + k]); }
        }
        if (edit.gaussians.is_empty() && !all.is_empty()) {
            // A leaf may not become empty (ADR 14.5.1): keep its first splat.
            edit.gaussians.push_back(all[0]);
            for (uint32_t k = 0; k < served->high_order_count; ++k) { edit.sh.push_back(all_sh[k]); }
        }
        if (!recolor && edit.gaussians.size() == all.size()) { continue; } // Nothing deleted here.
        deleted += uint64_t(all.size() - edit.gaussians.size());
        edits.push_back(edit);
    }
    if (edits.is_empty()) {
        return "no_leaf_touched";
    }
    Ref<GaussianSplatHlodRuntimeData> edited;
    String reason;
    const gs_hlod_runtime::EditStatus status = gs_hlod_runtime::make_edited_snapshot(served, served->edit_revision, edits.ptr(), edits.size(), edited, reason);
    if (status != gs_hlod_runtime::EditStatus::OK) {
        return "factory:" + reason;
    }
    state.hlod_streamer->test_fail_commit_metadata = p_fail_commit; // Forces COMMIT_UNUSABLE for this edit only.
    p_renderer->stage_hlod_edit(edited, reason);
    return vformat("%s leaves=%d deleted=%d", reason, int64_t(edits.size()), int64_t(deleted));
}

void GaussianSplatRenderer::hlod_edit_probe_step() {
    auto &state = get_resource_state();
    if (!state.hlod_streaming || state.hlod_streamer.is_null() || !state.hlod_streamer->is_active() ||
            state.hlod_streamer->is_edit_staged()) {
        return;
    }
    // Phase 0: GS_HLOD_EDIT_BOX once the view has been ready for a while. Phase 1: GS_HLOD_EDIT_BOX2 (optionally with a
    // forced COMMIT_UNUSABLE, GS_HLOD_EDIT_FAIL2=1) once the first edit is committed and the view has run 200 ready frames.
    if (state.hlod_edit_probe_phase == 0 && state.hlod_stream_ready_frames >= 30) {
        const String box = OS::get_singleton()->get_environment("GS_HLOD_EDIT_BOX");
        state.hlod_edit_probe_phase = 1;
        if (!box.is_empty()) {
            state.hlod_edit_probe_result = hlod_edit_probe_stage(this, box, false);
        }
    } else if (state.hlod_edit_probe_phase == 1 && state.hlod_stream_ready_frames >= 200 &&
            state.hlod_streamer->get_data()->edit_revision >= 1) {
        const String box2 = OS::get_singleton()->get_environment("GS_HLOD_EDIT_BOX2");
        state.hlod_edit_probe_phase = 2;
        if (!box2.is_empty()) {
            state.hlod_edit_probe_result = "phase2:" + hlod_edit_probe_stage(this, box2, OS::get_singleton()->get_environment("GS_HLOD_EDIT_FAIL2") == "1");
        }
    }
}
#endif
