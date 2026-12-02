#ifndef GS_HLOD_SHADOW_LIGHT_VIEW_H
#define GS_HLOD_SHADOW_LIGHT_VIEW_H

// Light-view caster demand (one-route ADR 12.7, PR-4; instanced-HLOD ADR 10.2 and its A7). Device-free; shared by the
// renderer and the CPU doctests.
//
// A light view's caster list is formed for the light views, never copied from the main view's object records: an object
// outside the camera frustum but inside a light's view casts onto the receivers the camera sees. The list has one entry
// per DrawnNodeGPU record, in producer order, each tagged with the producer that formed it:
//   WORLD   - the world records of the previous main view's cut, exactly as that view uploaded them, for POSITIONAL light
//             faces only (spot, omni cube; their light-view world cut follows #1424). A directional cascade never lists
//             them: it casts the world from its own light-view cut (one-route PR-5b, renderer/hlod_light_view_cut.h; a
//             ViewSet view per cascade, A7a owner, per-light caps), which _render_hlod_shadow_casters() lists instead.
//   OBJECTS - every casting node instance of the CURRENT bundle rows. Object assets are resident whole in the bundle's
//             instance region, so this demand needs no admission: each object is listed whole (all its chunks), with
//             the same chunk indices and asset-local payload the main view would draw it with.
// A later producer (A7: the placements of instanced HLOD) appends its own records with its own tag; the per-view
// culling (hlod_shadow_face_cull.h), the cap accounting and the counters below take any tag and never look at the
// main view's rows.
//
// Caps, per light view (directional cascade, spot, omni cube face). After the view's culling, the objects that still
// reach it are admitted WHOLE in priority order (nearest the frame camera first, then by row) while the admitted count
// stays within max_objects and their listed splats within max_splats. Every object that reaches the view and is not
// admitted is counted with its splats (PassPlan::objects_refused / splats_refused). A view whose reaching casters are all
// refused draws nothing and refuses with Refusal::LIGHT_VIEW_CAP; a view is never a silent subset.
//
// Wind and effectors on off-screen casters: every row's displacement bound (the renderer's per-row margins, formed from
// the rows and never from the main view) inflates that row's record support, so a swaying object outside the camera
// frustum is culled from a light view only when no displaced splat can reach it.

#include "hlod_shadow_face_cull.h"
#include "hlod_world_placement.h"

#include "core/templates/local_vector.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace gs_shadow_light_view {

enum class Producer : uint8_t { WORLD = 0, OBJECTS = 1 };

// Default per-light-view caps. Objects are resident whole, so a light view's cost is its records times the bundle's slot
// stride; the 2^31 instance-slot refusal (gs_shadow_caster::kMaxInstanceSlots) stays a tripwire behind these caps.
static constexpr uint32_t kDefaultMaxObjects = 1024;

struct Caps {
	uint32_t max_objects = kDefaultMaxObjects;
	uint64_t max_splats = UINT64_MAX;
};

// One caster the caps admit or refuse whole: an object (all its records), keyed by its row.
struct Caster {
	Producer producer = Producer::OBJECTS;
	uint32_t row = 0;
	uint32_t first_record = 0;
	uint32_t record_count = 0;
	uint64_t splats = 0; // Casting splats of all its records.
	double priority = 0.0; // Smaller first.
	bool in_main_view = false; // The previous main view's list held this row (diagnostics only, never a filter).
};

// The light views' caster list of one RS frame. Render thread only; rebuilt when the frame, the bundle, the main view's
// list or the source changes.
struct Content {
	bool valid = false;
	gs_shadow_caster::CasterSource source = gs_shadow_caster::CasterSource::LIGHT_VIEW_DEMAND;
	uint64_t server_frame = UINT64_MAX;
	uint64_t bundle_builds = 0;
	uint64_t draw_list_upload = 0;
	gs_shadow_refresh::PublishedContent list; // World records first, then each caster's records contiguously.
	LocalVector<uint8_t> record_producer; // Producer per record.
	LocalVector<uint32_t> record_caster; // Caster index per record; UINT32_MAX for records the caps do not govern.
	LocalVector<Caster> casters; // Priority order.
	uint32_t world_records = 0;
	uint64_t world_splats = 0; // Casting world splats (0 when row 0 does not cast).
	uint32_t object_records = 0;
	uint64_t object_splats = 0;

	void clear() {
		valid = false;
		list = gs_shadow_refresh::PublishedContent();
		record_producer.clear();
		record_caster.clear();
		casters.clear();
		world_records = object_records = 0;
		world_splats = object_splats = 0;
	}

	bool matches(uint64_t p_server_frame, const gs_shadow_caster::FrameRecord &p_record, gs_shadow_caster::CasterSource p_source) const {
		return valid && p_record.valid && server_frame != UINT64_MAX && server_frame == p_server_frame &&
				bundle_builds == p_record.bundle_builds && draw_list_upload == p_record.draw_list_upload && source == p_source;
	}

