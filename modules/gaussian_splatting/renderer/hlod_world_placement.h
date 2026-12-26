#ifndef GS_HLOD_WORLD_PLACEMENT_H
#define GS_HLOD_WORLD_PLACEMENT_H

// The world's placement on the HLOD route (CLN-RT03-1, one-route ADR section 12.7, PR-8). Pure and device free.
//
// A GaussianSplatWorld3D whose global transform is rigid (rotation and translation) with a positive uniform scale takes
// the HLOD route placed by that transform. Row 0 of the HLOD bundle (the world's row) carries it exactly as a node
// instance row carries its node's: rotation, inverse rotation, translation and uniform scale. Everything else derives
// the placement from that row, so the GPU and the CPU can never disagree:
//   - the camera-relative frame (shaders/includes/gs_camera_relative.glsl): p_cam = R s p_node + (R s c + T - camera);
//   - the cut (lod/hlod_view_set.cpp): the ViewSet selects in the world's own frame (camera and frustum mapped into it,
//     distance and error scale together) and forms each record's offset R s c + T - camera in double;
//   - shadow casters: the light views' list re-forms a world record's retained offset when the row moved since the main
//     view that formed it (reform_offset); the per-light-view cull transforms the node AABB by the row.
// Anything the frame cannot represent (non-uniform scale, shear, a reflection, a non-finite value) is refused at
// submission with hlod_world_transform_unsupported (lod/hlod_auto_route.h) and counted (transform_refusals()).
//
// The other routes (chunk streaming, resident canonical) do not place a world: there its splats stay at their authored
// world-space positions, as before this record.

#include "../core/gaussian_splat_world_frame.h"
#include "../lod/hlod_view_set.h"
#include "gaussian_gpu_layout.h"

#include "core/math/basis.h"
#include "core/math/quaternion.h"
#include "core/math/transform_3d.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace gs_hlod_world_placement {

static constexpr uint32_t IDENTITY_FLAGS = GS_INSTANCE_FLAG_ROTATION_IDENTITY | GS_INSTANCE_FLAG_SCALE_IDENTITY | GS_INSTANCE_FLAG_TRANSLATION_ZERO;
// A uniform scale this close to 1 is exactly 1 (a pure rotation's column lengths round to 1 +- a few ulp).
static constexpr double UNIT_SCALE_SNAP = 1.0e-6;

// Process-wide count of world submissions refused the HLOD route because of their transform (render stat
// hlod_world_transform_refusals_total). Incremented by GaussianSplatWorld3D, read by the render stats.
inline std::atomic<uint64_t> &transform_refusals() {
	static std::atomic<uint64_t> count{ 0 };
	return count;
}

// True for a transform the camera-relative frame can hold: finite, rigid with a positive uniform scale (the ViewSet's own
// rigid_uniform test) and no reflection. Asked of a row's transform. For a node's transform ask transform_supported().
inline bool placeable(const Transform3D &p_transform) {
	if (!p_transform.origin.is_finite() || !gs_hlod_runtime::rigid_uniform(p_transform.basis)) {
		return false;
	}
	const double det = double(p_transform.basis.determinant());
	return std::isfinite(det) && det > 0.0;
}

// Writes the placement words of the world's row: rotation, inverse rotation, translation and uniform scale, and the
// identity flags. The identity transform gives exactly the identity row (all three flags, unit quaternion, scale 1).
// Only for a transform_supported() transform.
inline void fill_row(const Transform3D &p_transform, InstanceDataGPU &r_row) {
	const Basis &basis = p_transform.basis;
	const double s = (double(basis.get_column(0).length()) + double(basis.get_column(1).length()) + double(basis.get_column(2).length())) / 3.0;
	const float scale = std::abs(s - 1.0) <= UNIT_SCALE_SNAP ? 1.0f : float(s);
	const Quaternion rotation = basis == Basis() ? Quaternion() : basis.get_rotation_quaternion().normalized();
	// The identity's inverse is the identity with +0 (Quaternion::inverse() would write -0 words: a different row).
	const Quaternion inverse = rotation == Quaternion() ? Quaternion() : rotation.inverse();
	r_row.rotation[0] = rotation.x;
	r_row.rotation[1] = rotation.y;
	r_row.rotation[2] = rotation.z;
	r_row.rotation[3] = rotation.w;
	r_row.inv_rotation[0] = inverse.x;
	r_row.inv_rotation[1] = inverse.y;
	r_row.inv_rotation[2] = inverse.z;
	r_row.inv_rotation[3] = inverse.w;
	r_row.translation_scale[0] = p_transform.origin.x;
	r_row.translation_scale[1] = p_transform.origin.y;
	r_row.translation_scale[2] = p_transform.origin.z;
	r_row.translation_scale[3] = scale;
	uint32_t flags = r_row.ids[1] & ~IDENTITY_FLAGS;
	if (rotation == Quaternion()) { flags |= GS_INSTANCE_FLAG_ROTATION_IDENTITY; }
	if (scale == 1.0f) { flags |= GS_INSTANCE_FLAG_SCALE_IDENTITY; }
	if (p_transform.origin == Vector3()) { flags |= GS_INSTANCE_FLAG_TRANSLATION_ZERO; }
	r_row.ids[1] = flags;
}

// The identity placement words (what fill_row(Transform3D()) writes into a zeroed row).
inline InstanceDataGPU identity_row() {
	InstanceDataGPU row = {};
	fill_row(Transform3D(), row);
	return row;
}

