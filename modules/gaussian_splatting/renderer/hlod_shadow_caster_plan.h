#ifndef GS_HLOD_SHADOW_CASTER_PLAN_H
#define GS_HLOD_SHADOW_CASTER_PLAN_H

// Splat shadow casters on the HLOD route (#1095, #1163; docs/architecture/adr-one-route-many-producers.md, F5 "light
// views"). Device-free planning for the light-view caster pass, shared by the renderer and the CPU doctests.
//
// Caster list: formed per light view, never copied from the main view's object records (one-route ADR 12.7 PR-4,
// renderer/hlod_shadow_light_view.h). Its world part is the world records of the previous main view's cut, exactly as
// that view uploaded them (the per-light world cut is PR-5). Its object part is light-view demand: every casting node
// instance of the CURRENT bundle rows (resident whole), whether or not the main view drew it, admitted whole against
// per-light-view caps with a counted refusal. Forward+ renders the shadow passes of a frame BEFORE that frame's GS main
// view, so a shadow pass consumes the previous main view's world records, anchor and atlas, but CURRENT rows (ADR
// dynamics §6.6.1, O9). World offsets retain that view's camera; instance offsets use current translation minus that
// same camera, so frame 0 (no main view yet) still refuses with NO_ACTIVE_HLOD_VIEW.
//
// Representation: depth only, written into Godot's directional/spot atlas rect or omni cube face with Godot's projection
// and depth convention (reverse-Z, depth correction, directional pancake clamp). Godot converts the combined mesh/splat
// cube into its radial-depth dual-paraboloid atlas, so every mesh receiver samples it unchanged. A
// fragment of a splat is an occluder when its Gaussian alpha reaches kAlphaThreshold.

#include "hlod_world_instances.h"
#include "hlod_world_placement.h"

#include "core/math/projection.h"
#include "core/math/rect2.h"
#include "core/math/transform_3d.h"
#include "core/math/vector3.h"
#include "core/templates/local_vector.h"
#include "core/templates/hash_set.h"

#include <cmath>
#include <cstdint>