	uint32_t size() const { return list.gpu_draws.size(); }
};

inline void push_record(Content &r_content, const DrawnNodeGPU &p_draw, const gs_shadow_refresh::Geometry &p_geometry,
		Producer p_producer, uint32_t p_caster) {
	r_content.list.gpu_draws.push_back(p_draw);
	DrawnNodeGPU anchor_free = p_draw;
	// As PublishedContent::publish: identity comes from the geometry and current rows, never from rounded GPU offsets.
	for (float &offset : anchor_free.camera_offset) { offset = 0; }
	r_content.list.draws.push_back(anchor_free);
	r_content.list.geometry.push_back(p_geometry);
	r_content.record_producer.push_back(uint8_t(p_producer));
	r_content.record_caster.push_back(p_caster);
}

// The light views' list for the record `p_record` (the previous main view's list, published as `p_main`), the current
// bundle rows and the bundle's instance region (`p_instance_geometry`: one entry per region chunk). LIGHT_VIEW_DEMAND
// lists every casting object row; MAIN_VIEW_LIST (TEST-ONLY control) lists exactly the main view's object records, as
// before PR-4. False, with r_content invalid, when the inputs do not describe one consistent bundle.
inline bool build_content(const gs_shadow_caster::FrameRecord &p_record, const gs_shadow_refresh::PublishedContent &p_main,
		const gs_hlod_bundle::InstanceRegion &p_region, const gs_hlod_bundle::Rows &p_rows,
		const LocalVector<gs_shadow_refresh::Geometry> &p_instance_geometry, gs_shadow_caster::CasterSource p_source,
		uint64_t p_server_frame, Content &r_content, bool p_reform_world_offsets = true) {
	r_content.clear();
	const uint32_t rows = p_rows.count();
	if (!p_record.valid || p_main.gpu_draws.size() != p_record.draw_count || p_main.geometry.size() != p_record.draw_count ||
			rows == 0 || p_record.row_casts.size() != rows || p_record.row_in_list.size() != rows || p_rows.asset_ids.size() != rows) {
		return false;
	}
	const bool world_casts = p_record.row_casts[0] != 0;
	for (uint32_t i = 0; i < p_record.draw_count; ++i) {
		if (p_main.gpu_draws[i].instance_id != 0) { continue; }
		// The caster takes a world record's offset as it is (gs_caster_camera_offset) and the placement from the current
		// row 0: a world moved since the main view formed this offset (one-route PR-8) gets it re-formed for that row.
		DrawnNodeGPU draw = p_main.gpu_draws[i];
		if (p_reform_world_offsets &&
				!gs_hlod_world_placement::reform_offset(p_record.world_row, p_rows.instances[0], p_record.camera, draw.camera_offset)) {
			r_content.clear();
			return false;
		}
		push_record(r_content, draw, p_main.geometry[i], Producer::WORLD, UINT32_MAX);
		++r_content.world_records;
		r_content.world_splats += world_casts ? p_main.geometry[i].splats : 0u;
	}
	if (p_source == gs_shadow_caster::CasterSource::MAIN_VIEW_LIST) {
		// The pre-PR-4 list: the main view's object records in its order, one caster per contiguous row run.
		for (uint32_t i = 0; i < p_record.draw_count; ++i) {
			const uint32_t row = p_main.gpu_draws[i].instance_id;
			if (row == 0) { continue; }
			if (row >= rows) { r_content.clear(); return false; }
			if (r_content.casters.is_empty() || r_content.casters[r_content.casters.size() - 1].row != row) {
				Caster caster;
				caster.row = row;
				caster.first_record = r_content.size();
				caster.priority = double(r_content.casters.size());
				caster.in_main_view = true;
				r_content.casters.push_back(caster);
			}
			Caster &caster = r_content.casters[r_content.casters.size() - 1];
			push_record(r_content, p_main.gpu_draws[i], p_main.geometry[i], Producer::OBJECTS, r_content.casters.size() - 1);
			++caster.record_count;
			caster.splats += p_record.row_casts[row] ? p_main.geometry[i].splats : 0u;
		}
	} else {
		LocalVector<Caster> casters;
		LocalVector<uint32_t> assets;
		for (uint32_t row = 1; row < rows; ++row) {
			if (!p_record.row_casts[row]) { continue; }
			const int asset_index = p_region.find(p_rows.asset_ids[row]);
			if (asset_index < 0) { return false; }
			const gs_hlod_bundle::InstanceAsset &asset = p_region.assets[asset_index];
			if (uint64_t(asset.first_chunk) + asset.chunk_count > p_instance_geometry.size()) { return false; }
			const InstanceDataGPU &r = p_rows.instances[row];
			const float scale = std::fabs(r.translation_scale[3]);
			const Vector3 translation(r.translation_scale[0], r.translation_scale[1], r.translation_scale[2]);
			const Quaternion rotation(r.rotation[0], r.rotation[1], r.rotation[2], r.rotation[3]);
			const Vector3 center = rotation.xform(asset.bounds_center * scale) + translation;
			Caster caster;
			caster.row = row;
			caster.priority = double((center - p_record.camera).length());
			if (!std::isfinite(caster.priority)) { caster.priority = INFINITY; }
			caster.in_main_view = p_record.row_in_list[row] != 0;
			casters.push_back(caster);
			assets.push_back(uint32_t(asset_index));
		}
		LocalVector<uint32_t> order;
		order.resize(casters.size());
		for (uint32_t i = 0; i < order.size(); ++i) { order[i] = i; }
		std::stable_sort(order.ptr(), order.ptr() + order.size(), [&](uint32_t a, uint32_t b) {
			return casters[a].priority < casters[b].priority || (casters[a].priority == casters[b].priority && casters[a].row < casters[b].row);
		});
		for (uint32_t k = 0; k < order.size(); ++k) {
			Caster caster = casters[order[k]];
			const gs_hlod_bundle::InstanceAsset &asset = p_region.assets[assets[order[k]]];
			const InstanceDataGPU &r = p_rows.instances[caster.row];
			// The caster shader takes an object's translation from the current row (gs_caster_camera_offset); the offset
			// is written as the main view writes it, T - camera, for byte-compatible records.
			const Vector3 offset = Vector3(r.translation_scale[0], r.translation_scale[1], r.translation_scale[2]) - p_record.camera;
			caster.first_record = r_content.size();
			const uint32_t index = r_content.casters.size();
			for (uint32_t c = 0; c < asset.chunk_count; ++c) {
				const gs_shadow_refresh::Geometry &geometry = p_instance_geometry[asset.first_chunk + c];
				push_record(r_content, gs_hlod_gpu::make_drawn_node(caster.row, p_record.object_chunk_base + asset.first_chunk + c, offset),
						geometry, Producer::OBJECTS, index);
				++caster.record_count;
				caster.splats += geometry.splats;
			}
			r_content.casters.push_back(caster);
		}
	}
	for (const Caster &caster : r_content.casters) {
		r_content.object_records += caster.record_count;
		r_content.object_splats += caster.splats;
	}
	r_content.source = p_source;
	r_content.server_frame = p_server_frame;
	r_content.bundle_builds = p_record.bundle_builds;
	r_content.draw_list_upload = p_record.draw_list_upload;
	r_content.valid = true;
	return true;
}

