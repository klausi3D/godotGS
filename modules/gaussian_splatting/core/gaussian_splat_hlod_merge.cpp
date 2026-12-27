#include "gaussian_splat_hlod_merge.h"
#include "gaussian_splat_hlod_tree.h"

#include "core/error/error_macros.h"
#include "core/math/math_funcs.h"
#include "core/os/os.h"
#include "core/string/ustring.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

namespace gs_hlod {

void set_node_payload_semantics(GaussianSplatHlodNode &r_node, const SplatSpan &p_payload) {
	r_node.max_wind_weight = 0;
	bool valid = p_payload.count > 0;
	for (uint32_t i = 0; i < p_payload.count; ++i) {
		const uint32_t word = p_payload.gaussians[i].semantic;
		valid &= gaussian_semantic_valid(word);
		r_node.max_wind_weight = MAX(r_node.max_wind_weight, gaussian_semantic_wind_weight(word));
	}
	r_node.flags = (r_node.flags & ~kNodeFlagSemanticValid) | (valid ? kNodeFlagSemanticValid : 0u);
}

namespace {

static constexpr double kTwoPi = 6.283185307179586;
static constexpr double kMinEigen = 1e-14; // floor of covariance eigenvalues (as the prototype)
static constexpr double kWeightEpsilon = 1e-20;
static constexpr uint32_t kCellCoordBits = 21u;
static constexpr int64_t kCellCoordLimit = int64_t(1) << kCellCoordBits;

inline float clamp01(float p_v) {
	return p_v < 0.0f ? 0.0f : (p_v > 1.0f ? 1.0f : p_v);
}

inline void sorted_sigmas(const Gaussian &p_g, float &r_max, float &r_mid) {
	float a = Math::abs(p_g.scale.x);
	float b = Math::abs(p_g.scale.y);
	float c = Math::abs(p_g.scale.z);
	if (a < b) {
		SWAP(a, b);
	}
	if (b < c) {
		SWAP(b, c);
	}
	if (a < b) {
		SWAP(a, b);
	}
	r_max = a;
	r_mid = b;
}

// Rotation matrix of a quaternion (normalized first), row-major R[row][col]; the standard
// 3DGS convention Sigma = R diag(s^2) R^T, as gsply.quat_to_mat of the ADR prototype.
inline void quat_to_matrix(const Quaternion &p_q, double r_m[3][3]) {
	double x = p_q.x, y = p_q.y, z = p_q.z, w = p_q.w;
	const double n = std::sqrt(x * x + y * y + z * z + w * w);
	if (n > 0.0) {
		x /= n;
		y /= n;
		z /= n;
		w /= n;
	} else {
		x = 0.0;
		y = 0.0;
		z = 0.0;
		w = 1.0;
	}
	r_m[0][0] = 1.0 - 2.0 * (y * y + z * z);
	r_m[0][1] = 2.0 * (x * y - w * z);
	r_m[0][2] = 2.0 * (x * z + w * y);
	r_m[1][0] = 2.0 * (x * y + w * z);
	r_m[1][1] = 1.0 - 2.0 * (x * x + z * z);
	r_m[1][2] = 2.0 * (y * z - w * x);
	r_m[2][0] = 2.0 * (x * z - w * y);
	r_m[2][1] = 2.0 * (y * z + w * x);
	r_m[2][2] = 1.0 - 2.0 * (x * x + y * y);
}

// Cyclic Jacobi eigen-decomposition of a symmetric 3x3 matrix. Eigenvalues ascending; eigenvector
// k is column k of r_vec. Deterministic (fixed sweep order).
void eigen_symmetric3(const double p_packed[6], double r_val[3], double r_vec[3][3]) {
	double a[3][3] = {
		{ p_packed[0], p_packed[1], p_packed[2] },
		{ p_packed[1], p_packed[3], p_packed[4] },
		{ p_packed[2], p_packed[4], p_packed[5] },
	};
	double v[3][3] = { { 1.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 }, { 0.0, 0.0, 1.0 } };
	static const int pairs[3][2] = { { 0, 1 }, { 0, 2 }, { 1, 2 } };
	for (int sweep = 0; sweep < 64; sweep++) {
		const double off = a[0][1] * a[0][1] + a[0][2] * a[0][2] + a[1][2] * a[1][2];
		const double diag = a[0][0] * a[0][0] + a[1][1] * a[1][1] + a[2][2] * a[2][2];
		if (off == 0.0 || off <= 1e-30 * diag) {
			break;
		}
		for (int k = 0; k < 3; k++) {
			const int p = pairs[k][0];
			const int q = pairs[k][1];
			const double apq = a[p][q];
			if (apq == 0.0) {
				continue;
			}
			const double theta = (a[q][q] - a[p][p]) / (2.0 * apq);
			const double t = (theta >= 0.0 ? 1.0 : -1.0) / (std::fabs(theta) + std::sqrt(theta * theta + 1.0));
			const double c = 1.0 / std::sqrt(t * t + 1.0);
			const double s = t * c;
			// A' = J^T A J with J the Givens rotation in the (p, q) plane.
			for (int r = 0; r < 3; r++) {
				const double arp = a[r][p];
				const double arq = a[r][q];
				a[r][p] = c * arp - s * arq;
				a[r][q] = s * arp + c * arq;
			}
			for (int r = 0; r < 3; r++) {
				const double apr = a[p][r];
				const double aqr = a[q][r];
				a[p][r] = c * apr - s * aqr;
				a[q][r] = s * apr + c * aqr;
			}
			for (int r = 0; r < 3; r++) {
				const double vrp = v[r][p];
				const double vrq = v[r][q];
				v[r][p] = c * vrp - s * vrq;
				v[r][q] = s * vrp + c * vrq;
			}
		}
	}
	int order[3] = { 0, 1, 2 };
	const double vals[3] = { a[0][0], a[1][1], a[2][2] };
	// Ascending, ties by index (stable).
	for (int i = 1; i < 3; i++) {
		for (int j = i; j > 0 && vals[order[j]] < vals[order[j - 1]]; j--) {
			SWAP(order[j], order[j - 1]);
		}
	}
	for (int k = 0; k < 3; k++) {
		r_val[k] = vals[order[k]];
		for (int r = 0; r < 3; r++) {
			r_vec[r][k] = v[r][order[k]];
		}
	}
}

// Shepperd's method, as gsply.mat_to_quat; p_m is a proper rotation (columns = axes).
Quaternion matrix_to_quat(const double p_m[3][3]) {
	double w, x, y, z;
	const double tr = p_m[0][0] + p_m[1][1] + p_m[2][2];
	if (tr > 0.0) {
		const double s = std::sqrt(MAX(tr + 1.0, 1e-12)) * 2.0;
		w = 0.25 * s;
		x = (p_m[2][1] - p_m[1][2]) / s;
		y = (p_m[0][2] - p_m[2][0]) / s;
		z = (p_m[1][0] - p_m[0][1]) / s;
	} else if (p_m[0][0] > p_m[1][1] && p_m[0][0] > p_m[2][2]) {
		const double s = std::sqrt(MAX(1.0 + p_m[0][0] - p_m[1][1] - p_m[2][2], 1e-12)) * 2.0;
		w = (p_m[2][1] - p_m[1][2]) / s;
		x = 0.25 * s;
		y = (p_m[0][1] + p_m[1][0]) / s;
		z = (p_m[0][2] + p_m[2][0]) / s;
	} else if (p_m[1][1] > p_m[2][2]) {
		const double s = std::sqrt(MAX(1.0 + p_m[1][1] - p_m[0][0] - p_m[2][2], 1e-12)) * 2.0;
		w = (p_m[0][2] - p_m[2][0]) / s;
		x = (p_m[0][1] + p_m[1][0]) / s;
		y = 0.25 * s;
		z = (p_m[1][2] + p_m[2][1]) / s;
	} else {
		const double s = std::sqrt(MAX(1.0 + p_m[2][2] - p_m[0][0] - p_m[1][1], 1e-12)) * 2.0;
		w = (p_m[1][0] - p_m[0][1]) / s;
		x = (p_m[0][2] + p_m[2][0]) / s;
		y = (p_m[1][2] + p_m[2][1]) / s;
		z = 0.25 * s;
	}
	const double n = std::sqrt(w * w + x * x + y * y + z * z);
	return Quaternion(real_t(x / n), real_t(y / n), real_t(z / n), real_t(w / n));
}


// Buckets the non-pass-through splats of p_rep on the eps grid. Fills r_entries sorted by
// (cell, index) and r_pass_through (1 = passes through). Returns ERR_PARAMETER_RANGE_ERROR when the
// grid is too fine for the 21-bit-per-axis cell key (the caller's eps is far below the content
// extent) and ERR_OUT_OF_MEMORY when the scratch cannot grow (entries then empty).
Error bucket_cells(const SplatSpan &p_rep, const Vector3 &p_origin, double p_eps, MergeScratch &r_scratch) {
	LocalVector<MergeCellEntry> &r_entries = r_scratch.entries;
	LocalVector<uint8_t> &r_pass_through = r_scratch.pass_through;
	LocalVector<int64_t> &cells = r_scratch.cells;
	r_entries.clear();
	if (!fallible_resize(r_pass_through, p_rep.count, "gs_hlod::bucket_cells pass_through")) {
		return ERR_OUT_OF_MEMORY;
	}
	if (p_rep.count == 0u) {
		return OK;
	}
	int64_t lo[3] = { INT64_MAX, INT64_MAX, INT64_MAX };
	int64_t hi[3] = { INT64_MIN, INT64_MIN, INT64_MIN };
	if (!fallible_resize(cells, uint64_t(p_rep.count) * 3u, "gs_hlod::bucket_cells cells")) {
		return ERR_OUT_OF_MEMORY;
	}
	uint32_t merged = 0u;
	for (uint32_t i = 0; i < p_rep.count; i++) {
		const Gaussian &g = p_rep.gaussians[i];
		float s_max, s_mid;
		sorted_sigmas(g, s_max, s_mid);
		const bool pass = 2.0 * double(s_max) >= p_eps;
		r_pass_through[i] = pass ? 1u : 0u;
		if (pass) {
			continue;
		}
		merged++;
		const double p[3] = { double(g.position.x), double(g.position.y), double(g.position.z) };
		const double o[3] = { double(p_origin.x), double(p_origin.y), double(p_origin.z) };
		for (int a = 0; a < 3; a++) {
			const double f = std::floor((p[a] - o[a]) / p_eps);
			if (!(f > -9.0e15 && f < 9.0e15)) {
				return ERR_PARAMETER_RANGE_ERROR;
			}
			const int64_t c = int64_t(f);
			cells[i * 3u + uint32_t(a)] = c;
			lo[a] = MIN(lo[a], c);
			hi[a] = MAX(hi[a], c);
		}
	}
	if (merged == 0u) {
		return OK;
	}
	for (int a = 0; a < 3; a++) {
		if (hi[a] - lo[a] >= kCellCoordLimit) {
			return ERR_PARAMETER_RANGE_ERROR;
		}
	}
	if (!fallible_resize(r_entries, merged, "gs_hlod::bucket_cells entries")) {
		return ERR_OUT_OF_MEMORY;
	}
	uint32_t w = 0u;
	for (uint32_t i = 0; i < p_rep.count; i++) {
		if (r_pass_through[i]) {
			continue;
		}
		// Lexicographic (x, y, z) order of the relative cell = the prototype's
		// key (cx * dy + cy) * dz + cz order. Bit 63 is the splat's DC encoding: sh_dc is decoded
		// as dc + 0.5 (LINEAR_RGB) or 1.5 sigmoid(dc) - 0.25 (LEGACY_BIAS, gs_sh_binning.glsl),
		// so averaging across encodings would mix colour spaces; worlds merged from several
		// assets carry both (core/gaussian_splat_merge_utils.cpp). Cells never mix them. With a
		// single encoding the bit is constant and the order is the prototype's.
		const uint64_t cx = uint64_t(cells[i * 3u + 0u] - lo[0]);
		const uint64_t cy = uint64_t(cells[i * 3u + 1u] - lo[1]);
		const uint64_t cz = uint64_t(cells[i * 3u + 2u] - lo[2]);
		const uint64_t encoding = gaussian_get_dc_encoding(p_rep.gaussians[i].render_meta) == GAUSSIAN_DC_ENCODING_LINEAR_RGB ? 1u : 0u;
		r_entries[w].key = (encoding << 63u) | (cx << (2u * kCellCoordBits)) | (cy << kCellCoordBits) | cz;
		r_entries[w].index = i;
		r_entries[w].layer = 0;
		r_entries[w].region_id = gaussian_semantic_region(p_rep.gaussians[i].semantic);
		w++;
	}
	std::sort(r_entries.ptr(), r_entries.ptr() + r_entries.size());
	return OK;
}

// Rule 4 (now 6) works only inside an already accepted merge-only cell. The three old cell
// coordinates are dead once the DC/region/grid keys have been made. Reuse those
// 24 bytes per input, including in the bounded-memory tiled stitch.
struct LayerGrid {
	const SplatSpan &span;
	const Vector3 &origin;
	LocalVector<int64_t> &cells;

