#ifndef GS_HLOD_OBJECTS_ONLY_H
#define GS_HLOD_OBJECTS_ONLY_H

#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/math/vector2i.h"
#include "core/string/ustring.h"

#include <cstdint>

// The objects-only HLOD bundle: the P0-absent mode of the one route (docs/architecture/adr-one-route-many-producers.md
// section 12.7, PR-1). A frame whose renderer has node instances (rows 1..N) but no world cut (P0) - no world at all, or
// a world without an HLOD snapshot - is drawn on the HLOD route with an empty row 0: no snapshot, no world node, no
// ViewSet, and no world floor. Pure, so the routing matrix is a CPU doctest; the publisher reads the inputs and applies
// the plan (GaussianSplatRenderer::try_publish_hlod_resident_contract()).
//
// - A world submission without a snapshot next to node instances is dropped explicitly: the canonical routes never drew
//   it next to a node either (the world row is emitted only without node instances, director build_instance_buffer_for_renderer;
//   measured on a GPU before PR-1). The plan names why (`world_reason`); the renderer reports it as the render stat
//   hlod_world_producer_reason and counts the frames in hlod_world_producer_dropped_frames.
// - Without node instances nothing changes: a world without a snapshot keeps its route and draws.
namespace gs_hlod_objects_only {

static constexpr const char *WORLD_WITHOUT_SNAPSHOT_PREFIX = "hlod_world_without_snapshot:";
// Causes when the world submission names none (the automatic route reports no reason for a world it does not concern).
static constexpr const char *CAUSE_NO_RUNTIME_TREE = "no_runtime_tree";
static constexpr const char *CAUSE_SUBMISSION_NOT_OWNED = "world_submission_not_owned";
static constexpr const char *CAUSE_NO_RENDERABLE_PAYLOAD = "world_without_renderable_payload";
// PR-11a-3b-2: the world route is open but cannot serve this frame (the edited world's F-2 frame, or the emergency brake):
// the node instances draw without the world, which the caller's reason names (hlod_reason, hlod_emergency_brake_reason).
static constexpr const char *WORLD_OMITTED_THIS_FRAME = "hlod_world_omitted_this_frame";

struct Inputs {
	// The world path is available: a current snapshot and the world submission owned by this renderer's
	// owner key. The world path decides the frame then (it may still refuse; that is unchanged).
	bool world_route = false;
	// Visible node instances with asset data for this renderer (rows 1..N of the bundle).
	uint32_t node_rows = 0;
	// An active world submission exists for this renderer, and whether it has a renderable payload (a V4 paged world whose
	// in-memory fallback the materialize RAM budget refused has none: it is submitted, drawn nowhere, never loaded).
	bool world_submission = false;
	bool world_renderable = true;
	// The renderer holds a snapshot (only used to name the cause).
	bool snapshot = false;
	// The submission's hlod_reason (the automatic route's reason; empty when it names none).
	String submission_reason;
	// PR-11a-3b-2: the open world route cannot serve this frame (F-2 or the emergency brake); the nodes draw without it.
	bool edit_omits_world = false;
};

struct Plan {
	bool objects_only = false;
	// Empty when no world was submitted; otherwise WORLD_WITHOUT_SNAPSHOT_PREFIX + cause.
	String world_reason;
};

inline Plan plan(const Inputs &p_in) {
	Plan out;
	if ((p_in.world_route && !p_in.edit_omits_world) || p_in.node_rows == 0) {
		return out;
	}
	out.objects_only = true;
	if (p_in.edit_omits_world) {
		out.world_reason = WORLD_OMITTED_THIS_FRAME;
		return out;
	}
	if (!p_in.world_submission) {
		return out;
	}
	String cause = p_in.submission_reason;
	if (cause.is_empty()) {
		if (!p_in.world_renderable) {
			cause = CAUSE_NO_RENDERABLE_PAYLOAD;
		} else if (p_in.snapshot) {
			cause = CAUSE_SUBMISSION_NOT_OWNED;
		} else {
			cause = CAUSE_NO_RUNTIME_TREE;
		}
	}
	out.world_reason = String(WORLD_WITHOUT_SNAPSHOT_PREFIX) + cause;
	return out;
}

// The first count can exceed the geometric estimate before an overflow sample
// exists. Offer the usual object growth slack only for a standalone request.
// A world omitted from the image still owns its share during the transition.
struct FirstOverlap {
	bool objects_only = false;
	bool world_submitted = false;
	bool world_omitted = false;
	bool handoff = false;
	uint64_t retiring_bytes = 0;

	// The cold texture estimate alone can be zero. Keep the whole grid
	// provisioner's price, plus scratch, CPU slots and any old tile buffers.
	static bool fits(uint64_t p_room, uint64_t p_grid, uint64_t p_other_mandatory, uint64_t p_sort) {
		return p_grid <= p_room && p_other_mandatory <= p_room - p_grid &&
				p_sort <= p_room - p_grid - p_other_mandatory;
	}

