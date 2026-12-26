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
// Without these limits, see bake_to_file().
// r_try_other_way, here and below: set when it failed for a cause of its own, so the other way may work.
Ref<GaussianSplatWorld> bake(const Ref<GaussianSplatWorld> &p_source, const Transform3D &p_transform, uint64_t p_ram_budget_bytes, String &r_reason, bool *r_try_other_way = nullptr);
// Writes the result of bake() to p_path as a V4 package, through a temporary file next to it. Never over a file that is there.
bool save_new_file(const Ref<GaussianSplatWorld> &p_baked, const String &p_path, String &r_reason);

// The same on the disk, for a world of any size: the splats are read and transformed block by block and written to a temporary
// plain world, and the out-of-core builder makes a V4 package from that at p_path, which must not exist. Returns the world loaded
// from it. Every value is stored exactly, whatever the source's encoding, so the file can be several times as large as a GSQ
// source. Peak memory: one block and the builder's reservation (gs_world_rewrite::MAX_RAM_BYTES at most). The temporary files need
// disk space for a second copy of the splats next to the result. Takes about 40 seconds per million splats of SH degree 3. Refuses metadata
// that the builder would drop, and worlds whose splats are marked as islands.
Ref<GaussianSplatWorld> bake_to_file(const Ref<GaussianSplatWorld> &p_source, const Transform3D &p_transform, const String &p_path, String &r_reason, bool *r_try_other_way = nullptr);

// Whether a world that gets a file is baked in memory first: a small one, because that is much faster, and one whose metadata only
// that way keeps. Both only where it fits.
constexpr uint64_t IN_MEMORY_PAYLOAD_BYTES = uint64_t(96) << 20; // as in the world importer
bool bakes_in_memory(const Ref<GaussianSplatWorld> &p_source, uint64_t p_ram_budget_bytes);
// Whether a world in memory is certain to be over GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT, so that
// GaussianSplatWorld.save_hlod_paged() refuses it. Its snapshot holds every splat twice and room to pack it
// (GaussianSplatWorld::capture_hlod_runtime_snapshot()). A world without a tree can still be over it with its tree.
bool exceeds_snapshot_limit(const Ref<GaussianSplatWorld> &p_world);
#ifdef TESTS_ENABLED
// 0 bakes every world on the disk that gets a file; a negative value restores the constant.
void set_in_memory_payload_bytes_for_test(int64_t p_bytes);
#endif

} // namespace gs_world_transform_bake