namespace gs_shadow_caster {

// alpha = opacity * exp(-r^2 / 2) >= threshold marks an occluding fragment (threshold coverage, #1095 section 1).
static constexpr float kAlphaThreshold = 0.5f;
// Godot's pancake clamp for depth casters (scene_forward_clustered.glsl, MODE_RENDER_DEPTH).
static constexpr float kPancakeDepth = 0.9999f;
// Low-pass dilation added to the projected 2D covariance, in shadow-map texels squared (as the color raster does).
static constexpr float kLowPassTexels2 = 0.3f;
// Instance slots one draw may issue. Slots are draw_count * max_chunk_splats (the depth pass's 2D dispatch, flattened).
static constexpr uint64_t kMaxInstanceSlots = uint64_t(1) << 31;

enum class Refusal : uint8_t {
	NONE = 0,
	NOT_DIRECTIONAL, // Legacy refusal name: unknown light or a projection inconsistent with the explicit light type.
	NO_ACTIVE_HLOD_VIEW, // No main view published an active HLOD draw list since the bundle was (re)built.
	// A quantized payload whose layout the caster cannot decode (quantized_payload_supported is false). A supported
	// quantized payload casts through the quantized shader variant (ADR instanced HLOD A7b, #1593).
	QUANTIZED_PAYLOAD,
	EMPTY_DRAW_LIST,
	INSTANCE_SLOT_OVERFLOW,
	BUNDLE_CHANGED, // The relative bundle's buffers are not the ones the record names (rebuilt or released).
	PIPELINE_UNAVAILABLE,
	INVALID_ATLAS_RECT,
	OMNI_PARABOLOID_UNSUPPORTED, // Direct nonlinear hemisphere rasterization is not implemented by these quads.
	ROWS_MISMATCH, // The previous list's ordered row identities/assets no longer name the current rows.
	ROWS_NOT_CURRENT, // Current rows could not be uploaded or changed during the sync.
	ROUTE_NOT_HLOD, // The renderer owns no HLOD shadow route (one-route PR-2: there is no canonical shadow pass).
	// Casters reached this light view, but its per-light caps admitted none of them (hlod_shadow_light_view.h). Every
	// refused object is counted (PassPlan::objects_refused); the view draws nothing rather than a silent subset.
	LIGHT_VIEW_CAP,
	// A directional pass whose actual light box left the volume its light-view world cut was selected for at the frame
	// boundary (one-route PR-5b, renderer/hlod_light_view_cut.h): counted, and the face casts nothing rather than a cut that
	// may miss casters.
	LIGHT_VIEW_COVERAGE_MISS,
};

inline const char *refusal_reason(Refusal p_refusal) {
	switch (p_refusal) {
		case Refusal::NONE:
			return "cast";
		case Refusal::NOT_DIRECTIONAL:
			return "shadow_caster_light_type_not_directional";
		case Refusal::NO_ACTIVE_HLOD_VIEW:
			return "shadow_caster_no_active_hlod_view";
		case Refusal::QUANTIZED_PAYLOAD:
			return "shadow_caster_quantized_payload_unsupported";
		case Refusal::EMPTY_DRAW_LIST:
			return "shadow_caster_empty_draw_list";
		case Refusal::INSTANCE_SLOT_OVERFLOW:
			return "shadow_caster_instance_slot_overflow";
		case Refusal::BUNDLE_CHANGED:
			return "shadow_caster_bundle_changed";
		case Refusal::PIPELINE_UNAVAILABLE:
			return "shadow_caster_pipeline_unavailable";
		case Refusal::INVALID_ATLAS_RECT:
			return "shadow_caster_invalid_atlas_rect";
		case Refusal::OMNI_PARABOLOID_UNSUPPORTED:
			return "shadow_caster_omni_paraboloid_unsupported";
		case Refusal::ROWS_MISMATCH:
			return "shadow_caster_rows_mismatch";
		case Refusal::ROWS_NOT_CURRENT:
			return "shadow_caster_rows_not_current";
		case Refusal::ROUTE_NOT_HLOD:
			return "shadow_caster_route_not_hlod";
		case Refusal::LIGHT_VIEW_CAP:
			return "shadow_caster_light_view_cap_exceeded";
		case Refusal::LIGHT_VIEW_COVERAGE_MISS:
			return "shadow_caster_light_view_coverage_miss";
	}
	return "shadow_caster_unknown";
}

// Quantized payloads the caster reads (ADR instanced HLOD A7b, #1593): PackedGaussianQuantized records with their
// ChunkQuantizationGPU bounds at ChunkMetaGPU.quant_base, decoded by the shared shaders/includes/quantization_dequant.glsl
// exactly as depth_compute.glsl decodes them. Both bit depths must lie in the range that decode uses unclamped
// (POSITION_BITS_MIN/SCALE_BITS_MIN = 8 there) and that the uint16 slots hold (GS_QUANTIZED_BITS_MAX = 16): a depth
// outside it would be dequantized at another step than it was packed with, so the caster refuses instead. scale_bits 0
// (scales not quantized) is outside too: the shared decode then substitutes scale 1.
static constexpr uint32_t kQuantizedBitsMin = 8;
static constexpr uint32_t kQuantizedBitsMax = 16;

inline bool quantized_payload_supported(uint32_t p_position_bits, uint32_t p_scale_bits) {
	return p_position_bits >= kQuantizedBitsMin && p_position_bits <= kQuantizedBitsMax && p_scale_bits >= kQuantizedBitsMin &&
			p_scale_bits <= kQuantizedBitsMax;
}

// What the last main view uploaded (written on the render thread by prepare_hlod_frame, read by the shadow passes).
struct FrameRecord {
	bool valid = false;
	bool quantized = false; // The relative bundle's payload is PackedGaussianQuantized, packed at the bit depths below.
	uint32_t position_bits = 0;
	uint32_t scale_bits = 0;
	uint32_t draw_count = 0; // World records + instance records in the uploaded list.
	uint32_t world_records = 0;
	uint32_t instance_records = 0;
	uint32_t max_chunk_splats = 0; // Largest node/chunk payload of the bundle (the per-record slot stride).
	uint64_t world_splats = 0; // Splats of the world records (sum of the selected nodes' payloads).
	uint64_t instance_splats = 0; // Splats of the admitted objects whose rows cast (refused objects are not in the list).
	Vector3 camera; // Camera position the list's offsets were formed against (origin 0: the route refuses a shift).
	// Row 0 (the world's placement, one-route PR-8) the world records' offsets were formed for. The light views' list
	// re-forms them for the current row when the world moved since (renderer/hlod_world_placement.h reform_offset).
	InstanceDataGPU world_row = gs_hlod_world_placement::identity_row();
	uint64_t origin_revision = 0;
	uint64_t renderer_frame = 0;
	uint64_t bundle_builds = 0; // ResourceState::hlod_bundle_builds when recorded.
	// ResourceState::hlod_draw_list_uploads when the list was uploaded. A later upload rewrites the list the record names;
	// an upload-free rebind (the streamed world's end-of-frame idle restore zeroes only the GPU counter) does not.
	uint64_t draw_list_upload = 0;
	// Per bundle row (InstanceDataGPU index): 1 = the row casts. Row 0 follows the world's own cast_shadow (Godot gives the
	// shared renderer a shadow pass when ANY of its Gaussian instances casts, so that alone says nothing about the
	// world); rows 1..N follow their node's cast_shadow.
	LocalVector<uint32_t> row_casts;
	LocalVector<uint64_t> row_keys; // Exact ordered identity of every row the retained list indexes.
	LocalVector<uint64_t> row_asset_ids;
	LocalVector<uint32_t> row_in_list; // One bit per row, for admission/entry accounting (not a new cut).
	uint64_t world_list_splats = 0; // World payload before applying this frame's cast flag.
	// Chunk-table index of the instance region's first chunk (the world's node count; 0 when P0 is absent): an object
	// record names chunk object_chunk_base + asset.first_chunk + c, exactly as the main view's object records do.
	uint32_t object_chunk_base = 0;