	// Use a common orthonormal frame for a small cone of unoriented thin axes.
	// Quantizing the two slopes relative to the dominant component identifies n
	// and -n. Project the next cyclic axis onto the plane to fix the tangent.
	static constexpr int kSlope = 32;
	static constexpr int kBins = 2 * kSlope + 1;
	static_assert(3 * kBins * kBins <= UINT16_MAX);

	// Pitch belongs to the key: equal integer coordinates at different scales do
	// not denote neighbours. Bounds leave room for every float scale exponent.
	static bool coordinate(double p_distance, double p_pitch, int p_exponent, int64_t &r_key) {
		const double cell = std::floor(p_distance / p_pitch);
		if (!(std::abs(cell) < 9e15) || p_exponent < -256 || p_exponent >= 256) {
			return false;
		}
		r_key = int64_t(cell) * 512 + (p_exponent + 256);
		return true;
	}

	// Zero pitch selects the local power-of-two grid. A fixed pitch is used only
	// when the fine subdivision does not fit the original reduction target.
	uint16_t key(uint32_t p_index, bool p_probe, double p_u, double p_v) {
		const Gaussian &g = span.gaussians[p_index];
		const int thin = g.scale.abs().min_axis_index();
		const double thickness = std::abs(double(g.scale[thin]));
		float wide, mid;
		sorted_sigmas(g, wide, mid);
		if (!(g.opacity >= 0.5f && thickness > 0.0 && mid >= 4.0 * thickness && wide <= 2.0 * mid && std::isfinite(mid))) {
			return 0;
		}
		double rotation[3][3];
		quat_to_matrix(g.rotation, rotation);
		int d = 0;
		for (int axis = 1; axis < 3; ++axis) {
			if (std::abs(rotation[axis][thin]) > std::abs(rotation[d][thin])) {
				d = axis;
			}
		}
		const int u = (d + 1) % 3;
		const int v = (d + 2) % 3;
		const double su = std::round(kSlope * rotation[u][thin] / rotation[d][thin]);
		const double sv = std::round(kSlope * rotation[v][thin] / rotation[d][thin]);
		if (!(std::abs(su) <= kSlope && std::abs(sv) <= kSlope)) {
			return 0;
		}
		const double length = std::sqrt(kSlope * kSlope + su * su + sv * sv);
		const double x = double(g.position[d]) - origin[d];
		const double y = double(g.position[u]) - origin[u];
		const double z = double(g.position[v]) - origin[v];
		const double depth = (x * kSlope + y * su + z * sv) / length;
		const double tangent = std::sqrt(kSlope * kSlope + sv * sv);
		const double a = (y * length - depth * su) / tangent;
		const double b = (z * kSlope - x * sv) / tangent;
		const int e = std::ilogb(double(mid)) + (p_probe ? -1 : 1);
		const int normal_e = std::ilogb(thickness) - 1;
		const double pitch = std::ldexp(1.0, e);
		int64_t *cell = cells.ptr() + uint64_t(p_index) * 3u;
		if (!coordinate(a, p_u > 0 ? p_u : pitch, p_u > 0 ? 0 : e, cell[0]) ||
				!coordinate(b, p_v > 0 ? p_v : pitch, p_v > 0 ? 0 : e, cell[1]) ||
				!coordinate(depth, std::ldexp(1.0, normal_e), normal_e, cell[2])) {
			return 0;
		}
		if (p_probe) {
			// Compare actual plane distances for the overlap test. The finer normal
			// bins apply only at merge time, to avoid averaging separate sheets.
			static_assert(sizeof(depth) == sizeof(cell[2]));
			memcpy(cell + 2, &depth, sizeof(depth));
		}
		return uint16_t(1 + (d * kBins + int(su) + kSlope) * kBins + int(sv) + kSlope);
	}

