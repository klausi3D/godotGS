#pragma once

#include "core/math/transform_3d.h"
#include "core/object/ref_counted.h"
#include "core/string/ustring.h"

#include "gaussian_data.h"
#include "gaussian_sh_rotation.h"

class GaussianSplatWorld;

// Bakes a node transform into the splats of a world (deletion plan v2 step 2.4, decision N4).
//
// The HLOD route places a world by one row: rotation, translation and one uniform scale
// (renderer/hlod_world_placement.h). A non-uniform scale, a shear or a reflection does not fit into it. Such a transform
// is applied once, here, to the splats themselves: the result is an ordinary world that needs no transform and costs
// nothing per frame.
//
// Per splat, for the affine map x -> M x + t:
//   centre      M p + t, in double;
//   covariance  M S M^T, stored as the rotation and scale of M R diag(s) by a one-sided Jacobi SVD in double. It works on
//               the factor and not on the covariance, so a thin splat's smallest axis keeps its precision;
//   normal      M^-T n, normalised;
//   SH          rotated by Q, the orthogonal matrix nearest to M (its polar factor). View-dependent colour has no exact
//               transform under a stretch or shear; Q is exact for a rotation and a reflection, and with a stretch along
//               the splats' own frame it leaves the colour as captured. Q may be a reflection (N4): make_orthogonal().
// Colour, opacity, semantics and the painterly fields do not change. The HLOD tree is baked again.
namespace gs_world_transform_bake {

struct Map {
	double m[3][3] = {}; // the linear part M, row-major
	double normal[3][3] = {}; // M^-T up to a positive factor
	double origin[3] = {};
	GaussianSHRotation::Rotation sh; // of Q
};

// False when the transform is not finite or squashes the world flat (its smallest stretch is under 1e-6 of its largest);
// r_reason then says so.
bool make_map(const Transform3D &p_transform, Map &r_map, String &r_reason);

// Applies p_map to one splat and its high-order SH (p_high_count vectors, may be 0). False when the splat has an
// incomplete SH band, which cannot be rotated.
bool apply(const Map &p_map, Gaussian &r_gaussian, Vector3 *r_sh_high_order, uint32_t p_first_count, uint32_t p_high_count);

// A new resident world: p_source with p_transform applied to every splat, with a new HLOD tree. p_source may be resident,
// streamed or a V4 paged package and is not modified. A world that is returned is one the HLOD route takes. Null when refused,
// with the reason for the user in r_reason. Two limits: the whole payload is held in memory, at most p_ram_budget_bytes; and the
// result has to pass the route's fixed limit for a world in memory (GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT).
Ref<GaussianSplatWorld> bake(const Ref<GaussianSplatWorld> &p_source, const Transform3D &p_transform, uint64_t p_ram_budget_bytes, String &r_reason);

} // namespace gs_world_transform_bake