	uint64_t casters() const { return world_splats + instance_splats; }
};

// Equal cardinality alone is insufficient: replacing a visible instance can reassign a row without growing it.
inline Refusal current_rows_refusal(const FrameRecord &p_record, const gs_hlod_bundle::Rows &p_rows,
		const LocalVector<uint64_t> &p_keys) {
	const uint32_t count = p_rows.count();
	if (count == 0 || p_rows.grading.size() != count || p_rows.asset_ids.size() != count || p_keys.size() != count ||
			p_record.row_keys.size() != count || p_record.row_asset_ids.size() != count || p_record.row_casts.size() != count) {
		return Refusal::ROWS_MISMATCH;
	}
	for (uint32_t row = 0; row < count; ++row) {
		if (p_record.row_keys[row] != p_keys[row] || p_record.row_asset_ids[row] != p_rows.asset_ids[row]) {
			return Refusal::ROWS_MISMATCH;
		}
	}
	return Refusal::NONE;
}

// #2048: the last view's record for other rows over the same bundle. A light needs its camera and world records, which stay;
// its objects come from the rows. Which rows cast is set by the refresh that follows.
inline void carry_record(FrameRecord &r_record, const LocalVector<uint64_t> &p_keys, const LocalVector<uint64_t> &p_asset_ids) {
	HashSet<uint64_t> drawn;
	for (uint32_t row = 0; row < r_record.row_keys.size() && row < r_record.row_in_list.size(); ++row) {
		if (r_record.row_in_list[row]) { drawn.insert(r_record.row_keys[row]); }
	}
	r_record.row_keys = p_keys;
	r_record.row_asset_ids = p_asset_ids;
	r_record.row_in_list.resize(p_keys.size());
	r_record.row_casts.resize(p_keys.size());
	for (uint32_t row = 0; row < p_keys.size(); ++row) {
		r_record.row_in_list[row] = drawn.has(p_keys[row]) ? 1u : 0u;
		r_record.row_casts[row] = 0;
	}
}

inline uint32_t entered_rows(const FrameRecord &p_previous, const FrameRecord &p_current) {
	HashSet<uint64_t> previous_keys;
	for (uint32_t old = 1; p_previous.valid && old < p_previous.row_keys.size() && old < p_previous.row_in_list.size(); ++old) {
		if (p_previous.row_in_list[old]) { previous_keys.insert(p_previous.row_keys[old]); }
	}
	uint32_t entered = 0;
	for (uint32_t row = 1; row < p_current.row_keys.size() && row < p_current.row_in_list.size(); ++row) {
		if (!p_current.row_in_list[row]) { continue; }
		entered += previous_keys.has(p_current.row_keys[row]) ? 0u : 1u;
	}
	return entered;
}

inline bool rows_frame_latched(uint64_t p_frame, uint64_t p_bundle, uint64_t p_synced_frame, uint64_t p_synced_bundle) {
	return p_synced_frame != UINT64_MAX && p_frame == p_synced_frame && p_bundle == p_synced_bundle;
}

// Teardown cannot make same-frame canonical fallback legal after shadows consumed this snapshot. Repeated teardown
// must preserve an already retained refusal even after the successful-sync fields have been cleared.
inline uint64_t retained_refusal_frame(bool p_latched, bool p_refused, uint64_t p_synced_frame, uint64_t p_refused_frame) {
	return p_latched ? p_synced_frame : (p_refused ? p_refused_frame : UINT64_MAX);
}

// Published under the renderer's existing shadow_light_snapshot_mutex. Frames name observations, never GPU timing.
struct RowSyncSnapshot {
	uint64_t observed_server_frame = UINT64_MAX;
	uint64_t synced_server_frame = UINT64_MAX;
	uint64_t generation = 0;
	uint64_t entry_renderer_frame = UINT64_MAX;
	uint32_t entered = 0;
	bool current = false;
	Refusal refusal = Refusal::ROWS_NOT_CURRENT;
};

// Per-row cast flags for the rows as uploaded (row 0 = the world). Row 0 casts iff the world casts; a node row casts iff
// its stable key is among the director's visible && casts_shadow records.
inline void build_row_casts(const LocalVector<uint64_t> &p_row_keys, bool p_world_casts,
		const LocalVector<uint64_t> &p_caster_keys, LocalVector<uint32_t> &r_row_casts) {
	r_row_casts.resize(p_row_keys.size());
	for (uint32_t r = 0; r < p_row_keys.size(); ++r) {
		uint32_t casts = r == 0 ? (p_world_casts ? 1u : 0u) : 0u;
		for (uint32_t k = 0; r != 0 && k < p_caster_keys.size() && !casts; ++k) {
			casts = p_caster_keys[k] == p_row_keys[r] ? 1u : 0u;
		}
		r_row_casts[r] = casts;
	}
}

// Splats of the admitted objects whose rows cast: whole assets (the budget rule admits or refuses an object whole), so
// the caster set is exactly what the color view draws minus the rows with cast_shadow off; a refused object casts
// nothing.
inline uint64_t admitted_instance_splats(const gs_hlod_bundle::InstanceRegion &p_region,
		const gs_hlod_bundle::ObjectDemand *p_demands, uint32_t p_demand_count, const gs_hlod_bundle::Admission &p_admission,
		const LocalVector<uint32_t> &p_row_casts) {
	uint64_t splats = 0;
	for (uint32_t index : p_admission.admitted) {
		if (index >= p_demand_count || p_demands[index].asset_index >= p_region.assets.size()) {
			continue;
		}
		const uint32_t row = p_demands[index].row;
		if (row < p_row_casts.size() && p_row_casts[row] != 0) {
			splats += p_region.assets[p_demands[index].asset_index].splat_count;
		}
	}
	return splats;
}

// Completes a record for the list a main view uploaded: `p_world_records` world records (their payloads summing to
// `p_world_record_splats`) followed by the instance records the record already counts (instance_records,
// instance_splats, row_casts). The world's splats are casters only when row 0 casts. An idle streamed world uploads
// its instance records alone (p_world_records = 0): the objects it still draws keep casting (ADR 4.4).
inline void complete_record(FrameRecord &r_record, uint32_t p_world_records, uint64_t p_world_record_splats) {
	const bool world_casts = !r_record.row_casts.is_empty() && r_record.row_casts[0] != 0;
	r_record.world_records = p_world_records;
	r_record.world_list_splats = p_world_record_splats;
	r_record.world_splats = world_casts ? p_world_record_splats : 0;
	r_record.draw_count = p_world_records + r_record.instance_records;
	r_record.valid = true;
}

// Where a light view's object casters come from (hlod_shadow_light_view.h). MAIN_VIEW_LIST is the pre-PR-4 source: a
// TEST-ONLY forcing control (GODOTGS_TEST_SHADOW_CASTERS_MAIN_VIEW_ONLY), never a production fallback.
enum class CasterSource : uint8_t { LIGHT_VIEW_DEMAND, MAIN_VIEW_LIST };

inline const char *caster_source_name(CasterSource p_source) {
	return p_source == CasterSource::MAIN_VIEW_LIST ? "hlod_main_view_draw_list" : "hlod_light_view_demand";
}

struct PassPlan {
	Refusal refusal = Refusal::NONE;
	uint32_t instance_slots = 0;
	uint64_t casters = 0;
	// The pass's per-view list proved that no record can reach its light face (hlod_shadow_face_cull.h placeholder): it
	// draws, writes the face's (empty) depth and submits 0 casters. Its own outcome, never a dropped face (PR-3).
	bool proven_empty = false;
	// min(payload, stride) summed over every record the pass submits, a proven-empty face's placeholder and any listed
	// record that casts nothing included: the slots the indirect args pass (gs_shadow_caster_args.glsl) issues, which
	// checks neither row casts nor face reach. Set by the renderer on the final list; casters is what the pass cast.
	uint64_t listed_payload = 0;
	// Per-light-view caps (hlod_shadow_light_view.h): objects that reached this view and were admitted or refused whole,
	// the refused objects' splats, and the admitted objects the previous main view did not draw. Counted on refused
	// passes too (a LIGHT_VIEW_CAP refusal refuses every object that reached the view).
	uint32_t objects_admitted = 0;
	uint32_t objects_refused = 0;
	uint64_t splats_refused = 0;
	uint32_t objects_off_main = 0;
	// Light-view world cut (one-route PR-5b): a directional pass of a world casts the world from its cascade's own cut.
	// world_cut_pass marks such a pass; world_refused: its world part cast nothing, for the reason the cut gives
	// (gs_light_view_cut::WorldRefusal, as its integer); world_records/world_splats: the cut's records it listed;
	// coverage_miss: its light box left the cut's selection volume (then refusal is LIGHT_VIEW_COVERAGE_MISS).
	bool world_cut_pass = false;
	uint8_t world_refused = 0;
	uint32_t world_records = 0;
	uint64_t world_splats = 0;
	bool coverage_miss = false;