// The caster record the light views plan against: the main view's record (bundle, anchor, rows, cast flags) with the
// light views' list in place of the main view's.
inline void light_record(const gs_shadow_caster::FrameRecord &p_record, const Content &p_content, gs_shadow_caster::FrameRecord &r_light) {
	r_light = p_record;
	if (!p_content.valid) {
		r_light.valid = false;
		return;
	}
	r_light.world_records = p_content.world_records;
	r_light.world_splats = p_content.world_splats;
	r_light.instance_records = p_content.object_records;
	r_light.instance_splats = p_content.object_splats;
	r_light.draw_count = p_content.size();
}

struct CapStats {
	uint32_t reached = 0; // Casters with at least one record in the view's list.
	uint32_t admitted = 0;
	uint32_t refused = 0;
	uint64_t refused_splats = 0;
	uint32_t admitted_off_main = 0;
	bool emptied = false; // The caps refused every record of a list that had casters: refuse the pass (LIGHT_VIEW_CAP).
};

// Applies the per-light-view caps to a view list (indices into p_content's list, as build_view_list forms them, or every
// casting record for a whole-list view). Records whose caster is refused leave r_list; r_stats.listed and listed_splats
// follow. A placeholder-only list (proven empty) is untouched.
inline void apply_caps(const Content &p_content, const Caps &p_caps, LocalVector<uint32_t> &r_list,
		gs_shadow_face_cull::ListStats &r_stats, CapStats &r_caps) {
	r_caps = CapStats();
	if (r_stats.placeholder || r_list.is_empty()) { return; }
	const uint32_t count = p_content.casters.size();
	LocalVector<uint64_t> listed_splats;
	LocalVector<uint8_t> listed;
	listed_splats.resize(count);
	listed.resize(count);
	for (uint32_t c = 0; c < count; ++c) {
		listed_splats[c] = 0;
		listed[c] = 0;
	}
	for (uint32_t index : r_list) {
		const uint32_t caster = index < p_content.record_caster.size() ? p_content.record_caster[index] : UINT32_MAX;
		if (caster >= count) { continue; }
		listed[caster] = 1;
		listed_splats[caster] += p_content.list.geometry[index].splats;
	}
	LocalVector<uint8_t> admitted;
	admitted.resize(count);
	uint64_t splats = 0;
	for (uint32_t c = 0; c < count; ++c) { // Content::casters is in priority order.
		admitted[c] = 0;
		if (!listed[c]) { continue; }
		++r_caps.reached;
		if (r_caps.admitted < p_caps.max_objects && listed_splats[c] <= p_caps.max_splats - splats) {
			admitted[c] = 1;
			splats += listed_splats[c];
			++r_caps.admitted;
			r_caps.admitted_off_main += p_content.casters[c].in_main_view ? 0u : 1u;
		} else {
			++r_caps.refused;
			r_caps.refused_splats += listed_splats[c];
		}
	}
	if (r_caps.refused == 0) { return; }
	uint32_t kept = 0;
	for (uint32_t i = 0; i < r_list.size(); ++i) {
		const uint32_t index = r_list[i];
		const uint32_t caster = index < p_content.record_caster.size() ? p_content.record_caster[index] : UINT32_MAX;
		if (caster < count && !admitted[caster]) { continue; }
		r_list[kept++] = index;
	}
	r_list.resize(kept);
	r_stats.listed = kept;
	r_stats.listed_splats -= r_caps.refused_splats;
	r_caps.emptied = kept == 0;
}