	double depth(const MergeCellEntry &p_entry) const {
		double value;
		memcpy(&value, cells.ptr() + uint64_t(p_entry.index) * 3u + 2u, sizeof(value));
		return value;
	}

	int compare(const MergeCellEntry &p_a, const MergeCellEntry &p_b, bool p_probe = false) const {
		if (p_probe) {
			// A dense sheet can straddle the original eps boundary. Detect contact
			// across it, still within one region and DC encoding. The subsequent
			// merge always reimposes the complete original cell key.
			if (p_a.region_id != p_b.region_id) {
				return int(p_a.region_id) - int(p_b.region_id);
			}
			if ((p_a.key >> 63) != (p_b.key >> 63)) {
				return p_a.key < p_b.key ? -1 : 1;
			}
		} else if (!p_a.same_cell(p_b)) {
			return p_a < p_b ? -1 : 1;
		}
		if (p_a.layer != p_b.layer) {
			return int(p_a.layer) - int(p_b.layer);
		}
		if (p_a.layer) {
			for (unsigned i = 0; i < (p_probe ? 2u : 3u); ++i) {
				const int64_t a = cells[uint64_t(p_a.index) * 3u + i];
				const int64_t b = cells[uint64_t(p_b.index) * 3u + i];
				if (a != b) {
					return a < b ? -1 : 1;
				}
			}
		}
		return 0;
	}

	void sort(LocalVector<MergeCellEntry> &r_entries, bool p_probe = false) const {
		std::sort(r_entries.ptr(), r_entries.ptr() + r_entries.size(), [&](const MergeCellEntry &a, const MergeCellEntry &b) {
			const int order = compare(a, b, p_probe);
			if (order == 0 && p_probe && a.layer && depth(a) != depth(b)) {
				return depth(a) < depth(b);
			}
			return order < 0 || (order == 0 && a.index < b.index);
		});
	}