	bool draws() const { return refusal == Refusal::NONE; }
};

enum class LightKind { UNKNOWN, DIRECTIONAL, OMNI_CUBE, OMNI_PARABOLOID, SPOT };

inline const char *light_kind_name(LightKind p_kind) {
	switch (p_kind) {
		case LightKind::DIRECTIONAL: return "directional";
		case LightKind::OMNI_CUBE: return "omni_cube";
		case LightKind::OMNI_PARABOLOID: return "omni_paraboloid";
		case LightKind::SPOT: return "spot";
		default: return "unknown";
	}
}

struct LightPassInfo {
	LightKind kind = LightKind::UNKNOWN;
	int light_type = -1; // RS::LightType, or -1 for legacy direct hook calls.
	int omni_shadow_mode = -1; // RS::LightOmniShadowMode, or -1 for non-omni/unknown.
	int pass_index = -1;
	bool orthographic = false;

	bool supports_hlod_casters() const {
		// Cube faces must arrive BEFORE mesh cube finalization replaces face 0's camera with identity. Direct
		// paraboloids are nonlinear, not orthographic light views. Legacy callers retain orthographic inference.
		if (kind == LightKind::SPOT || kind == LightKind::OMNI_CUBE) {
			return !orthographic;
		}
		return orthographic && (kind == LightKind::DIRECTIONAL || (kind == LightKind::UNKNOWN && light_type == -1));
	}
};

// One supported light view. The bool overload retains legacy callers; typed callers also get mode-specific refusals.
// p_check_slots false: the caller checks the instance-slot limit on the list it finally draws (a light view's culled and
// capped list, hlod_shadow_light_view.h finish_slots); every other refusal is unchanged.
inline PassPlan plan_pass(const FrameRecord &p_record, bool p_supported_light, bool p_bundle_current, bool p_check_slots = true) {
	PassPlan plan;
	if (!p_supported_light) {
		plan.refusal = Refusal::NOT_DIRECTIONAL;
	} else if (!p_record.valid) {
		plan.refusal = Refusal::NO_ACTIVE_HLOD_VIEW;
	} else if (!p_bundle_current) {
		plan.refusal = Refusal::BUNDLE_CHANGED;
	} else if (p_record.quantized && !quantized_payload_supported(p_record.position_bits, p_record.scale_bits)) {
		plan.refusal = Refusal::QUANTIZED_PAYLOAD;
	} else if (p_record.draw_count == 0 || p_record.max_chunk_splats == 0 || p_record.casters() == 0) {
		plan.refusal = Refusal::EMPTY_DRAW_LIST;
	} else if (!p_check_slots) {
		plan.casters = p_record.casters();
	} else {
		const uint64_t slots = uint64_t(p_record.draw_count) * uint64_t(p_record.max_chunk_splats);
		if (slots > kMaxInstanceSlots) {
			plan.refusal = Refusal::INSTANCE_SLOT_OVERFLOW;
		} else {
			plan.instance_slots = uint32_t(slots);
			plan.casters = p_record.casters();
		}
	}
	return plan;
}

inline PassPlan plan_pass(const FrameRecord &p_record, const LightPassInfo &p_light, bool p_bundle_current,
		Refusal p_rows_refusal = Refusal::NONE, bool p_check_slots = true) {
	if (p_light.kind == LightKind::OMNI_PARABOLOID) {
		PassPlan plan;
		plan.refusal = Refusal::OMNI_PARABOLOID_UNSUPPORTED;
		return plan;
	}
	PassPlan plan = plan_pass(p_record, p_light.supports_hlod_casters(), p_bundle_current, p_check_slots);
	if (plan.draws() && p_rows_refusal != Refusal::NONE) {
		plan = PassPlan();
		plan.refusal = p_rows_refusal;
	}
	return plan;
}

// Godot's shadow-pass clip transform (render_forward_clustered.cpp): _render_shadow_pass hands _render_shadow_append
// flip_y = true for a directional pass, _render_shadow_append sets scene_data.flip_y = !p_flip_y, and
// RenderSceneDataRD::update_ubo applies set_depth_correction(scene_data.flip_y). So mesh casters of a directional
// cascade use correction(false): clip = correction(!p_flip_y) * light_projection * light_transform^-1 * world.
// The GS hook passes the same p_flip_y (true for directional). The receivers sample with
// rectm * bias * correction(false, true, false) * camera * modelview (light_storage.cpp), which this matches texel for
// texel. A correction(true) here mirrored every cascade about its light-space centre line (#1095 slice 1 review).
inline Projection godot_shadow_clip(const Projection &p_light_projection, const Transform3D &p_light_transform, bool p_flip_y) {
	Projection correction;
	correction.set_depth_correction(!p_flip_y);
	return correction * p_light_projection * Projection(p_light_transform.affine_inverse());
}

// The same transform for positions relative to the frame camera C (world = p + C), as the HLOD draw list stores them.
inline Projection frame_relative_shadow_clip(const Projection &p_light_projection, const Transform3D &p_light_transform,
		bool p_flip_y, const Vector3 &p_frame_camera) {
	return godot_shadow_clip(p_light_projection, p_light_transform, p_flip_y) * Projection(Transform3D(Basis(), p_frame_camera));
}

// Where Godot's directional receivers sample a world point: atlas-normalised uv and depth of the shadow matrix of
// light_storage.cpp (rectm * bias * correction(false, true, false) * camera * light_transform^-1), for a cascade rect
// in normalised atlas coordinates. Used by the CPU tests to check the caster against the receiver.
inline Vector3 godot_directional_receiver_sample(const Projection &p_light_projection, const Transform3D &p_light_transform,
		const Rect2 &p_atlas_rect_normalized, const Vector3 &p_world) {
	Projection correction;
	correction.set_depth_correction(false, true, false);
	Projection bias;
	bias.set_light_bias();
	Projection rectm;
	rectm.set_light_atlas_rect(p_atlas_rect_normalized);
	const Projection shadow = rectm * bias * correction * p_light_projection * Projection(p_light_transform.affine_inverse());
	return shadow.xform(p_world);
}

// Where the caster writes a clip-space point: the draw list's viewport is the cascade rect (RenderingDevice
// draw_list_begin region), framebuffer row 0 at ndc y = -1, so uv = rect.pos + (ndc.xy * 0.5 + 0.5) * rect.size.
inline Vector3 caster_atlas_sample(const Projection &p_clip, const Rect2 &p_atlas_rect_normalized, const Vector3 &p_point) {
	const Vector3 ndc = p_clip.xform(p_point);
	return Vector3(p_atlas_rect_normalized.position.x + (ndc.x * 0.5f + 0.5f) * p_atlas_rect_normalized.size.x,
			p_atlas_rect_normalized.position.y + (ndc.y * 0.5f + 0.5f) * p_atlas_rect_normalized.size.y, ndc.z);
}

// Pancake: casters in front of the cascade's near plane are clamped, never clipped (Godot's mesh casters do the same).
inline float pancake_depth(float p_ndc_z) {
	return p_ndc_z >= kPancakeDepth ? kPancakeDepth : p_ndc_z;
}

// A caster fragment's depth, as gs_shadow_caster.glsl's fragment stage writes it: the centre depth plus the mean-depth
// plane offset p_plane_dz (interpolated unclamped, so the plane is exact), capped per fragment at the Gaussian's own
// depth extent p_cap. Capping at the quad corners instead bent the plane and flattened its slope inside the ellipse.
inline float caster_fragment_depth(float p_center, float p_plane_dz, float p_cap, bool p_pancake_pass) {
	float depth = p_center + std::fmax(-p_cap, std::fmin(p_plane_dz, p_cap));
	if (p_pancake_pass) {
		depth = pancake_depth(depth);
	}
	return std::fmax(0.0f, std::fmin(depth, 1.0f));
}

// Eigenvalues of the dilated 2D footprint covariance [[a + w, b], [b, c + w]] (a, b, c without the low-pass w), in
// float32 exactly as gs_shadow_caster.glsl computes them. The minor one is det / major, never mid - disc: for an
// elongated splat mid - disc cancels catastrophically (a = 26214400, c ~ 0.3 gave 1e-8 instead of 0.3) and the quad
// collapses to no fragments. det adds w's contribution separately from the cancelling a * c - b * b, and the dilated
// covariance's minor eigenvalue is >= w by construction, so w is an exact floor.
struct FootprintEigen {
	float major = 0.0f;
	float minor = 0.0f;
};

inline FootprintEigen footprint_eigenvalues(float p_a, float p_b, float p_c, float p_low_pass) {
	const float a = p_a + p_low_pass;
	const float c = p_c + p_low_pass;
	const float mid = 0.5f * (a + c);
	const float disc = std::sqrt(std::fmax(mid * mid - (a * c - p_b * p_b), 0.0f));
	FootprintEigen e;
	e.major = mid + disc;
	const float det = std::fmax(p_a * p_c - p_b * p_b, 0.0f) + p_low_pass * (p_a + p_c) + p_low_pass * p_low_pass;
	e.minor = e.major > 0.0f ? std::fmax(det / e.major, std::fmax(p_low_pass, 1e-8f)) : 0.0f;
	return e;
}

// Whether a splat's support ellipsoid (the points within p_sigma_extent sigmas) lies wholly beyond one side plane of a
// perspective light view, as gs_shadow_caster.glsl tests it before it linearises the footprint (gs_caster_beyond_side).
// p_distance is bound * clip.w -/+ clip.xy at the splat's centre, p_plane the gradient of that affine form, p_cov the
// covariance as xx, xy, xz, yy, yz, zz. An affine form's largest value on the ellipsoid is its value at the centre plus
// p_sigma_extent * sqrt(plane^T cov plane): exact, and without a division by clip.w.
inline bool support_beyond_side(float p_distance, const float p_plane[3], const float p_cov[6], float p_sigma_extent) {
	const float x = p_cov[0] * p_plane[0] + p_cov[1] * p_plane[1] + p_cov[2] * p_plane[2];
	const float y = p_cov[1] * p_plane[0] + p_cov[3] * p_plane[1] + p_cov[4] * p_plane[2];
	const float z = p_cov[2] * p_plane[0] + p_cov[4] * p_plane[1] + p_cov[5] * p_plane[2];
	const float variance = p_plane[0] * x + p_plane[1] * y + p_plane[2] * z;
	return p_distance + p_sigma_extent * std::sqrt(std::fmax(variance, 0.0f)) < 0.0f;
}

// The caster's mean-depth slope g = S'^-1 c (texel offset -> light depth), as gs_shadow_caster.glsl computes it:
// through the dilated footprint's eigenbasis (footprint_eigenvalues and the shader's axis0), never through the
// adjugate / det, which cancels to det = 0 in float32 for a needle tilted across both axes and drops the plane. S' is
// the dilated covariance the quad already uses (minor eigenvalue >= the low-pass), so g is the conditional mean slope
// of the blurred Gaussian and stays bounded.
struct DepthGradient {
	float x = 0.0f;
	float y = 0.0f;
};

inline DepthGradient caster_depth_gradient(float p_a, float p_b, float p_c, float p_low_pass, float p_cx, float p_cy) {
	const FootprintEigen e = footprint_eigenvalues(p_a, p_b, p_c, p_low_pass);
	DepthGradient g;
	if (!(e.major > 0.0f) || !(e.minor > 0.0f)) {
		return g;
	}
	const float a = p_a + p_low_pass;
	const float c = p_c + p_low_pass;
	float ax = 0.0f;
	float ay = 0.0f;
	if (std::fabs(p_b) > 1e-12f) {
		// The formulation without cancellation: (major - c, b) when a dominates, else (b, major - a).
		ax = a >= c ? e.major - c : p_b;
		ay = a >= c ? p_b : e.major - a;
		const float len = std::sqrt(ax * ax + ay * ay);
		ax /= len;
		ay /= len;
	} else if (a >= c) {
		ax = 1.0f;
	} else {
		ay = 1.0f;
	}
	const float p0 = (ax * p_cx + ay * p_cy) / e.major;
	const float p1 = (-ay * p_cx + ax * p_cy) / e.minor;
	g.x = ax * p0 - ay * p1;
	g.y = ay * p0 + ax * p1;
	return g;
}

// Per-renderer-frame caster accounting (stats shadow_caster_*). Shadow passes of a frame run before its main view, at
// renderer frame counter F; get_render_stats() after that frame shows frame_count F + 1, so shadow_caster_frame is
// frame_count - 1 exactly like sort_dispatch_frame.
struct FrameStats {
	uint64_t frame = UINT64_MAX;
	uint32_t passes_cast = 0;
	uint32_t passes_refused = 0;
	uint64_t casters = 0; // Sum over the frame's cast passes (a caster counts once per cascade it is drawn into).
	uint64_t instance_slots = 0;
	Refusal last_refusal = Refusal::NONE;
	uint64_t total_passes_cast = 0;
	uint64_t total_passes_refused = 0;
	// Per-view caster lists (hlod_shadow_face_cull.h), over this frame's cast passes: passes drawn from a view list or
	// from the whole list, and the records listed out of the records available to those listed passes.
	uint32_t view_list_passes = 0;
	uint32_t whole_list_passes = 0;
	uint64_t view_list_records = 0;
	uint64_t view_list_available = 0;
	// Cast passes whose view list proved the face empty (PassPlan::proven_empty), this frame and over the lifetime.
	uint32_t faces_proven_empty = 0;
	uint64_t total_faces_proven_empty = 0;
	// Cast passes that read a quantized payload (A7b, #1593), this frame and over the lifetime.
	uint32_t quantized_passes = 0;
	uint64_t total_quantized_passes = 0;
	// Cast passes drawn with per-record indirect draws (GsSplatShadowCaster::IndirectRoute::INDIRECT) and the passes that
	// fell back to the direct draw for any reason but a test's forced reference (last_indirect_fallback names the last
	// one's IndirectRoute), this frame and over the lifetime. issued_slots: the slots the frame's cast passes issued to
	// the vertex stage as the host counts them, instance_slots for a direct pass and PassPlan::listed_payload for an
	// indirect one, whose args pass issues min(payload, stride) per submitted record (a placeholder's too, so a proven-empty
	// face can issue slots while it casts 0).
	uint32_t indirect_passes = 0;
	uint64_t total_indirect_passes = 0;
	uint32_t indirect_fallbacks = 0;
	uint64_t total_indirect_fallbacks = 0;
	uint8_t last_indirect_fallback = 0;
	uint64_t issued_slots = 0;
	// Light-view object demand (hlod_shadow_light_view.h), summed over this frame's passes (an object counts once per
	// light view it reaches): admitted, refused by the per-light caps (with their splats), and admitted objects the
	// previous main view did not draw. `source` names where the last pass's object casters came from.
	uint64_t light_view_objects = 0;
	uint64_t light_view_objects_refused = 0;
	uint64_t light_view_splats_refused = 0;
	uint64_t light_view_objects_off_main = 0;
	uint64_t total_light_view_objects_refused = 0;
	CasterSource source = CasterSource::LIGHT_VIEW_DEMAND;
	// Light-view world cut (one-route PR-5b), over this frame's directional passes of a world: passes, the world records and
	// splats they cast from their own cuts, passes whose world part cast nothing (with a reason) and coverage misses.
	uint32_t world_cut_passes = 0;
	uint64_t world_cut_records = 0;
	uint64_t world_cut_splats = 0;
	uint32_t world_cut_refused = 0;
	uint32_t coverage_miss = 0;
	uint64_t total_world_cut_refused = 0;
	uint64_t total_coverage_miss = 0;
	uint8_t last_world_refusal = 0;

