// Light-view world cut (one-route PR-5b, #1599): GaussianSplatRenderer::prepare_hlod_light_views(), the frame-boundary
// commit of every directional cascade's own HLOD world cut, and its lookup by the shadow pass. The contract, the selection
// volume, the coverage check and the cap rule are in hlod_light_view_cut.h.

#include "gaussian_splat_renderer.h"

#include "gs_deformation_frame.h"
#include "gs_shadow_caster.h"
#include "gs_wind_bounds.h"
#include "hlod_bundle_rows.h"
#include "hlod_drawn_node.h"
#include "hlod_light_view_cut.h"
#include "hlod_world_instances.h"
#include "hlod_world_placement.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gs_project_settings.h"

#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "servers/rendering/renderer_compositor.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering_server.h"

#include <cmath>
#include <limits>

static_assert(gs_hlod_runtime::NodeResidency::MAX_OWNERS >= RenderFrameContextManager::HLOD_MAX_ALL_VIEWS,
		"every render and light view must be able to own its residency (ADR A7a)");

// resident_instance_contract_publisher.cpp: the streamer's content-invalidation hook (SH colour cache, #1502).
void gs_hlod_light_view_invalidate_content_range(void *p_context, uint32_t p_first_record, uint32_t p_record_count);

namespace {

gs_hlod_route_clock::ServerFrame light_view_server_frame() {
	return gs_hlod_route_clock::ServerFrame(RenderingServer::get_singleton() && RSG::rasterizer ? RSG::rasterizer->get_frame_number() : 0);
}

// The world node's caster support, exactly as publish_shadow_casters() forms it for the main view's world records.
gs_shadow_refresh::Geometry world_node_geometry(const GaussianSplatHlodRuntimeData &p_data, uint32_t p_node) {
	const auto &node = p_data.nodes[p_node];
	gs_shadow_refresh::Geometry g;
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
	g.support_kind = gs_shadow_face_cull::SUPPORT_WORLD_NODE_AABB;
	g.chunk_key = p_node;
	g.splats = node.topology.payload_count;
	return g;
}

#ifdef TESTS_ENABLED
// TEST-ONLY switches of the light-view gates (tests/runtime/test_hlod_resident_main_view.gd, PR-5b).
String light_view_test_env(const char *p_name) {
	return OS::get_singleton() ? OS::get_singleton()->get_environment(p_name) : String();
}
#endif

} // namespace

real_t GaussianSplatRenderer::hlod_world_row_displacement_margin(bool &r_steady_push_active) const {
	r_steady_push_active = false;
	const auto &state = get_resource_state();
	const auto &rows = state.hlod_instance_row_data.instances;
	if (rows.is_empty()) { return 0; }
	// As prepare_hlod_light_view_casters() bounds each row: wind and position effectors of this frame.
	const auto wind = gs::settings::get_wind_settings(ProjectSettings::get_singleton());
	GaussianSplatting::TileRenderParams params;
	gs_wind::fill_frame_params(this, 0.0, params);
	GsSplatShadowCaster::DeformationUniform effects;
	GaussianSplatting::pack_deformation_effectors(params, effects.effector_meta, effects.effector_spheres,
			effects.effector_configs, effects.effector_opacity_configs);
	double effector_push = 0.0;
	uint32_t steady_push_mask = 0;
	for (uint32_t slot = 0; slot < uint32_t(effects.effector_meta[0]); ++slot) {
		if (effects.effector_configs[slot][0] > 0.5f && effects.effector_opacity_configs[slot][0] > 0.5f) {
			effector_push += std::abs(double(effects.effector_configs[slot][1]));
			if (effects.effector_configs[slot][0] == GS_SPHERE_EFFECTOR_STEADY_PUSH && effects.effector_configs[slot][1] != 0.0f) {
				steady_push_mask |= 1u << slot;
			}
		}
	}
	r_steady_push_active = steady_push_mask != 0 && gs_wind::row_has_effectors(rows[0], steady_push_mask);
	const double margin = gs_wind::frame_displacement_bound(wind, &rows[0], 1, effector_push, effects.effector_meta[3] <= 0.5f);
	if (!std::isfinite(margin)) { return -1; }
	real_t rounded = real_t(margin);
	if (double(rounded) < margin) { rounded = std::nextafter(rounded, std::numeric_limits<real_t>::infinity()); }
	return rounded;
}