// Carries a view's cap outcome into its pass plan (after apply_view_list). An emptied view refuses with LIGHT_VIEW_CAP;
// its refused objects stay counted.
inline void apply_cap_outcome(gs_shadow_caster::PassPlan &r_plan, const CapStats &p_caps) {
	r_plan.objects_admitted = p_caps.admitted;
	r_plan.objects_refused = p_caps.refused;
	r_plan.splats_refused = p_caps.refused_splats;
	r_plan.objects_off_main = p_caps.admitted_off_main;
	if (p_caps.emptied && r_plan.draws()) {
		const gs_shadow_caster::PassPlan counted = r_plan;
		r_plan = gs_shadow_caster::PassPlan();
		r_plan.refusal = gs_shadow_caster::Refusal::LIGHT_VIEW_CAP;
		r_plan.objects_refused = counted.objects_refused;
		r_plan.splats_refused = counted.splats_refused;
	}
}

// A light view's pass before its list is formed: every refusal of plan_pass but the instance-slot limit, which binds the
// list the view finally draws (finish_slots). The uncapped light record may exceed the limit while one view draws little.
inline gs_shadow_caster::PassPlan plan_light_pass(const gs_shadow_caster::FrameRecord &p_light_record,
		const gs_shadow_caster::LightPassInfo &p_light, bool p_bundle_current, gs_shadow_caster::Refusal p_rows_refusal) {
	return gs_shadow_caster::plan_pass(p_light_record, p_light, p_bundle_current, p_rows_refusal, false);
}

// The instance-slot limit on the culled and capped list: p_records records at the bundle's slot stride. Over the limit
// the pass refuses with INSTANCE_SLOT_OVERFLOW (its cap counters kept); never a truncated list.
inline void finish_slots(gs_shadow_caster::PassPlan &r_plan, uint64_t p_records, uint32_t p_stride) {
	if (!r_plan.draws()) { return; }
	const uint64_t slots = p_records * uint64_t(p_stride);
	if (slots > gs_shadow_caster::kMaxInstanceSlots) {
		const gs_shadow_caster::PassPlan counted = r_plan;
		r_plan = gs_shadow_caster::PassPlan();
		r_plan.refusal = gs_shadow_caster::Refusal::INSTANCE_SLOT_OVERFLOW;
		r_plan.objects_refused = counted.objects_refused;
		r_plan.splats_refused = counted.splats_refused;
		return;
	}
	r_plan.instance_slots = uint32_t(slots);
}

// Hands the refresh index (rebuilt from p_content.list) the light views' admission order and caps, so a positional light
// whose reachable casters exceed the caps refreshes when the camera reorders them (ContentIndex::selection_digest).
inline void set_index_selection(gs_shadow_refresh::ContentIndex &r_index, const Content &p_content,
		const gs_shadow_caster::FrameRecord &p_record, const Caps &p_caps) {
	auto &selection = r_index.selection;
	selection.clear();
	selection.record_caster = p_content.record_caster;
	for (const Caster &caster : p_content.casters) {
		selection.caster_keys.push_back(caster.row < p_record.row_keys.size() ? p_record.row_keys[caster.row] : uint64_t(caster.row));
		selection.caster_splats.push_back(caster.splats);
		selection.total_splats += caster.splats;
	}
	selection.max_objects = p_caps.max_objects;
	selection.max_splats = p_caps.max_splats;
}

} // namespace gs_shadow_light_view

#endif // GS_HLOD_SHADOW_LIGHT_VIEW_H