inline bool row_is_identity(const InstanceDataGPU &p_row) {
	return (p_row.ids[1] & IDENTITY_FLAGS) == IDENTITY_FLAGS;
}

// The world's placement as the shaders apply it: the flags first (a flagged part is the identity, whatever the words
// hold), then rotation by the row's quaternion and the uniform scale. False for a row the frame cannot represent.
inline bool row_transform(const InstanceDataGPU &p_row, Transform3D &r_transform) {
	const uint32_t flags = p_row.ids[1];
	Basis basis;
	if ((flags & GS_INSTANCE_FLAG_ROTATION_IDENTITY) == 0u) {
		const Quaternion q(p_row.rotation[0], p_row.rotation[1], p_row.rotation[2], p_row.rotation[3]);
		if (!q.is_finite()) { return false; }
		const double length = std::sqrt(double(q.x) * q.x + double(q.y) * q.y + double(q.z) * q.z + double(q.w) * q.w);
		if (!(std::abs(length - 1.0) <= 1.0e-4)) { return false; }
		basis = Basis(q.normalized());
	}
	if ((flags & GS_INSTANCE_FLAG_SCALE_IDENTITY) == 0u) {
		const float s = p_row.translation_scale[3];
		if (!std::isfinite(s) || !(s > 0.0f)) { return false; }
		basis = basis * Basis().scaled(Vector3(s, s, s));
	}
	const Vector3 origin(p_row.translation_scale[0], p_row.translation_scale[1], p_row.translation_scale[2]);
	if (!origin.is_finite()) { return false; }
	r_transform = Transform3D(basis, origin);
	return true;
}

inline bool row_supported(const InstanceDataGPU &p_row) {
	Transform3D transform;
	return row_transform(p_row, transform) && placeable(transform);
}

// True when the HLOD route can place a world by its node's transform. It asks the row as well, because that is what the
// renderer asks: the row holds one scale, the mean of the three axes, so at the smallest scale the route takes (1e-12) the
// transform can pass where its row does not. The world would then be submitted and refused later, without a word from its node.
inline bool transform_supported(const Transform3D &p_transform) {
	if (!placeable(p_transform)) { return false; }
	InstanceDataGPU row = {};
	fill_row(p_transform, row);
	return row_supported(row);
}

// The SnapshotInstance placement of the world's row, in the frame whose origin is `p_frame_origin`.
inline bool row_placement(const InstanceDataGPU &p_row, const gs_world_frame::PreciseCoord &p_frame_origin,
		gs_world_frame::PrecisePlacement &r_placement) {
	Transform3D transform;
	if (!row_transform(p_row, transform) || !placeable(transform)) { return false; }
	return gs_world_frame::PrecisePlacement::from_frame_transform(transform, p_frame_origin, r_placement);
}

// The placement words the shaders read: rotation, translation and scale, and the three identity flags.
inline bool same_placement(const InstanceDataGPU &p_a, const InstanceDataGPU &p_b) {
	return std::memcmp(p_a.rotation, p_b.rotation, sizeof(p_a.rotation)) == 0 &&
			std::memcmp(p_a.translation_scale, p_b.translation_scale, sizeof(p_a.translation_scale)) == 0 &&
			(p_a.ids[1] & IDENTITY_FLAGS) == (p_b.ids[1] & IDENTITY_FLAGS);
}

// A world record's camera-relative offset formed for the row `p_from` (R_a s_a c + T_a - camera), re-formed for the row
// `p_to` against the same camera: c = (R_a s_a)^-1 (offset + camera - T_a), then R_b s_b c + T_b - camera, in double.
// The caster shader takes a world record's offset as it is (gs_caster_camera_offset), so a world moved between the main
// view that formed the list and the shadow pass needs this. Unchanged placement: the offset is left byte for byte.
inline bool reform_offset(const InstanceDataGPU &p_from, const InstanceDataGPU &p_to, const Vector3 &p_camera, float r_offset[3]) {
	if (same_placement(p_from, p_to)) { return true; }
	Transform3D from, to;
	if (!row_transform(p_from, from) || !row_transform(p_to, to)) { return false; }
	double p[3];
	for (int a = 0; a < 3; ++a) { p[a] = double(r_offset[a]) + double(p_camera[a]) - double(from.origin[a]); }
	// (R s)^-1 = R^T / s^2 for a rigid uniform basis (columns orthogonal, each of length s).
	double c[3];
	for (int a = 0; a < 3; ++a) {
		const Vector3 column = from.basis.get_column(a);
		const double s2 = double(column.x) * column.x + double(column.y) * column.y + double(column.z) * column.z;
		if (!(s2 > 0.0) || !std::isfinite(s2)) { return false; }
		c[a] = (double(column.x) * p[0] + double(column.y) * p[1] + double(column.z) * p[2]) / s2;
	}
	float out[3];
	for (int r = 0; r < 3; ++r) {
		const double v = double(to.basis[r][0]) * c[0] + double(to.basis[r][1]) * c[1] + double(to.basis[r][2]) * c[2] +
				double(to.origin[r]) - double(p_camera[r]);
		if (!std::isfinite(v)) { return false; }
		out[r] = float(v);
	}
	for (int a = 0; a < 3; ++a) { r_offset[a] = out[a]; }
	return true;
}

} // namespace gs_hlod_world_placement

#endif // GS_HLOD_WORLD_PLACEMENT_H