	template <typename Fits>
	uint32_t offer(uint32_t p_exact, uint32_t p_padded, const Fits &p_fits) const {
		if (!objects_only || world_submitted || world_omitted || handoff || retiring_bytes || p_padded <= p_exact) {
			return p_exact;
		}
		return p_fits(p_padded) ? p_padded : p_exact;
	}
};

// A one-shot exchange, only for the sorter built with FirstOverlap::offer.
// Its key RID identifies the allocation even if another sorter has the same
// capacity. Never carry evidence across bundles, row changes or camera motion.
struct FirstOverlapReturn {
	struct Owner {
		uint64_t device = 0, keys = 0, bundle = 0, rows = 0, buffers = 0, target = 0;
		Vector2i extent;
		int tile_size = 0;
		Transform3D camera;
		Projection projection;
		uint64_t instance = 0, splats = 0, splat_cap = 0;
		Transform3D placement;
		uint64_t build = 0, assets = 0, asset_id = 0;

		// A count of a subset is not evidence that the full object fits.
		// A change of C_view need not rebuild the bundle or upload rows.
		bool complete() const {
			return instance && splats && splats <= splat_cap;
		}

		bool same_storage_and_view(const Owner &p) const {
			return device == p.device && keys == p.keys && buffers == p.buffers && target == p.target &&
					extent == p.extent && tile_size == p.tile_size && camera == p.camera && projection == p.projection;
		}

		bool matches(const Owner &p) const {
			return same_storage_and_view(p) && bundle == p.bundle && rows == p.rows && instance == p.instance &&
					splats == p.splats && splat_cap == p.splat_cap && placement == p.placement;
		}
	} owner;

	static bool single_static_object(uint32_t p_rows, uint32_t p_visible, bool p_wind, bool p_effectors) {
		// Row 0 is the empty world slot. Even opacity-only effectors can change COUNT.
		return p_rows == 2 && p_visible == 1 && !p_wind && !p_effectors;
	}

	uint32_t exact = 0, padded = 0;
	uint32_t original_exact = 0; // Allocation identity only. Survives release of its original objects-only bundle.
	uint64_t expected = 0;
	bool confirmed_once = false;

	void start(const Owner &p_owner, uint32_t p_exact, uint32_t p_offer, uint32_t p_held, uint64_t p_frame) {
		*this = {};
		if (!p_owner.complete() || !p_owner.keys || !p_owner.bundle || !p_owner.buffers || !p_owner.target || !p_frame ||
				!p_exact || p_offer <= p_exact || p_held != p_offer) {
			return;
		}
		owner = p_owner;
		exact = original_exact = p_exact;
		padded = p_offer;
		expected = p_frame;
	}

	void forget_samples() {
		exact = 0;
		expected = 0;
		confirmed_once = false;
	}

	// Only the first replacement, before it draws. No observation of the previous
	// asset estimates the new one. Use the same geometric demand as a cold start.
	bool replacement(const Owner &p_next, uint32_t p_held, uint32_t p_demand) const {
		return original_exact && !exact && !expected && p_held == padded && p_demand && p_demand <= original_exact &&
				owner.same_storage_and_view(p_next) && p_next.complete() && p_next.bundle && p_next.bundle != owner.bundle &&
				owner.build && p_next.build && p_next.build == owner.build + 1u && owner.assets && p_next.assets &&
				p_next.assets != owner.assets && owner.asset_id && p_next.asset_id &&
				(p_next.asset_id != owner.asset_id || p_next.splats != owner.splats);
	}

	// No credit during the exchange. Its entire new allocation fits now, and
	// only the real difference after retirement would fund the denied scratch.
	static bool resolves_denial(uint64_t p_room, uint64_t p_denied, uint64_t p_mandatory, uint64_t p_live, uint64_t p_new) {
		return p_denied > p_room && p_mandatory >= p_denied && p_mandatory != UINT64_MAX && p_new && p_live > p_new &&
				FirstOverlap::fits(p_room, 0, p_mandatory - p_denied, p_new) && p_mandatory - p_room <= p_live - p_new;
	}

	// COUNT requests a sample after the safe point whenever none is pending.
	// Follow that request from the very first frame. A missing, superseded or
	// failed sample ends the opportunity rather than skipping a possible peak.
	bool ready(const Owner &p_owner, uint32_t p_held, uint32_t p_demand, uint64_t p_frame,
			uint64_t p_pending, uint64_t p_completed, uint32_t p_records) {
		if (!exact || p_held != padded || !owner.matches(p_owner) || !p_demand || p_demand > exact ||
				p_frame <= expected || (p_pending ? p_pending : p_completed) != expected) {
			exact = 0;
			return false;
		}
		if (p_pending) { return false; }
		// Retain the same measured-demand margin as record_storage_target.
		if (!p_records || uint64_t(p_records) * 5u / 4u > exact) {
			exact = 0;
			return false;
		}
		expected = p_frame;
		const bool confirmed = confirmed_once;
		confirmed_once = true;
		return confirmed;
	}
};

} // namespace gs_hlod_objects_only

#endif // GS_HLOD_OBJECTS_ONLY_H