	void record(uint64_t p_frame, const PassPlan &p_plan) {
		if (frame != p_frame) {
			frame = p_frame;
			passes_cast = passes_refused = 0;
			casters = instance_slots = 0;
			last_refusal = Refusal::NONE;
			view_list_passes = whole_list_passes = 0;
			view_list_records = view_list_available = 0;
			faces_proven_empty = 0;
			quantized_passes = 0;
			indirect_passes = indirect_fallbacks = 0;
			issued_slots = 0;
			light_view_objects =light_view_objects_refused = light_view_splats_refused = light_view_objects_off_main = 0;
			world_cut_passes = world_cut_refused = coverage_miss = 0;
			world_cut_records = world_cut_splats = 0;
			last_world_refusal = 0;
		}
		if (p_plan.world_cut_pass) {
			++world_cut_passes;
			world_cut_records += p_plan.world_records;
			world_cut_splats += p_plan.world_splats;
			if (p_plan.world_refused != 0) {
				++world_cut_refused;
				++total_world_cut_refused;
				last_world_refusal = p_plan.world_refused;
			}
			if (p_plan.coverage_miss) {
				++coverage_miss;
				++total_coverage_miss;
			}
		}
		light_view_objects += p_plan.objects_admitted;
		light_view_objects_refused += p_plan.objects_refused;
		light_view_splats_refused += p_plan.splats_refused;
		light_view_objects_off_main += p_plan.objects_off_main;
		total_light_view_objects_refused += p_plan.objects_refused;
		if (p_plan.draws()) {
			++passes_cast;
			++total_passes_cast;
			casters += p_plan.casters;
			instance_slots += p_plan.instance_slots;
			if (p_plan.proven_empty) {
				++faces_proven_empty;
				++total_faces_proven_empty;
			}
		} else {
			++passes_refused;
			++total_passes_refused;
			last_refusal = p_plan.refusal;
		}
	}