uint64_t GaussianSplatRenderer::hlod_light_view_physical_budget() const {
	const auto &state = get_resource_state();
	// PR-11a-3c4: a FRAME_OVER_BUDGET hold draws its light views too; the retiring bytes are not held against them.
	// Lane G (audit A2-3): the hold of the last publication attempt, as the main view reads it (prepare_hlod_frame).
	// While a replacement waits, a frame is not charged for both pools: the accepted one goes with the commit.
	const uint64_t freed = state.hlod_frame_over_budget_held ? state.hlod_route_ledger.retiring_bytes()
			: state.hlod_pending_candidate.holds_accepted() ? state.hlod_relative.bytes : 0u;
	return gs_hlod_budget::sat_add(state.device_vram_ledger.headroom(), freed);
}

void GaussianSplatRenderer::prepare_hlod_light_views(const gs_light_view_cut::FrameCascades &p_frame) {
	using gs_light_view_cut::WorldRefusal;
	using Cut = GaussianRenderFacadeState::ResourceState::HlodLightViewCut;
	auto &state = get_resource_state();
	auto &stats = state.hlod_light_view_stats;
	const gs_hlod_route_clock::ServerFrame server_frame = light_view_server_frame();
	finish_hlod_resize(server_frame);
	// This scene render's cuts replace the previous render's (another viewport keeps its own cuts until its next render).
	for (uint32_t i = state.hlod_light_view_cuts.size(); i-- > 0;) {
		if (state.hlod_light_view_cuts[i].viewport == p_frame.viewport_id || state.hlod_light_view_cuts[i].server_frame != server_frame) {
			state.hlod_light_view_cuts.remove_at_unordered(i);
		}
	}
	if (stats.server_frame != server_frame) {
		stats.clear_frame();
		stats.server_frame = server_frame;
	}
	LocalVector<uint64_t> keep;
	for (const gs_light_view_cut::Cascade &cascade : p_frame.cascades) {
		keep.push_back(gs_light_view_cut::light_view_key(p_frame.viewport_id, cascade.light_id, cascade.cascade));
	}
	{
		LocalVector<uint64_t> retired;
		stats.total_retired += frame_context_manager.retire_light_views(p_frame.viewport_id, keep, server_frame, &retired);
		if (state.hlod_streamer.is_valid()) {
			for (uint64_t key : retired) { state.hlod_streamer->unregister_view(key); }
		}
	}
	if (p_frame.cascades.is_empty()) { return; }
	++stats.total_commits;

	// The world part of the prepared bundle and the caster anchor: the record of the last main view, whose rows and bundle
	// the shadow passes of this frame plan against (gaussian_splat_renderer.cpp _render_hlod_shadow_casters).
	const gs_shadow_caster::FrameRecord &record = state.hlod_shadow_caster_record;
	const Ref<GaussianSplatHlodRuntimeData> served = state.hlod_streaming && state.hlod_streamer.is_valid()
			? state.hlod_streamer->get_data() : state.hlod_prepared_snapshot;
	// #1719: a world hidden in the tree (latched by the last main view, as the caster record is) has nothing to cast either.
	const bool world_present = !state.hlod_objects_only && state.hlod_prepared_snapshot.is_valid() && served.is_valid() &&
			!state.hlod_world_hidden;
	if (!world_present) { return; } // An objects-only bundle has no world to cut; its objects need no admission.
	WorldRefusal common = WorldRefusal::NONE;
	const char *common_reason = "";
	// The rows this RS frame's passes draw with, synced (and latched) now, exactly as the first pass would sync them: the
	// cut's offsets and supports must be formed for the world row of THIS frame, never the previous one (a moving world).
	const gs_shadow_caster::Refusal rows_refusal = record.valid ? refresh_hlod_shadow_rows() : gs_shadow_caster::Refusal::NO_ACTIVE_HLOD_VIEW;
	if (rows_refusal != gs_shadow_caster::Refusal::NONE) {
		common = WorldRefusal::NO_ANCHOR;
		common_reason = gs_shadow_caster::refusal_reason(rows_refusal);
	} else if (!state.has_hlod_prepared_bundle() || !state.hlod_relative.buffers.hlod_relative || !record.valid ||
			record.bundle_builds != state.hlod_bundle_builds || state.hlod_instance_row_data.instances.is_empty()) {
		common = WorldRefusal::NO_ANCHOR;
		common_reason = "no_active_main_view_record";
	} else if (!state.hlod_shadow_record_world_drawn) {
		common = WorldRefusal::NO_ANCHOR;
		common_reason = "main_view_world_not_active"; // An idle or refused world casts its objects alone, as it draws them.
	} else if (state.hlod_streaming && (state.hlod_streamer.is_null() || !state.hlod_streamer->is_active())) {
		common = WorldRefusal::FAILED;
		common_reason = "hlod_streamer_inactive";
	}
	gs_world_frame::PreciseCoord origin;
	uint64_t origin_revision = 0;
	if (const GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton()) {
		director->get_world_origin(origin, origin_revision);
	}
	if (common == WorldRefusal::NONE && origin != gs_world_frame::PreciseCoord()) {
		common = WorldRefusal::FAILED;
		common_reason = "hlod_world_origin_shifted"; // As the main view (prepare_hlod_frame).
	}
	const InstanceDataGPU world_row = state.hlod_instance_row_data.instances.is_empty() ? InstanceDataGPU{} : state.hlod_instance_row_data.instances[0];
	Transform3D world_frame_transform;
	gs_world_frame::PrecisePlacement placement;
	if (common == WorldRefusal::NONE && (!gs_hlod_world_placement::row_transform(world_row, world_frame_transform) ||
			!gs_hlod_world_placement::placeable(world_frame_transform) ||
			!gs_hlod_world_placement::row_placement(world_row, origin, placement))) {
		common = WorldRefusal::FAILED;
		common_reason = "unsupported_instance_transform_domain";
	}
	bool steady_push_active = false;
	const real_t margin = common == WorldRefusal::NONE ? hlod_world_row_displacement_margin(steady_push_active) : real_t(0);
	if (common == WorldRefusal::NONE && !(margin >= 0)) {
		common = WorldRefusal::FAILED;
		common_reason = "hlod_wind_bound_invalid";
	}
	ProjectSettings *ps = ProjectSettings::get_singleton();
	// tau_shadow: the route's tau, read in texels of the cascade (ADR 10.2).
	const double tau = double(state.hlod_tau_px > 0 ? state.hlod_tau_px : gs::settings::get_hlod_tau_px(ps)) * get_lod_bias();
	if (common == WorldRefusal::NONE && (!std::isfinite(tau) || tau <= 0.0)) {
		common = WorldRefusal::FAILED;
		common_reason = "invalid_tau";
	}
	// The per-light caps (splats, records, work), shared by the light's cascades nearest first. Splats: one main view's cap
	// C_view, as the object caps (hlod_light_view_caps()). Records: the world's nodes. Work: the caster's instance slots
	// (records x the bundle's slot stride) stay inside gs_shadow_caster::kMaxInstanceSlots.
	uint64_t light_splats = get_hlod_view_splat_cap();
#ifdef TESTS_ENABLED
	{
		const String cap = light_view_test_env("GODOTGS_TEST_LIGHT_VIEW_SPLAT_CAP");
		if (!cap.is_empty() && cap.is_valid_int() && cap.to_int() > 0) { light_splats = uint64_t(cap.to_int()); }
	}
#endif
	const uint32_t world_nodes = uint32_t(served->nodes.size());
	const uint32_t stride = MAX<uint32_t>(record.max_chunk_splats, 1u);
	const uint32_t work_records = uint32_t(MIN<uint64_t>(gs_shadow_caster::kMaxInstanceSlots / stride, UINT32_MAX));
	gs_hlod_runtime::Caps light_caps;
	light_caps.splat_budget = light_splats;
	light_caps.node_budget = MAX<uint32_t>(1u, MIN(world_nodes, work_records));
	light_caps.record_budget = 1.0e15; // The caster writes depth only: no overlap records.

	gs_hlod_runtime::SelectionSnapshot &snapshot = frame_context_manager.get_hlod_snapshot();
	struct SnapshotRelease { RenderFrameContextManager &manager; ~SnapshotRelease() { manager.release_hlod_snapshot_data(); } } release{ frame_context_manager };
	if (common == WorldRefusal::NONE) {
		snapshot = gs_hlod_runtime::SelectionSnapshot();
		snapshot.hierarchy_revision = state.hlod_prepared_snapshot->source_revision;
		snapshot.origin = origin;
		snapshot.origin_revision = origin_revision;
		snapshot.budget.physical_bytes = hlod_light_view_physical_budget();
		snapshot.assets.resize(1);
		snapshot.instances.resize(1);
	}
	// Cascades of one light share its caps nearest first (hlod_light_view_cut.h); the cull hands them in cascade order.
	uint64_t used_splats[gs_light_view_cut::kMaxCascades] = {};
	for (const gs_light_view_cut::Cascade &cascade : p_frame.cascades) {
		Cut cut;
		GaussianRenderFacadeState::ResourceState::HlodLightViewStats::CascadePlan plan;
		cut.viewport = p_frame.viewport_id;
		cut.light = cascade.light_id;
		cut.cascade = cascade.cascade;
		cut.key = gs_light_view_cut::light_view_key(p_frame.viewport_id, cascade.light_id, cascade.cascade);
		cut.server_frame = server_frame;
		cut.bundle_builds = state.hlod_bundle_builds;
		cut.anchor = record.camera;
		cut.world_row = world_row;
		cut.origin_revision = origin_revision;
		cut.texel_world_size = cascade.texel_world_size;
		cut.refusal = common;
		cut.reason = common_reason;
		Projection projection = cascade.projection;
		Transform3D transform = cascade.transform;
#ifdef TESTS_ENABLED
		// Gate 2 negative control: the selection takes the previous scene render's cascade (frame N-1, no margin), as a
		// frame-lagged design would. A moving camera then moves the pass's box out of the selected one: coverage misses.
		if (light_view_test_env("GODOTGS_TEST_LIGHT_VIEW_PREVIOUS_FRUSTA") == "1") {
			for (const auto &previous : state.hlod_light_view_previous) {
				if (previous.key == cut.key) {
					projection = previous.projection;
					transform = previous.transform;
				}
			}
		}
		// Coverage-check control: a deliberately shifted pre-computation (metres along the light's x axis).
		const String shift = light_view_test_env("GODOTGS_TEST_LIGHT_VIEW_SHIFT_PRESELECTION");
		if (!shift.is_empty() && shift.is_valid_float()) {
			transform.origin += transform.basis.get_column(0).normalized() * real_t(shift.to_float());
		}
#endif
		if (cut.refusal == WorldRefusal::NONE && !gs_light_view_cut::selection_volume(projection, transform, cascade.texel_world_size, cut.volume)) {
			cut.refusal = WorldRefusal::FAILED;
			cut.reason = "invalid_cascade_projection";
		}
		const uint32_t index = cascade.cascade < gs_light_view_cut::kMaxCascades ? cascade.cascade : gs_light_view_cut::kMaxCascades - 1;
		if (index == 0) {
			for (uint64_t &used : used_splats) { used = 0; }
		}
		cut.splat_cap = gs_light_view_cut::cascade_splat_cap(light_splats, used_splats, index);
		gs_hlod_runtime::ViewSpec spec;
		if (cut.refusal == WorldRefusal::NONE) {
			spec.camera = cut.anchor;
			spec.frustum_enabled = true;
			for (int i = 0; i < 6; ++i) { spec.frustum[i] = cut.volume.planes[i]; }
			spec.focal_pixels = gs_light_view_cut::cascade_focal(cascade.texel_world_size);
			gs_light_view_cut::apply_cascade_policy(spec, tau);
			spec.tile_area = 256.0;
			spec.caps = light_caps; // The reservation: the light's whole caps.
			if (state.hlod_streaming) {
				spec.page_splats = HlodNodeStreamer::Config::DEFAULT_PAGE_SPLATS;
				spec.page_budget = state.hlod_stream_atlas_records / spec.page_splats;
				spec.page_generation = state.hlod_bundle_builds;
				spec.page_frame = server_frame;
				spec.cascade_depth = index + 1u;
			}
			const double camera_delta[3] = { double(spec.camera.x), double(spec.camera.y), double(spec.camera.z) };
			spec.camera_precise_valid = snapshot.origin.translated(camera_delta, spec.camera_precise);
			if (state.hlod_streaming && state.hlod_streamer.is_valid()) {
				// Package F1: an edit's replacement cut must fit this light view too (registered before admission, so its
				// owner slot is charged at the admission below, #1598).
				gs_hlod_runtime::CutRequest known;
				known.frustum_enabled = true;
				bool registered = gs_hlod_runtime::view_in_instance_frame(world_frame_transform, spec.camera, spec.frustum, true,
						known.camera, known.frustum);
				if (registered) {
					known.focal_pixels = spec.focal_pixels * double(world_frame_transform.basis.get_column(0).length());
					known.orthographic = spec.orthographic;
					known.tau_pixels = spec.tau_pixels;
					known.resolvable_pixels = spec.resolvable_pixels;
					known.record_budget = light_caps.record_budget;
					known.tile_area = spec.tile_area;
					known.splat_budget = light_caps.splat_budget;
					known.node_budget = light_caps.node_budget;
					known.page_splats = spec.page_splats;
					known.page_budget = spec.page_budget;
					registered = register_hlod_light_view(cut.key, known);
				}
				if (!registered) {
					// PR-5b review (Codex P1): an unregistered view would be admitted without edit feasibility and without
					// its owner slot. Refused before its admission, visibly.
					cut.refusal = WorldRefusal::NOT_ADMITTED;
					cut.reason = "hlod_light_view_registration_refused";
				}
			}
		}
		if (cut.refusal == WorldRefusal::NONE) {
			form_hlod_world_snapshot_asset(served, snapshot.assets.write[0]);
			gs_hlod_runtime::SnapshotInstance &instance = snapshot.instances.write[0];
			instance.instance_key = 1;
			instance.asset_index = 0;
			instance.placement = placement;
			instance.caps = light_caps;
			instance.caps.splat_budget = cut.splat_cap; // Far cascades coarsen first.
			instance.displacement_margin = double(margin);
			instance.steady_push_active = steady_push_active;
			RenderFrameContextManager::HlodLightViewIdentity identity;
			identity.viewport = p_frame.viewport_id;
			identity.light = cascade.light_id;
			identity.cascade = cascade.cascade;
			const HlodViewOutcome outcome = frame_context_manager.select_hlod_light_view(identity, served->get_instance_id(),
					server_frame, snapshot, spec);
			cut.selected_splats = outcome.view.selected_splats;
			cut.budget_bound = outcome.view.budget_bound;
			cut.visited_nodes = outcome.view.visited_nodes;
			cut.desired = outcome.view.desired_count;
			plan.target_pages = outcome.view.shared_target_pages;
			plan.reserve_pages = outcome.view.shared_reserve_pages;
			if (plan.target_pages >= 0) { plan.desired = cut.desired; }
			cut.draw_generation = outcome.view.draw_generation;
			if (state.hlod_streaming && state.hlod_streamer.is_valid() && outcome.admit == gs_hlod_runtime::ViewSet::ADMITTED) {
				// The light view is its own owner of the world's residency (ADR A7a), never request_legacy.
				uint32_t desired_count = 0;
				const gs_hlod_runtime::DesiredRecord *desired = frame_context_manager.get_hlod_view_set().desired(cut.key, desired_count);
				HlodNodeStreamer::Buffers stream_buffers;
				stream_buffers.atlas = state.hlod_relative.buffers.atlas_gaussian_buffer;
				stream_buffers.page_table = state.hlod_relative.buffers.hlod_page_table_buffer;
				stream_buffers.page_owner = state.hlod_relative.buffers.hlod_page_owner_buffer;
				stream_buffers.chunk_meta = state.hlod_relative.buffers.chunk_meta_buffer;
				stream_buffers.quantization = state.hlod_relative.buffers.quantization_buffer;
				stream_buffers.invalidate_content_range = gs_hlod_light_view_invalidate_content_range;
				stream_buffers.invalidation_context = this;
				state.hlod_streamer->update(get_device_state().rd, stream_buffers, desired, desired_count,
						outcome.active() ? outcome.records : nullptr, outcome.active() ? outcome.record_count : 0u, cut.key);
			}
			if (!outcome.active()) {
				cut.refusal = outcome.admit == gs_hlod_runtime::ViewSet::REFUSED_VIEW_LIMIT ? WorldRefusal::VIEW_LIMIT
						: outcome.view.readiness == gs_hlod_runtime::ViewSet::LOADING                      ? WorldRefusal::LOADING
						: outcome.view.readiness == gs_hlod_runtime::ViewSet::FAILED &&
										outcome.admit == gs_hlod_runtime::ViewSet::ADMITTED ? WorldRefusal::FAILED
																							: WorldRefusal::NOT_ADMITTED;
				cut.reason = outcome.fallback.reason ? outcome.fallback.reason : "";
			} else {
				cut.draws.reserve(outcome.record_count);
				for (uint32_t i = 0; i < outcome.record_count; ++i) {
					const uint32_t node = outcome.records[i].node;
					if (node >= world_nodes || (state.hlod_streaming &&
							state.hlod_streamer->get_residency().state(node) != gs_hlod_runtime::NodeResidency::RESIDENT)) {
						// The selector sees resident nodes only: a miss is a contract violation, refused, never drawn.
						++stats.total_nonresident_drawn;
						cut.refusal = WorldRefusal::FAILED;
						cut.reason = "hlod_light_view_drawn_node_not_resident";
						break;
					}
					const gs_shadow_refresh::Geometry geometry = world_node_geometry(*served.ptr(), node);
					AABB box;
					const bool known = gs_shadow_face_cull::record_support(geometry, gs_hlod_bundle::WORLD_ROW, world_row, margin, box);
					cut.draws.push_back(gs_hlod_gpu::make_drawn_node(gs_hlod_bundle::WORLD_ROW, node, outcome.records[i].camera_offset,
							served->nodes[node].topology.height, 1.0f));
					cut.boxes.push_back(box);
					cut.known.push_back(known ? 1u : 0u);
					cut.splats.push_back(geometry.splats);
					cut.record_splats += geometry.splats;
					// FNV-1a over the resident world nodes of this committed
					// caster cut, in ViewSet's stable NodeKey order.
					for (uint32_t shift = 0; shift < 32; shift += 8) {
						plan.digest ^= (node >> shift) & 0xffu;
						plan.digest *= UINT64_C(1099511628211);
					}
				}
				if (cut.refusal != WorldRefusal::NONE) {
					cut.draws.clear();
					cut.boxes.clear();
					cut.known.clear();
					cut.splats.clear();
					cut.record_splats = 0;
				}
			}
		}
		used_splats[index] = cut.refusal == WorldRefusal::NONE ? cut.selected_splats : 0u;
		++stats.views;
		if (cut.refusal == WorldRefusal::NONE) {
			++stats.ready;
			stats.records += cut.draws.size();
			stats.record_splats += cut.record_splats;
		} else if (cut.refusal == WorldRefusal::LOADING) {
			++stats.loading;
		} else {
			++stats.refused;
			++stats.total_refused;
			stats.last_refusal = String(gs_light_view_cut::world_refusal_name(cut.refusal)) + ":" + cut.reason;
		}
		if (cut.budget_bound) {
			++stats.budget_bound;
			++stats.total_budget_bound;
		}
		stats.cascade_selected_splats.push_back(cut.refusal == WorldRefusal::NONE ? cut.selected_splats : 0u);
		stats.cascade_records.push_back(cut.draws.size());
		plan.ready = cut.refusal == WorldRefusal::NONE;
		stats.cascade_plans.push_back(plan);
		state.hlod_light_view_cuts.push_back(cut);
	}
#ifdef TESTS_ENABLED
	// Kept for the N-1 control above: this render's cascades, by key.
	state.hlod_light_view_previous.clear();
	for (const gs_light_view_cut::Cascade &cascade : p_frame.cascades) {
		GaussianRenderFacadeState::ResourceState::HlodLightViewPrevious previous;
		previous.key = gs_light_view_cut::light_view_key(p_frame.viewport_id, cascade.light_id, cascade.cascade);
		previous.projection = cascade.projection;
		previous.transform = cascade.transform;
		state.hlod_light_view_previous.push_back(previous);
	}
#endif
}

const GaussianRenderFacadeState::ResourceState::HlodLightViewCut *GaussianSplatRenderer::find_hlod_light_view_cut(uint64_t p_light,
		uint32_t p_cascade) const {
	const auto &state = get_resource_state();
	const gs_hlod_route_clock::ServerFrame server_frame = light_view_server_frame();
	const GaussianRenderFacadeState::ResourceState::HlodLightViewCut *found = nullptr;
	// The latest scene render's cut of this light and cascade in this RS frame (the hook ran right before these passes).
	for (const auto &cut : state.hlod_light_view_cuts) {
		if (cut.light == p_light && cut.cascade == p_cascade && cut.server_frame == server_frame) { found = &cut; }
	}
	return found;
}