	bool split(LocalVector<MergeCellEntry> &r_entries, double p_eps, uint32_t p_target, const SplatSpan *p_children, uint32_t p_child_count, uint8_t p_interior_children) {
		if (r_entries.size() < 2 || p_child_count > kMaxChildren) {
			return false;
		}
		uint32_t candidates = 0;
		for (MergeCellEntry &entry : r_entries) {
			entry.layer = key(entry.index, true, 0, 0);
			candidates += entry.layer != 0;
		}
		if (candidates >= 2) {
			sort(r_entries, true);
			// Only overlapping thin samples qualify. Keep sparse sheets, including
			// ordinary ground, in the unmodified SAT population.
			uint32_t dense = 0;
			for (uint32_t begin = 0; begin < r_entries.size();) {
				uint32_t end = begin + 1;
				while (end < r_entries.size() && compare(r_entries[begin], r_entries[end], true) == 0) {
					++end;
				}
				if (r_entries[begin].layer) {
					// A broad interval can reach beyond a closer, thinner neighbour.
					// After fixing the bin boundaries the first coordinate is free.
					double right = -DBL_MAX;
					for (uint32_t i = begin; i < end; ++i) {
						const MergeCellEntry &entry = r_entries[i];
						const Vector3 s = span.gaussians[entry.index].scale.abs();
						const double radius = s[s.min_axis_index()];
						cells[uint64_t(entry.index) * 3u] = depth(entry) - radius <= right;
						right = MAX(right, depth(entry) + radius);
					}
					double left = DBL_MAX;
					for (uint32_t i = end; i > begin; --i) {
						MergeCellEntry &entry = r_entries[i - 1];
						const Vector3 s = span.gaussians[entry.index].scale.abs();
						const double radius = s[s.min_axis_index()];
						if (cells[uint64_t(entry.index) * 3u] || depth(entry) + radius >= left) {
							++dense;
						} else {
							entry.layer = 0;
						}
						left = MIN(left, depth(entry) - radius);
					}
				}
				begin = end;
			}
			// Do not increase eps to fund a layer: that would coarsen unrelated cells.
			static constexpr int bins[][2] = { { 0, 0 }, { 4, 2 }, { 2, 2 }, { 2, 1 }, { 1, 1 } };
			for (const auto &bin : bins) {
				if (!dense) {
					break;
				}
				for (MergeCellEntry &entry : r_entries) {
					if (entry.layer) {
						entry.layer = key(entry.index, false, bin[0] ? p_eps / bin[0] : 0, bin[1] ? p_eps / bin[1] : 0);
					}
				}
				sort(r_entries);
				uint32_t count = span.count - r_entries.size() + 1u;
				for (uint32_t i = 1; i < r_entries.size(); ++i) {
					count += compare(r_entries[i - 1], r_entries[i]) != 0;
				}
				if (count <= p_target) {
					// The merge consumes a contiguous run per key. Number the runs
					// only after checking the entire candidate fits.
					MergeCellEntry previous = r_entries[0];
					uint64_t run = 0;
					for (MergeCellEntry &entry : r_entries) {
						run += compare(previous, entry) != 0;
						previous = entry;
						entry.key = run;
						if (entry.layer) {
							uint32_t end = 0;
							for (uint32_t c = 0; c < p_child_count; ++c) {
								end += p_children[c].count;
								if (entry.index < end) {
									entry.layer = (p_interior_children & (1u << c)) ? 2 : 1;
									break;
								}
							}
						}
					}
					return true;
				}
			}
		}
		for (MergeCellEntry &entry : r_entries) {
			entry.layer = 0;
		}
		if (candidates >= 2) {
			std::sort(r_entries.ptr(), r_entries.ptr() + r_entries.size());
		}
		return false;
	}
};

// The integral of -log(1 - alpha exp(-q/2)) over an elliptical Gaussian
// is 2 pi sigma_a sigma_b Li2(alpha). Reflect at 1/2 for bounded series work.
double optical_integral(double p_alpha) {
	constexpr double limit = 1.6449340668482264;
	if (p_alpha >= 1.0) {
		return limit;
	}
	const double x = p_alpha > 0.5 ? 1.0 - p_alpha : p_alpha;
	double sum = 0.0;
	double power = x;
	for (int i = 1; i <= 32; ++i) {
		sum += power / (i * i);
		power *= x;
	}
	return p_alpha > 0.5 ? limit - std::log(p_alpha) * std::log1p(-p_alpha) - sum : sum;
}

// Repeated merging can erase a previously dense sheet. Fit the integral from
// the actual child proxies, saturating opacity before widening in the plane.
void preserve_optical_mass(double p_mass, double r_variance[3], double &r_alpha) {
	const double ratio = p_mass / std::sqrt(r_variance[1] * r_variance[2]);
	if (!(ratio > optical_integral(r_alpha)) || !std::isfinite(ratio)) {
		return;
	}
	const double at_limit = optical_integral(kMaxMergedAlpha);
	if (ratio < at_limit) {
		double high = kMaxMergedAlpha;
		for (int i = 0; i < 24; ++i) {
			const double mid = 0.5 * (r_alpha + high);
			if (optical_integral(mid) <= ratio) {
				r_alpha = mid;
			} else {
				high = mid;
			}
		}
		return;
	}
	r_alpha = kMaxMergedAlpha;
	const double wide = MIN(kSatMaxInflation, ratio / at_limit);
	const double narrow = MIN(MIN(kSatMaxInflation, 1.05), ratio / (at_limit * wide));
	r_variance[2] *= wide * wide;
	r_variance[1] *= narrow * narrow;
}

enum class LayerMerge { NONE, FIRST, REPEATED };

} // namespace

// #1741: the coverage integral( 1 - prod(1 - a_i G_i) ) of the members, seen along the merged splat's normal
// (the plane spanned by the unit vectors p_u and p_v), where G_i is member i projected into that plane. Pairwise overlap
// stands in for the union: E = M (1 - exp(-rho)) / rho with M = sum a_i 2 pi sqrt(det P_i) and
// rho = 2 sum_{i<j} a_i a_j integral(G_i G_j) / M. It is exact for disjoint members. Against a rasterised union (lane F
// oracle, 24 Dec) it is within a few percent for members of similar size, dense, medium or sparse; with sizes spread
// widely it underestimates the union (the estimate is 0.71 of the union for 512 members of widely mixed sizes).
// Above kEnergyExactMembers members, an even stride over the members in a canonical order gives rho as a ratio: the
// sample's own overlap over the sample's own mass, times (n - 1) / (m - 1), the pairs each member has among all n
// against among the m sampled. The canonical order is a fixed hash of the position bits first (positions relative to
// the node), then position, projected shape and opacity. So the result does not depend on the order of the members,
// and the sample is spread evenly at random: a stride over a spatial order never paired near neighbours, which left
// a line or a lattice at 0.25 to 1.9 of the exact value (#1741 review). With 512 sampled, the estimate is typically
// within 5 % of the exact value (one sigma at most 4 %) at 1,024 and 4,096 members of similar size, about 8 % at 16,384;
// more for widely mixed sizes (0.7 to 1.3 at spread 1). Members at the same position share a hash and are under-paired,
// which makes the estimate too high (every splat twice: 1.03 to 1.33) in cells above 512 members.
static constexpr uint32_t kEnergyExactMembers = 512u;

// splitmix64's finaliser (golden_merge_energy.py: mix64).
static uint64_t coverage_mix64(uint64_t p_z) {
	p_z += 0x9e3779b97f4a7c15ull;
	p_z = (p_z ^ (p_z >> 30)) * 0xbf58476d1ce4e5b9ull;
	p_z = (p_z ^ (p_z >> 27)) * 0x94d049bb133111ebull;
	return p_z ^ (p_z >> 31);
}

double members_coverage(const SplatSpan &p_rep, const uint32_t *p_members, uint32_t p_member_count, const double p_u[3],
		const double p_v[3]) {
	struct Projected {
		double x, y, a, b, d, alpha;
		double wx, wy, wz; // position relative to the node: the order does not depend on the signs of p_u and p_v
		uint64_t hash; // of the position bits, the first key of the canonical order
		bool operator<(const Projected &p_o) const {
			if (hash != p_o.hash) {
				return hash < p_o.hash;
			}
			const double l[7] = { wx, wy, wz, a, d, alpha, b };
			const double r[7] = { p_o.wx, p_o.wy, p_o.wz, p_o.a, p_o.d, p_o.alpha, p_o.b };
			return std::lexicographical_compare(l, l + 7, r, r + 7);
		}
	};
	Projected local[64];
	LocalVector<Projected> heap;
	Projected *proj = local;
	if (p_member_count > 64u) {
		heap.resize(p_member_count);
		proj = heap.ptr();
	}
	auto project = [&](const Gaussian &p_g) {
		double ci[6];
		splat_covariance(p_g, ci);
		auto quad = [&](const double *p_a, const double *p_b) {
			const double t0 = ci[0] * p_b[0] + ci[1] * p_b[1] + ci[2] * p_b[2];
			const double t1 = ci[1] * p_b[0] + ci[3] * p_b[1] + ci[4] * p_b[2];
			const double t2 = ci[2] * p_b[0] + ci[4] * p_b[1] + ci[5] * p_b[2];
			return p_a[0] * t0 + p_a[1] * t1 + p_a[2] * t2;
		};
		const double a = MAX(quad(p_u, p_u), kMinEigen), b = quad(p_u, p_v), d = MAX(quad(p_v, p_v), kMinEigen);
		const double px = double(p_g.position.x), py = double(p_g.position.y), pz = double(p_g.position.z);
		uint32_t bits[3];
		std::memcpy(bits, &p_g.position, sizeof(bits));
		const uint64_t hash = coverage_mix64(coverage_mix64(uint64_t(bits[0]) | (uint64_t(bits[1]) << 32)) ^ uint64_t(bits[2]));
		return Projected{ px * p_u[0] + py * p_u[1] + pz * p_u[2], px * p_v[0] + py * p_v[1] + pz * p_v[2], a, b, d,
			double(clamp01(p_g.opacity)), px, py, pz, hash };
	};
	auto area = [](const Projected &p) { return kTwoPi * std::sqrt(MAX(p.a * p.d - p.b * p.b, 0.0)); };
	for (uint32_t m = 0; m < p_member_count; ++m) {
		proj[m] = project(p_rep.gaussians[p_members[m]]);
	}
	std::sort(proj, proj + p_member_count); // the canonical order: sums and the sample no longer follow the input order
	double mass_all = 0.0;
	for (uint32_t m = 0; m < p_member_count; ++m) {
		mass_all += proj[m].alpha * area(proj[m]);
	}
	const uint32_t sampled = MIN(p_member_count, kEnergyExactMembers);
	if (!(mass_all > 0.0) || sampled < 2u) {
		return mass_all;
	}
	// Even stride over the canonical order: sample slot i is member floor(i n / sampled), in place (slot i <= member i).
	if (sampled < p_member_count) {
		for (uint32_t i = 0; i < sampled; ++i) {
			proj[i] = proj[uint64_t(i) * p_member_count / sampled];
		}
	}
	double mass_sampled = 0.0, overlap = 0.0;
	for (uint32_t i = 0; i < sampled; ++i) {
		const Projected &pi = proj[i];
		mass_sampled += pi.alpha * area(pi);
		for (uint32_t j = i + 1u; j < sampled; ++j) {
			const Projected &pj = proj[j];
			const double sa = pi.a + pj.a, sb = pi.b + pj.b, sd = pi.d + pj.d;
			const double sdet = sa * sd - sb * sb;
			if (!(sdet > 0.0)) {
				continue;
			}
			const double dx = pi.x - pj.x, dy = pi.y - pj.y;
			const double q = (sd * dx * dx - 2.0 * sb * dx * dy + sa * dy * dy) / sdet;
			if (q > 60.0) {
				continue;
			}
			const double di = MAX(pi.a * pi.d - pi.b * pi.b, 0.0), dj = MAX(pj.a * pj.d - pj.b * pj.b, 0.0);
			overlap += pi.alpha * pj.alpha * kTwoPi * std::sqrt(di * dj / sdet) * std::exp(-0.5 * q);
		}
	}
	if (!(mass_sampled > 0.0)) {
		return mass_all;
	}
	// rho of the sample, its pairs scaled from m - 1 to n - 1 partners per member.
	const double rho = sampled == p_member_count ? 2.0 * overlap / mass_all :
			2.0 * overlap / mass_sampled * (double(p_member_count) - 1.0) / (double(sampled) - 1.0);
	return rho > 1e-9 ? mass_all * (-std::expm1(-rho)) / rho : mass_all;
}

void splat_covariance(const Gaussian &p_g, double r_cov[6]) {
	double m[3][3];
	quat_to_matrix(p_g.rotation, m);
	const double s2[3] = {
		double(p_g.scale.x) * double(p_g.scale.x),
		double(p_g.scale.y) * double(p_g.scale.y),
		double(p_g.scale.z) * double(p_g.scale.z),
	};
	auto entry = [&](int i, int j) {
		return m[i][0] * s2[0] * m[j][0] + m[i][1] * s2[1] * m[j][1] + m[i][2] * s2[2] * m[j][2];
	};
	r_cov[0] = entry(0, 0);
	r_cov[1] = entry(0, 1);
	r_cov[2] = entry(0, 2);
	r_cov[3] = entry(1, 1);
	r_cov[4] = entry(1, 2);
	r_cov[5] = entry(2, 2);
}

SplatSpan SplatList::span() const {
	SplatSpan s;
	s.gaussians = gaussians.ptr();
	s.sh_high_order = sh_high_order.is_empty() ? nullptr : sh_high_order.ptr();
	s.count = gaussians.size();
	s.sh_high_order_count = sh_high_order_count;
	return s;
}

Error SplatList::append(const SplatSpan &p_src, uint32_t p_first, uint32_t p_count,
		const char *p_where_gaussians, const char *p_where_sh) {
	ERR_FAIL_COND_V(p_src.sh_high_order_count != sh_high_order_count, ERR_INVALID_PARAMETER);
	ERR_FAIL_COND_V(uint64_t(p_first) + uint64_t(p_count) > uint64_t(p_src.count), ERR_INVALID_PARAMETER);
	const uint32_t base = gaussians.size();
	const uint32_t sh_base = sh_high_order.size();
	// A failed SH grow shrinks the Gaussians back, so a failure leaves the list's contents unchanged.
	if (!fallible_resize(gaussians, uint64_t(base) + p_count, p_where_gaussians)) {
		return ERR_OUT_OF_MEMORY;
	}
	if (sh_high_order_count > 0u &&
			!fallible_resize(sh_high_order, uint64_t(sh_base) + uint64_t(p_count) * sh_high_order_count, p_where_sh)) {
		gaussians.resize(base);
		return ERR_OUT_OF_MEMORY;
	}
	if (p_count > 0u) {
		memcpy(gaussians.ptr() + base, p_src.gaussians + p_first, sizeof(Gaussian) * p_count);
	}
	if (sh_high_order_count > 0u) {
		if (p_count > 0u) {
			memcpy(sh_high_order.ptr() + sh_base, p_src.sh_high_order + uint64_t(p_first) * sh_high_order_count,
					sizeof(Vector3) * uint64_t(p_count) * sh_high_order_count);
		}
	}
	return OK;
}

float importance_area(const Gaussian &p_g) {
	float s_max, s_mid;
	sorted_sigmas(p_g, s_max, s_mid);
	return clamp01(p_g.opacity) * s_max * s_mid;
}

bool importance_order(const SplatSpan &p_span, LocalVector<uint32_t> &r_order) {
	LocalVector<float> keys;
	if (!fallible_resize(r_order, p_span.count, "gs_hlod::importance_order order") ||
			!fallible_resize(keys, p_span.count, "gs_hlod::importance_order keys")) {
		r_order.clear();
		return false;
	}
	for (uint32_t i = 0; i < p_span.count; i++) {
		r_order[i] = i;
		keys[i] = importance_area(p_span.gaussians[i]);
	}
	const float *k = keys.ptr();
	std::sort(r_order.ptr(), r_order.ptr() + r_order.size(), [k](uint32_t p_a, uint32_t p_b) {
		return k[p_a] > k[p_b] || (k[p_a] == k[p_b] && p_a < p_b);
	});
	return true;
}

static void merge_cell(const SplatSpan &p_rep, const uint32_t *p_members, uint32_t p_member_count, LayerMerge p_layer,
		Gaussian &r_out, Vector3 *p_out_sh, CellMergeMoments *r_moments) {
	ERR_FAIL_COND(p_member_count == 0u);
	const uint32_t sh_count = p_rep.sh_high_order_count;

	if (p_member_count == 1u) {
		// A cell with a single child is copied unchanged (ADR §6.3, decision 8d): the `sat` formula
		// would map a lone splat's opacity a to 1 - exp(-a), which was a prototype bug.
		const uint32_t idx = p_members[0];
		r_out = p_rep.gaussians[idx];
		if (p_out_sh && sh_count > 0u && p_rep.sh_high_order) {
			memcpy(p_out_sh, p_rep.sh_high_order + uint64_t(idx) * sh_count, sizeof(Vector3) * sh_count);
		}
		if (r_moments) {
			const Gaussian &g = p_rep.gaussians[idx];
			float s_max, s_mid;
			sorted_sigmas(g, s_max, s_mid);
			*r_moments = CellMergeMoments();
			r_moments->weight_sum = double(clamp01(g.opacity)) * s_max * s_mid + kWeightEpsilon;
			r_moments->mean[0] = g.position.x;
			r_moments->mean[1] = g.position.y;
			r_moments->mean[2] = g.position.z;
			splat_covariance(g, r_moments->covariance);
			r_moments->alpha_mass = double(clamp01(g.opacity)) * kTwoPi * s_max * s_mid;
			r_moments->capacity = kTwoPi * double(s_max) * double(s_mid);
			r_moments->inflation = 1.0;
			r_moments->alpha = g.opacity;
		}
		return;
	}

	// Pass 1: weights, weighted mean, heaviest member.
	double weight_sum = 0.0;
	double mean[3] = { 0.0, 0.0, 0.0 };
	double best_w = -1.0;
	double wind_sum = 0.0;
	double class_weights[16] = {};
	bool semantic_valid = true;
	uint32_t best = p_members[0];
	for (uint32_t m = 0; m < p_member_count; m++) {
		const Gaussian &g = p_rep.gaussians[p_members[m]];
		float s_max, s_mid;
		sorted_sigmas(g, s_max, s_mid);
		const double w = double(clamp01(g.opacity)) * double(s_max) * double(s_mid) + kWeightEpsilon;
		weight_sum += w;
		wind_sum += w * gaussian_semantic_wind_weight(g.semantic);
		class_weights[(g.semantic & GS_SEMANTIC_CLASS_MASK) >> GS_SEMANTIC_CLASS_SHIFT] += w;
		semantic_valid &= gaussian_semantic_valid(g.semantic);
		mean[0] += w * double(g.position.x);
		mean[1] += w * double(g.position.y);
		mean[2] += w * double(g.position.z);
		if (w > best_w) {
			best_w = w;
			best = p_members[m];
		}
	}
	mean[0] /= weight_sum;
	mean[1] /= weight_sum;
	mean[2] /= weight_sum;

	// Pass 2: covariance, SH and alpha mass.
	double cov[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
	double dc[4] = { 0.0, 0.0, 0.0, 0.0 };
	double sh1[3][3] = { { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0 } };
	double alpha_mass = 0.0;
	double optical_mass = 0.0;
	double center_scatter = 0.0;
	double intrinsic_trace = 0.0;
	if (p_out_sh && sh_count > 0u) {
		for (uint32_t c = 0; c < sh_count; c++) {
			p_out_sh[c] = Vector3();
		}
	}
	static constexpr uint32_t kStackShVectors = 16u;
	double sh_stack[kStackShVectors * 3u];
	LocalVector<double> sh_heap;
	double *sh_acc = sh_stack;
	if (sh_count > kStackShVectors) {
		sh_heap.resize(sh_count * 3u);
		sh_acc = sh_heap.ptr();
	}
	for (uint32_t c = 0; c < sh_count * 3u; c++) {
		sh_acc[c] = 0.0;
	}
	for (uint32_t m = 0; m < p_member_count; m++) {
		const uint32_t idx = p_members[m];
		const Gaussian &g = p_rep.gaussians[idx];
		float s_max, s_mid;
		sorted_sigmas(g, s_max, s_mid);
		const double a = double(clamp01(g.opacity));
		const double sa = double(s_max) * double(s_mid);
		const double w = a * sa + kWeightEpsilon;
		double ci[6];
		splat_covariance(g, ci);
		const double d[3] = { double(g.position.x) - mean[0], double(g.position.y) - mean[1], double(g.position.z) - mean[2] };
		cov[0] += w * (ci[0] + d[0] * d[0]);
		cov[1] += w * (ci[1] + d[0] * d[1]);
		cov[2] += w * (ci[2] + d[0] * d[2]);
		cov[3] += w * (ci[3] + d[1] * d[1]);
		cov[4] += w * (ci[4] + d[1] * d[2]);
		cov[5] += w * (ci[5] + d[2] * d[2]);
		dc[0] += w * double(g.sh_dc.r);
		dc[1] += w * double(g.sh_dc.g);
		dc[2] += w * double(g.sh_dc.b);
		dc[3] += w * double(g.sh_dc.a);
		for (int k = 0; k < 3; k++) {
			sh1[k][0] += w * double(g.sh_1[k].x);
			sh1[k][1] += w * double(g.sh_1[k].y);
			sh1[k][2] += w * double(g.sh_1[k].z);
		}
		if (sh_count > 0u && p_rep.sh_high_order) {
			const Vector3 *src = p_rep.sh_high_order + uint64_t(idx) * sh_count;
			for (uint32_t c = 0; c < sh_count; c++) {
				sh_acc[c * 3u + 0u] += w * double(src[c].x);
				sh_acc[c * 3u + 1u] += w * double(src[c].y);
				sh_acc[c * 3u + 2u] += w * double(src[c].z);
			}
		}
		alpha_mass += a * kTwoPi * sa;
		if (p_layer == LayerMerge::REPEATED) {
			optical_mass += sa * optical_integral(a);
			center_scatter += w * (d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
			intrinsic_trace += w * (ci[0] + ci[3] + ci[5]);
		}
	}
	for (int k = 0; k < 6; k++) {
		cov[k] /= weight_sum;
	}

	// Energy-preserving `sat` opacity (#1741): the merged splat covers what its members cover, E (members_coverage),
	// seen along its normal. alpha = E / (C k^2) with alpha <= kMaxMergedAlpha; the two largest axes inflate by the
	// smallest k that allows it, k <= kEnergyMaxInflation (layer merges keep their tighter limits, so sheets do not
	// grow into the gaps between them). The previous rule, alpha = 1 - exp(-M / C) with k <= 1.25, kept 0.66 to 0.97
	// of the coverage per merge, which compounded level by level into darker coarse levels. What is left: E is the
	// members' own coverage, but the merged splat's tails reach into neighbouring cells that are covered already, so a
	// dense ground still darkens over the levels, to 0.90 of its leaves at depth 4 and 0.84 at depth 6, inside the
	// area 0.88 and 0.77 (test_hlod_merge_energy.h).
	double lam[3];
	double vec[3][3];
	eigen_symmetric3(cov, lam, vec);
	for (int k = 0; k < 3; k++) {
		lam[k] = MAX(lam[k], kMinEigen);
	}
	double capacity = kTwoPi * std::sqrt(lam[2] * lam[1]);
	const double plane_u[3] = { vec[0][2], vec[1][2], vec[2][2] };
	const double plane_v[3] = { vec[0][1], vec[1][1], vec[2][1] };
	const double coverage = members_coverage(p_rep, p_members, p_member_count, plane_u, plane_v);
	const double maximum = p_layer == LayerMerge::NONE ? kEnergyMaxInflation : (p_layer == LayerMerge::FIRST ? 1.10 : 1.0);
	const double k_inflate = CLAMP(std::sqrt(coverage / (capacity * kMaxMergedAlpha)), 1.0, maximum);
	lam[1] *= k_inflate * k_inflate;
	lam[2] *= k_inflate * k_inflate;
	capacity *= k_inflate * k_inflate;
	double alpha = CLAMP(coverage / capacity, 0.0, kMaxMergedAlpha);
	// If the centres account for more of the extent than the input ellipsoids,
	// redistributing optical depth over the fit would fill intervening gaps.
	if (p_layer == LayerMerge::REPEATED && center_scatter <= intrinsic_trace) {
		preserve_optical_mass(optical_mass, lam, alpha);
	}

	// Proper rotation: flip eigenvector 0 when the basis is left-handed (as the prototype).
	const double det = vec[0][0] * (vec[1][1] * vec[2][2] - vec[1][2] * vec[2][1]) -
			vec[0][1] * (vec[1][0] * vec[2][2] - vec[1][2] * vec[2][0]) +
			vec[0][2] * (vec[1][0] * vec[2][1] - vec[1][1] * vec[2][0]);
	if (det < 0.0) {
		for (int r = 0; r < 3; r++) {
			vec[r][0] = -vec[r][0];
		}
	}

	r_out = p_rep.gaussians[best];
	uint32_t wind_class = (p_rep.gaussians[p_members[0]].semantic & GS_SEMANTIC_CLASS_MASK) >> GS_SEMANTIC_CLASS_SHIFT;
	for (uint32_t m = 1; m < p_member_count; ++m) {
		const uint32_t candidate = (p_rep.gaussians[p_members[m]].semantic & GS_SEMANTIC_CLASS_MASK) >> GS_SEMANTIC_CLASS_SHIFT;
		if (class_weights[candidate] > class_weights[wind_class]) {
			wind_class = candidate;
		}
	}
	r_out.semantic = gaussian_pack_semantic(gaussian_semantic_region(r_out.semantic),
			uint8_t(std::floor(wind_sum / weight_sum + 0.5)), semantic_valid) | (wind_class << GS_SEMANTIC_CLASS_SHIFT);
	r_out.position = Vector3(real_t(mean[0]), real_t(mean[1]), real_t(mean[2]));
	r_out.scale = Vector3(real_t(std::sqrt(lam[0])), real_t(std::sqrt(lam[1])), real_t(std::sqrt(lam[2])));
	r_out.rotation = matrix_to_quat(vec);
	r_out.opacity = float(alpha);
	r_out.sh_dc = Color(float(dc[0] / weight_sum), float(dc[1] / weight_sum), float(dc[2] / weight_sum), float(dc[3] / weight_sum));
	for (int k = 0; k < 3; k++) {
		r_out.sh_1[k] = Vector3(real_t(sh1[k][0] / weight_sum), real_t(sh1[k][1] / weight_sum), real_t(sh1[k][2] / weight_sum));
	}
	if (p_out_sh && sh_count > 0u) {
		for (uint32_t c = 0; c < sh_count; c++) {
			p_out_sh[c] = Vector3(real_t(sh_acc[c * 3u + 0u] / weight_sum), real_t(sh_acc[c * 3u + 1u] / weight_sum),
					real_t(sh_acc[c * 3u + 2u] / weight_sum));
		}
	}

	if (r_moments) {
		r_moments->weight_sum = weight_sum;
		for (int k = 0; k < 3; k++) {
			r_moments->mean[k] = mean[k];
		}
		for (int k = 0; k < 6; k++) {
			r_moments->covariance[k] = cov[k];
		}
		r_moments->alpha_mass = alpha_mass;
		r_moments->capacity = capacity;
		r_moments->inflation = k_inflate;
		r_moments->alpha = alpha;
	}
}

void merge_cell_sat(const SplatSpan &p_rep, const uint32_t *p_members, uint32_t p_member_count,
		Gaussian &r_out, Vector3 *p_out_sh, CellMergeMoments *r_moments) {
	merge_cell(p_rep, p_members, p_member_count, LayerMerge::NONE, r_out, p_out_sh, r_moments);
}

uint32_t merged_count_at_eps(const SplatSpan &p_rep, const Vector3 &p_origin, double p_eps, MergeScratch &r_scratch,
		Error *r_code) {
	if (r_code) {
		*r_code = OK;
	}
	ERR_FAIL_COND_V(!(p_eps > 0.0), UINT32_MAX);
	const Error bucketed = bucket_cells(p_rep, p_origin, p_eps, r_scratch);
	if (bucketed != OK) {
		if (r_code) {
			*r_code = bucketed;
		}
		return UINT32_MAX;
	}
	const LocalVector<MergeCellEntry> &entries = r_scratch.entries;
	uint32_t count = 0u;
	for (uint32_t i = 0; i < p_rep.count; i++) {
		count += r_scratch.pass_through[i];
	}
	for (uint32_t i = 0; i < entries.size(); i++) {
		if (i == 0u || !entries[i].same_cell(entries[i - 1u])) {
			count++;
		}
	}
	return count;
}

#ifdef TESTS_ENABLED
// #1972. A deliberately narrow first fit: one regular sheet, aligned with a lattice
// plane. A connected cluster alone might be an isolated patch. Require touching
// samples in all four adjacent cells of the same plane and region as well.
static void fit_coverage_sheet(const SplatSpan &p_rep, const LocalVector<MergeCellEntry> &p_entries,
		uint32_t p_begin, uint32_t p_end, Gaussian &r_out) {
	const uint32_t n = p_end - p_begin;
	if (n < 4 || n > 9) { return; }
	const MergeCellEntry &cell = p_entries[p_begin];
	const Gaussian &first = p_rep.gaussians[cell.index];
	if (first.opacity < 0.5f || first.opacity > kMaxMergedAlpha) { return; }
	double cov[6];
	splat_covariance(first, cov);
	const double diagonal[] = { cov[0], cov[3], cov[5] };
	int normal = 0;
	for (int k = 1; k < 3; ++k) {
		if (diagonal[k] < diagonal[normal]) { normal = k; }
	}
	const int u = (normal + 1) % 3, v = (normal + 2) % 3;
	const double s2 = diagonal[u], h2 = diagonal[normal];
	if (!(s2 > kMinEigen && h2 >= 0.01 * s2 && h2 <= 0.16 * s2) ||
			std::abs(diagonal[v] - s2) > 1e-5 * s2 ||
			std::abs(cov[1]) + std::abs(cov[2]) + std::abs(cov[4]) > 1e-5 * s2) { return; }

	auto matches = [&](const Gaussian &g) {
		if (g.opacity != first.opacity || g.semantic != first.semantic ||
				std::abs(double(g.position[normal]) - first.position[normal]) > 0.01 * std::sqrt(h2)) { return false; }
		double other[6];
		splat_covariance(g, other);
		for (int k = 0; k < 6; ++k) {
			if (std::abs(other[k] - cov[k]) > 1e-5 * h2) { return false; }
		}
		return true;
	};
	auto member = [&](uint32_t i) -> const Gaussian & { return p_rep.gaussians[p_entries[p_begin + i].index]; };
	auto touches = [&](const Gaussian &a, const Gaussian &b) {
		const double x = double(a.position[u]) - b.position[u], y = double(a.position[v]) - b.position[v];
		return x * x + y * y <= 4.0 * s2; // equal-sigma pair overlap >= exp(-1)
	};
	uint32_t links[9] = {};
	double xx = 0.0, xy = 0.0, yy = 0.0;
	for (uint32_t i = 0; i < n; ++i) {
		const Gaussian &g = member(i);
		if (!matches(g)) { return; }
		const double x = double(g.position[u]) - r_out.position[u], y = double(g.position[v]) - r_out.position[v];
		xx += x * x;
		xy += x * y;
		yy += y * y;
		for (uint32_t j = 0; j < i; ++j) {
			if (touches(g, member(j))) {
				links[i] |= 1u << j;
				links[j] |= 1u << i;
			}
		}
	}
	// Reject lines, coincident piles and disconnected sub-clusters.
	if (xx * yy - xy * xy < 0.0625 * n * n * s2 * s2) { return; }
	uint32_t reached = 1u;
	for (uint32_t pass = 0; pass < n; ++pass) {
		const uint32_t previous = reached;
		for (uint32_t i = 0; i < n; ++i) {
			if (reached & (1u << i)) { reached |= links[i]; }
		}
		if (reached == previous) { break; }
	}
	if (reached != (1u << n) - 1u) { return; }

	const MergeCellEntry *end = p_entries.ptr() + p_entries.size();
	for (int axis = 0; axis < 3; ++axis) {
		if (axis == normal) { continue; }
		const uint64_t step = uint64_t(1) << ((2 - axis) * kCellCoordBits);
		const uint64_t coord = (cell.key / step) & (kCellCoordLimit - 1);
		if (coord == 0 || coord == kCellCoordLimit - 1) { return; }
		for (int side = 0; side < 2; ++side) {
			MergeCellEntry adjacent = cell;
			adjacent.key = side ? cell.key + step : cell.key - step;
			adjacent.index = 0;
			const MergeCellEntry *it = std::lower_bound(p_entries.ptr(), end, adjacent);
			bool contact = false;
			uint32_t count = 0;
			for (; it != end && it->same_cell(adjacent); ++it) {
				const Gaussian &g = p_rep.gaussians[it->index];
				if (++count > 9 || !matches(g)) { return; }
				for (uint32_t i = 0; i < n && !contact; ++i) { contact = touches(g, member(i)); }
			}
			if (!contact) { return; }
		}
	}

	// For identical members and a common projection J, sqrt(det(J (n C) J^T))
	// equals n times the original projected area, even at grazing angles. Keep
	// the SAT centre, colour and SH. Never iterate this fit over proxies.
	r_out.rotation = first.rotation;
	r_out.scale = first.scale * real_t(std::sqrt(double(n)));
	r_out.opacity = first.opacity;
}
#endif

static Error merge_bucketed(const SplatSpan &p_rep, MergeScratch &r_scratch, SplatList &r_out, bool p_fit_sheet = false) {
#ifndef TESTS_ENABLED
	(void)p_fit_sheet;
#endif
	r_out.clear();
	r_out.sh_high_order_count = p_rep.sh_high_order_count;
	const LocalVector<MergeCellEntry> &entries = r_scratch.entries;
	const uint32_t sh_count = p_rep.sh_high_order_count;

	uint32_t cell_count = 0u;
	for (uint32_t i = 0; i < entries.size(); i++) {
		if (i == 0u || !entries[i].same_cell(entries[i - 1u])) {
			cell_count++;
		}
	}
	uint32_t pass_count = 0u;
	for (uint32_t i = 0; i < p_rep.count; i++) {
		pass_count += r_scratch.pass_through[i];
	}
	if (!fallible_resize(r_out.gaussians, uint64_t(pass_count) + cell_count, "gs_hlod::merge_at_eps merged_gaussians") ||
			(sh_count > 0u && !fallible_resize(r_out.sh_high_order, (uint64_t(pass_count) + cell_count) * sh_count,
									   "gs_hlod::merge_at_eps merged_sh_high_order"))) {
		r_out.clear();
		return ERR_OUT_OF_MEMORY;
	}

	uint32_t w = 0u;
	for (uint32_t i = 0; i < p_rep.count; i++) {
		if (!r_scratch.pass_through[i]) {
			continue;
		}
		r_out.gaussians[w] = p_rep.gaussians[i];
		if (sh_count > 0u) {
			memcpy(r_out.sh_high_order.ptr() + uint64_t(w) * sh_count, p_rep.sh_high_order + uint64_t(i) * sh_count,
					sizeof(Vector3) * sh_count);
		}
		w++;
	}
	if (entries.is_empty()) {
		return OK; // All payload and SH entries have already been copied unchanged.
	}
	LocalVector<uint32_t> &members = r_scratch.members;
	uint32_t run_start = 0u;
	for (uint32_t i = 1; i <= entries.size(); i++) {
		if (i < entries.size() && entries[i].same_cell(entries[run_start])) {
			continue;
		}
		if (!fallible_resize(members, i - run_start, "gs_hlod::merge_at_eps members")) {
			r_out.clear();
			return ERR_OUT_OF_MEMORY;
		}
		LayerMerge layer = entries[run_start].layer ? LayerMerge::REPEATED : LayerMerge::NONE;
		for (uint32_t m = run_start; m < i; m++) {
			members[m - run_start] = entries[m].index;
			if (entries[m].layer == 1) {
				layer = LayerMerge::FIRST;
			}
		}
		merge_cell(p_rep, members.ptr(), members.size(), layer, r_out.gaussians[w],
				sh_count > 0u ? r_out.sh_high_order.ptr() + uint64_t(w) * sh_count : nullptr, nullptr);
#ifdef TESTS_ENABLED
		if (p_fit_sheet) { fit_coverage_sheet(p_rep, entries, run_start, i, r_out.gaussians[w]); }
#endif
		w++;
		run_start = i;
	}
	return OK;
}

Error merge_at_eps(const SplatSpan &p_rep, const Vector3 &p_origin, double p_eps, MergeScratch &r_scratch, SplatList &r_out) {
	r_out.clear();
	r_out.sh_high_order_count = p_rep.sh_high_order_count;
	ERR_FAIL_COND_V(!(p_eps > 0.0), ERR_INVALID_PARAMETER);
	const Error bucketed = bucket_cells(p_rep, p_origin, p_eps, r_scratch);
	if (bucketed == ERR_OUT_OF_MEMORY) {
		return ERR_OUT_OF_MEMORY;
	}
	ERR_FAIL_COND_V_MSG(bucketed != OK, bucketed, "HLOD merge cell size is too small for the content extent.");
	return merge_bucketed(p_rep, r_scratch, r_out);
}

bool bake_interior_node(const SplatSpan *p_children, uint32_t p_child_count,
		const Vector3 &p_grid_origin, double p_cell_edge, double p_max_child_error,
		const InteriorBakeParams &p_params, InteriorBakeScratch &r_scratch, InteriorBakeResult &r_result,
		String *r_error, Error *r_code) {
	const uint64_t t_start = OS::get_singleton()->get_ticks_usec();
	auto out_of_memory = [&](const char *p_what) {
		if (r_error) {
			*r_error = vformat("HLOD merge cannot allocate %s.", String(p_what));
		}
		if (r_code) {
			*r_code = ERR_OUT_OF_MEMORY;
		}
		return false;
	};
	ERR_FAIL_COND_V(p_child_count == 0u, false);
	const uint32_t sh_count = p_children[0].sh_high_order_count;

	SplatList &rep = r_scratch.reference;
	rep.clear();
	rep.sh_high_order_count = sh_count;
	for (uint32_t c = 0; c < p_child_count; c++) {
		ERR_FAIL_COND_V(p_children[c].sh_high_order_count != sh_count, false);
		const Error appended = rep.append(p_children[c], 0u, p_children[c].count,
				"gs_hlod::bake_interior_node reference_gaussians", "gs_hlod::bake_interior_node reference_sh_high_order");
		if (appended == ERR_OUT_OF_MEMORY) {
			return out_of_memory("the merge reference");
		}
		ERR_FAIL_COND_V(appended != OK, false);
	}
	const SplatSpan rep_span = rep.span();
	ERR_FAIL_COND_V(rep_span.count == 0u, false);

	// eps search (ADR §6.3): start at cell edge / 64 and at least twice the children's eps, grow
	// by 1.25 until the merge is at most a quarter of the children and at most 16,384 splats.
	double eps = MAX(p_cell_edge / double(MAX(1u, p_params.merge_grid)), 2.0 * p_max_child_error);
	if (!(eps > 0.0)) {
		// Degenerate cell with leaf children (only reachable with a zero cell edge, which the tree
		// never produces): start from a tiny cell and let the search grow it.
		eps = 1e-9;
	}
	const uint32_t target = uint32_t(MIN<uint64_t>(p_params.node_max_splats,
			MAX<uint64_t>(1u, uint64_t(std::ceil(double(rep_span.count) / p_params.reduction)))));
	// The reduction target and node/record budgets remain frozen. If region/DC
	// purity makes that target impossible, refuse explicitly instead of looping
	// through ever larger cells or mixing labels to meet it.
	uint8_t region_encodings[65536] = {};
	uint32_t region_floor = 0;
	for (uint32_t i = 0; i < rep_span.count; ++i) {
		const Gaussian &g = rep_span.gaussians[i];
		const uint16_t region = gaussian_semantic_region(g.semantic);
		const uint8_t encoding = gaussian_get_dc_encoding(g.render_meta) == GAUSSIAN_DC_ENCODING_LINEAR_RGB ? 2 : 1;
		if ((region_encodings[region] & encoding) == 0) { region_encodings[region] |= encoding; ++region_floor; }
	}
	if (region_floor > target) {
		if (r_error) {
			// Say what was refused and what to do: the target is a quarter of the node's splats (capped at
			// node_max_splats), so a node needs at most one region/DC-encoding group per four splats. Since #1741 a
			// node beside an overfull one can be as small as a quarter leaf plus one splat (4,097 at the default leaf),
			// split once into leaves in at least two octants; a compact cluster in one octant stays a leaf (#1837).
			*r_error = vformat("hlod_region_encoding_merge_target_exceeded: the node's %d splats hold %d distinct "
					"semantic region / DC encoding groups, but its frozen reduction target allows at most %d. Use fewer "
					"distinct regions (or one DC encoding) in this part of the world: at most one group per %d splats.",
					rep_span.count, region_floor, target, int(std::ceil(p_params.reduction)));
		}
		if (r_code) { *r_code = ERR_INVALID_DATA; }
		return false;
	}
	uint32_t steps = 0u;
	while (true) {
		Error count_code = OK;
		const uint32_t count = merged_count_at_eps(rep_span, p_grid_origin, eps, r_scratch.merge, &count_code);
		if (count_code == ERR_OUT_OF_MEMORY) {
			return out_of_memory("the merge cell scratch");
		}
		if (count <= target) {
			break;
		}
		if (++steps > p_params.max_eps_steps || !std::isfinite(eps * p_params.eps_growth)) {
			if (r_error) {
				*r_error = vformat("HLOD merge did not reach %d splats from %d within %d cell-size steps.",
						target, rep_span.count, p_params.max_eps_steps);
			}
			if (r_code) {
				*r_code = ERR_INVALID_DATA;
			}
			return false;
		}
		eps *= p_params.eps_growth;
	}
	// The successful count already built the exact buckets at this eps.
	LayerGrid grid{ rep_span, p_grid_origin, r_scratch.merge.cells };
	r_result.used_layer_merge = p_params.preserve_layers &&
			grid.split(r_scratch.merge.entries, eps, target, p_children, p_child_count, p_params.interior_children);
#ifdef TESTS_ENABLED
	// A successful LayerGrid split renumbers keys. Neighbour lookups only apply to the original spatial keys.
	const bool fit_sheet = p_params.coverage_candidate && !p_params.interior_children && !r_result.used_layer_merge;
#else
	constexpr bool fit_sheet = false;
#endif
	const Error merged = merge_bucketed(rep_span, r_scratch.merge, r_scratch.merged, fit_sheet);
	if (merged == ERR_OUT_OF_MEMORY) {
		return out_of_memory("the merged candidate");
	}
	ERR_FAIL_COND_V(merged != OK, false);
	const uint64_t t_merged = OS::get_singleton()->get_ticks_usec();

	const SplatSpan merged_span = r_scratch.merged.span();
	if (!importance_order(merged_span, r_scratch.order)) {
		return out_of_memory("the importance order");
	}
	r_result.payload.clear();
	r_result.payload.sh_high_order_count = sh_count;
	if (!fallible_resize(r_result.payload.gaussians, merged_span.count, "gs_hlod::bake_interior_node payload_gaussians") ||
			(sh_count > 0u && !fallible_resize(r_result.payload.sh_high_order, uint64_t(merged_span.count) * sh_count,
									   "gs_hlod::bake_interior_node payload_sh_high_order"))) {
		r_result.payload.clear();
		return out_of_memory("the node payload");
	}
	for (uint32_t i = 0; i < merged_span.count; i++) {
		const uint32_t src = r_scratch.order[i];
		r_result.payload.gaussians[i] = merged_span.gaussians[src];
		if (sh_count > 0u) {
			memcpy(r_result.payload.sh_high_order.ptr() + uint64_t(i) * sh_count,
					merged_span.sh_high_order + uint64_t(src) * sh_count, sizeof(Vector3) * sh_count);
		}
	}
	const uint64_t t_end = OS::get_singleton()->get_ticks_usec();

	r_result.geometric_error = eps;
	r_result.eps_steps = steps;
	r_result.merge_usec = t_merged - t_start;
	r_result.order_usec = t_end - t_merged;
	r_result.region_keyed_interior_bytes = 0;
	r_result.single_region_interior_bytes = 0;
	if (p_params.measure_region_compression) {
		// Same concatenated children, frame, eps start and target. Only the region key differs.
		for (Gaussian &g : rep.gaussians) {
			g.semantic &= ~GS_SEMANTIC_REGION_MASK;
		}
		InteriorBakeParams reference_params = p_params;
		reference_params.measure_region_compression = false;
		InteriorBakeScratch reference_scratch;
		InteriorBakeResult reference_result;
		SplatSpan children[kMaxChildren];
		const uint32_t count = p_child_count <= kMaxChildren ? p_child_count : 1;
		uint32_t offset = 0;
		for (uint32_t c = 0; c < count; ++c) {
			children[c] = rep.span();
			children[c].gaussians += offset;
			if (sh_count > 0) {
				children[c].sh_high_order += uint64_t(offset) * sh_count;
			}
			children[c].count = count == 1 ? rep.size() : p_children[c].count;
			offset += children[c].count;
		}
		if (!bake_interior_node(children, count, p_grid_origin, p_cell_edge, p_max_child_error,
				reference_params, reference_scratch, reference_result, r_error, r_code)) {
			return false;
		}
		const uint64_t stride = sizeof(Gaussian) + uint64_t(sh_count) * sizeof(Vector3);
		r_result.region_keyed_interior_bytes = uint64_t(r_result.payload.size()) * stride;
		r_result.single_region_interior_bytes = uint64_t(reference_result.payload.size()) * stride;
	}
	return true;
}

} // namespace gs_hlod