	// After record() for the same pass: a cast pass that read a quantized payload.
	void record_payload(const PassPlan &p_plan, bool p_quantized) {
		if (!p_plan.draws() || !p_quantized) { return; }
		++quantized_passes;
		++total_quantized_passes;
	}

	// After record() for the same pass: whether a cast pass drew indirectly, or fell back (p_route is the caster's
	// IndirectRoute, kept as a byte so this header does not depend on the caster).
	void record_draw(const PassPlan &p_plan, bool p_indirect, bool p_fallback, uint8_t p_route) {
		if (!p_plan.draws()) { return; }
		issued_slots += p_indirect ? p_plan.listed_payload : p_plan.instance_slots;
		if (p_indirect) {
			++indirect_passes;
			++total_indirect_passes;
		} else if (p_fallback) {
			++indirect_fallbacks;
			++total_indirect_fallbacks;
			last_indirect_fallback = p_route;
		}
	}

	// After record() for the same pass: how a cast pass chose its records.
	void record_list(const PassPlan &p_plan, bool p_view_list, uint32_t p_listed, uint32_t p_available) {
		if (!p_plan.draws()) { return; }
		if (p_view_list) {
			++view_list_passes;
			view_list_records += p_listed;
			view_list_available += p_available;
		} else {
			++whole_list_passes;
		}
	}
};

// Off-screen route (owner decision 34): passes handed to a renderer that no on-screen caster brought (its casting slots
// are all outside the camera's view; RenderDataRD::gaussian_shadow_offscreen_begin). Grouped by RenderingServer frame,
// because such a renderer may draw no main view and so never advance its own frame counter. A pass whose per-view list
// proves that no casting row reaches the view is skipped: nothing drawn, not a cast or refused pass, counted here.
// `passes - passes_cast - passes_no_reach` are the off-screen passes refused (they are also in FrameStats).
struct OffscreenPassStats {
	uint64_t server_frame = UINT64_MAX;
	uint32_t passes = 0;
	uint32_t passes_cast = 0;
	uint32_t passes_no_reach = 0;
	uint64_t total_passes = 0;
	uint64_t total_passes_cast = 0;
	uint64_t total_passes_no_reach = 0;

	void begin_pass(uint64_t p_server_frame) {
		if (server_frame != p_server_frame) {
			server_frame = p_server_frame;
			passes = passes_cast = passes_no_reach = 0;
		}
		++passes;
		++total_passes;
	}
	void record_cast() {
		++passes_cast;
		++total_passes_cast;
	}
	void record_no_reach() {
		++passes_no_reach;
		++total_passes_no_reach;
	}
};

// An off-screen-only pass is skipped exactly when it would draw and its own view list proved that no record reaches the
// view (PassPlan::proven_empty). A pass of a renderer with an on-screen caster keeps drawing its proven-empty faces
// (PR-3), and a refusal stays a counted refusal.
inline bool offscreen_pass_out_of_reach(bool p_offscreen_only, bool p_view_list, const PassPlan &p_plan) {
	return p_offscreen_only && p_view_list && p_plan.draws() && p_plan.proven_empty;
}

// All shadow routes, grouped by RenderingServer frame, independent of renderer-counter advances inside canonical
// shadow passes. Publish the renderer counter observed at the first identified pass of each RS frame. HLOD shadow
// passes do not advance that counter, so the stamp equals FrameStats::frame there. No GPU state or device access.
// Invalid light IDs (legacy direct hook calls) are ignored, including for the frame stamp and no-caster count.
// A frame retains at most kMaxLights distinct IDs. Further new-light passes increment overflow_passes; existing
// entries still accumulate. Missing/overflowed lights are never fabricated as zero-caster observations.
struct LightFrameStats {
	static constexpr uint32_t kMaxLights = 256;
	struct Light {
		uint64_t id = 0;
		uint64_t casters = 0;
		uint64_t passes = 0;
		uint64_t no_caster_passes = 0; // Passes that submitted 0 casters, proven-empty faces included.
		// Successful passes whose view list proved the face empty (PassPlan::proven_empty). A pass in no_caster_passes but
		// not here rastered nothing without that proof: a dropped face (S1 per face, PR-3).
		uint64_t proven_empty_passes = 0;
		uint64_t cast_passes = 0;
		uint64_t ortho_passes = 0;
		LightKind kind = LightKind::UNKNOWN;
		LightPassInfo last_pass;
		Refusal last_refusal = Refusal::NONE; // Last HLOD refusal this RS frame; successful passes still count normally.
	};
	// Plain values only: LocalVector copies own their storage. No shared Dictionary/Variant or recorder references.
	struct Snapshot {
		uint64_t renderer_frame = UINT64_MAX;
		uint64_t overflow_passes = 0;
		uint64_t no_caster_count = 0;
		LocalVector<Light> lights;
	};
	uint64_t server_frame = UINT64_MAX;
	uint64_t renderer_frame = UINT64_MAX;
	LocalVector<Light> lights;
	uint64_t overflow_passes = 0;

	void record(uint64_t p_server_frame, uint64_t p_renderer_frame, uint64_t p_light_id, bool p_success, uint64_t p_rastered_splat_count, const LightPassInfo &p_pass = LightPassInfo(), Refusal p_refusal = Refusal::NONE, bool p_proven_empty = false) {
		if (p_light_id == 0) {
			return;
		}
		if (server_frame != p_server_frame) {
			server_frame = p_server_frame;
			renderer_frame = p_renderer_frame;
			lights.clear();
			overflow_passes = 0;
		}
		uint32_t index = 0;
		while (index < lights.size() && lights[index].id != p_light_id) {
			++index;
		}
		if (index == lights.size()) {
			if (lights.size() == kMaxLights) {
				++overflow_passes;
				return;
			}
			Light light;
			light.id = p_light_id;
			light.kind = p_pass.kind;
			lights.push_back(light);
		}
		Light &light = lights[index];
		const uint64_t casters = p_success ? p_rastered_splat_count : 0;
		light.casters += casters;
		if (light.kind != p_pass.kind) {
			light.kind = LightKind::UNKNOWN; // A mixed-type ID remains visibly inconsistent for the rest of the frame.
		}
		light.last_pass = p_pass;
		if (p_refusal != Refusal::NONE) {
			light.last_refusal = p_refusal;
		}
		light.cast_passes += p_success ? 1 : 0;
		light.ortho_passes += p_pass.orthographic ? 1 : 0;
		++light.passes;
		if (casters == 0) {
			++light.no_caster_passes;
			// Only a successful pass that submitted nothing can carry the proof; a refusal or failure never does.
			light.proven_empty_passes += p_success && p_proven_empty ? 1 : 0;
		}
	}

	uint64_t no_caster_lights() const {
		uint64_t count = 0;
		for (const Light &light : lights) {
			if (light.casters == 0) {
				++count;
			}
		}
		return count;
	}

	Snapshot snapshot() const {
		Snapshot copy;
		copy.renderer_frame = renderer_frame;
		copy.overflow_passes = overflow_passes;
		copy.no_caster_count = no_caster_lights();
		copy.lights = lights;
		return copy;
	}
};

} // namespace gs_shadow_caster

#endif // GS_HLOD_SHADOW_CASTER_PLAN_H
