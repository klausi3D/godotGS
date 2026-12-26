#include "gs_world_transform_bake.h"

#include "../io/gaussian_splat_world_io.h"
#include "../io/gs_atomic_file_writer.h"
#include "../io/gs_world_rewrite.h"
#include "../logger/gs_logger.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/hlod_world_placement.h"
#include "gaussian_splat_hlod_job.h"
#include "gaussian_splat_hlod_runtime_data.h"
#include "gaussian_splat_hlod_tiled_internal.h" // node_bound()
#include "gaussian_splat_world.h"

#include "core/math/math_funcs.h"

#include <cmath>
#include <utility>

namespace gs_world_transform_bake {

namespace {

double dot3(const double p_a[3][3], int p_i, int p_j) { // two columns
	return p_a[0][p_i] * p_a[0][p_j] + p_a[1][p_i] * p_a[1][p_j] + p_a[2][p_i] * p_a[2][p_j];
}

// One-sided Jacobi: turns the columns of r_a into orthogonal ones by rotations from the right, r_a V = U diag(length).
// r_v collects V when given. Columns that are orthogonal already are not touched, so a rigid transform keeps its axes.
void orthogonalise_columns(double r_a[3][3], double r_v[3][3]) {
	for (int sweep = 0; sweep < 30; ++sweep) {
		bool rotated = false;
		for (int i = 0; i < 2; ++i) {
			for (int j = i + 1; j < 3; ++j) {
				const double a = dot3(r_a, i, i), b = dot3(r_a, j, j), g = dot3(r_a, i, j);
				if (!(std::abs(g) > 1.0e-12 * std::sqrt(a * b))) {
					continue;
				}
				rotated = true;
				const double zeta = (b - a) / (2.0 * g);
				const double t = (zeta >= 0.0 ? 1.0 : -1.0) / (std::abs(zeta) + std::sqrt(1.0 + zeta * zeta));
				const double c = 1.0 / std::sqrt(1.0 + t * t), s = c * t;
				for (int r = 0; r < 3; ++r) {
					const double x = r_a[r][i], y = r_a[r][j];
					r_a[r][i] = c * x - s * y;
					r_a[r][j] = s * x + c * y;
					if (r_v) {
						const double vx = r_v[r][i], vy = r_v[r][j];
						r_v[r][i] = c * vx - s * vy;
						r_v[r][j] = s * vx + c * vy;
					}
				}
			}
		}
		if (!rotated) {
			return;
		}
	}
}

double determinant(const double p_m[3][3]) {
	return p_m[0][0] * (p_m[1][1] * p_m[2][2] - p_m[1][2] * p_m[2][1]) - p_m[0][1] * (p_m[1][0] * p_m[2][2] - p_m[1][2] * p_m[2][0]) +
			p_m[0][2] * (p_m[1][0] * p_m[2][1] - p_m[1][1] * p_m[2][0]);
}

void cross_columns(double r_u[3][3], int p_a, int p_b, int p_out) {
	for (int r = 0; r < 3; ++r) {
		const int s = (r + 1) % 3, t = (r + 2) % 3;
		r_u[r][p_out] = r_u[s][p_a] * r_u[t][p_b] - r_u[t][p_a] * r_u[s][p_b];
	}
}

// Column lengths of r_a into r_length, unit columns with determinant +1 into r_u. A column of length 0 (a flat splat) gets
// the direction the others leave.
void unit_columns(const double p_a[3][3], double r_u[3][3], double r_length[3]) {
	double largest = 0.0;
	for (int i = 0; i < 3; ++i) {
		r_length[i] = std::sqrt(dot3(p_a, i, i));
		largest = MAX(largest, r_length[i]);
	}
	int order[3] = { 0, 1, 2 }; // longest first
	if (r_length[order[1]] > r_length[order[0]]) { std::swap(order[0], order[1]); }
	if (r_length[order[2]] > r_length[order[0]]) { std::swap(order[0], order[2]); }
	if (r_length[order[2]] > r_length[order[1]]) { std::swap(order[1], order[2]); }
	const double tiny = largest * 1.0e-12;
	for (int k = 0; k < 3; ++k) {
		const int i = order[k];
		if (r_length[i] > tiny) {
			for (int r = 0; r < 3; ++r) { r_u[r][i] = p_a[r][i] / r_length[i]; }
		} else if (k == 0) {
			for (int r = 0; r < 3; ++r) { r_u[r][i] = r == i ? 1.0 : 0.0; } // a point: any axes
		} else if (k == 1) {
			// Any direction orthogonal to the longest axis: its cross product with the coordinate axis it is farthest from.
			int axis = 0;
			for (int r = 1; r < 3; ++r) {
				if (std::abs(r_u[r][order[0]]) < std::abs(r_u[axis][order[0]])) { axis = r; }
			}
			for (int r = 0; r < 3; ++r) { r_u[r][order[2]] = r == axis ? 1.0 : 0.0; }
			cross_columns(r_u, order[0], order[2], i);
			const double length = std::sqrt(dot3(r_u, i, i));
			for (int r = 0; r < 3; ++r) { r_u[r][i] /= length; }
		} else {
			cross_columns(r_u, order[0], order[1], i);
		}
	}
	if (determinant(r_u) < 0.0) { // the sign of an axis does not change the splat
		for (int r = 0; r < 3; ++r) { r_u[r][order[2]] = -r_u[r][order[2]]; }
	}
}

Vector3 mul(const double p_m[3][3], const Vector3 &p_v) {
	const double x = p_v.x, y = p_v.y, z = p_v.z;
	return Vector3(real_t(p_m[0][0] * x + p_m[0][1] * y + p_m[0][2] * z), real_t(p_m[1][0] * x + p_m[1][1] * y + p_m[1][2] * z),
			real_t(p_m[2][0] * x + p_m[2][1] * y + p_m[2][2] * z));
}

// The unit quaternion of a rotation matrix, in double (Shepperd's method).
Quaternion quaternion_of(const double p_u[3][3]) {
	const double trace = p_u[0][0] + p_u[1][1] + p_u[2][2];
	double q[4]; // x y z w
	if (trace > 0.0) {
		const double s = 2.0 * std::sqrt(trace + 1.0);
		q[3] = 0.25 * s;
		q[0] = (p_u[2][1] - p_u[1][2]) / s;
		q[1] = (p_u[0][2] - p_u[2][0]) / s;
		q[2] = (p_u[1][0] - p_u[0][1]) / s;
	} else {
		const int i = p_u[0][0] >= p_u[1][1] ? (p_u[0][0] >= p_u[2][2] ? 0 : 2) : (p_u[1][1] >= p_u[2][2] ? 1 : 2);
		const int j = (i + 1) % 3, k = (i + 2) % 3;
		const double s = 2.0 * std::sqrt(MAX(0.0, 1.0 + p_u[i][i] - p_u[j][j] - p_u[k][k]));
		q[i] = 0.25 * s;
		q[3] = (p_u[k][j] - p_u[j][k]) / s;
		q[j] = (p_u[j][i] + p_u[i][j]) / s;
		q[k] = (p_u[k][i] + p_u[i][k]) / s;
	}
	const double length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
	return Quaternion(real_t(q[0] / length), real_t(q[1] / length), real_t(q[2] / length), real_t(q[3] / length));
}

// Row-major matrix of a quaternion that may be off unit length (the renderers normalise it).
bool matrix_of(const Quaternion &p_q, double r_m[3][3]) {
	double x = p_q.x, y = p_q.y, z = p_q.z, w = p_q.w;
	const double length = std::sqrt(x * x + y * y + z * z + w * w);
	if (!(length > 0.0) || !std::isfinite(length)) {
		return false;
	}
	x /= length;
	y /= length;
	z /= length;
	w /= length;
	r_m[0][0] = 1.0 - 2.0 * (y * y + z * z);
	r_m[0][1] = 2.0 * (x * y - w * z);
	r_m[0][2] = 2.0 * (x * z + w * y);
	r_m[1][0] = 2.0 * (x * y + w * z);
	r_m[1][1] = 1.0 - 2.0 * (x * x + z * z);
	r_m[1][2] = 2.0 * (y * z - w * x);
	r_m[2][0] = 2.0 * (x * z - w * y);
	r_m[2][1] = 2.0 * (y * z + w * x);
	r_m[2][2] = 1.0 - 2.0 * (x * x + y * y);
	return true;
}

// The world's metadata after the transform. Island files keep their own splats: only their placement moves. A relative
// island path is relative to the source file, so it is resolved here, before the world moves to another file.
Dictionary transformed_metadata(const Ref<GaussianSplatWorld> &p_source, const Transform3D &p_transform) {
	Dictionary metadata = p_source->get_metadata().duplicate(true);
	const Variant islands_value = metadata.get("islands", Variant());
	if (islands_value.get_type() != Variant::ARRAY) {
		return metadata;
	}
	Array islands = islands_value;
	for (int i = 0; i < islands.size(); ++i) {
		if (islands[i].get_type() != Variant::DICTIONARY) {
			continue; // GaussianSplatWorld3D reports a malformed entry by itself.
		}
		Dictionary island = islands[i];
		const Variant rest_value = island.get("rest_transform", Variant());
		if (rest_value.get_type() == Variant::ARRAY && Array(rest_value).size() == 12) {
			const Array rest = rest_value;
			Transform3D placement;
			for (int k = 0; k < 9; ++k) { placement.basis[k / 3][k % 3] = double(rest[k]); }
			for (int k = 0; k < 3; ++k) { placement.origin[k] = double(rest[9 + k]); }
			placement = p_transform * placement;
			Array moved;
			for (int k = 0; k < 9; ++k) { moved.push_back(double(placement.basis[k / 3][k % 3])); }
			for (int k = 0; k < 3; ++k) { moved.push_back(double(placement.origin[k])); }
			island["rest_transform"] = moved;
		}
		const String path = String(island.get("asset_path", String())).replace("\\", "/");
		if (!path.is_empty() && !path.is_absolute_path() && !p_source->get_path().is_empty()) {
			island["asset_path"] = p_source->get_path().get_base_dir().path_join(path).simplify_path();
		}
		islands[i] = island;
	}
	metadata["islands"] = islands;
	return metadata;
}

} // namespace

bool make_map(const Transform3D &p_transform, Map &r_map, String &r_reason) {
	if (!p_transform.is_finite()) {
		r_reason = "the transform is not finite";
		return false;
	}
	double u[3][3], v[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
	for (int r = 0; r < 3; ++r) {
		r_map.origin[r] = p_transform.origin[r];
		for (int c = 0; c < 3; ++c) { r_map.m[r][c] = u[r][c] = p_transform.basis[r][c]; }
	}
	orthogonalise_columns(u, v);
	double stretch[3];
	for (int i = 0; i < 3; ++i) { stretch[i] = std::sqrt(dot3(u, i, i)); }
	const double largest = MAX(stretch[0], MAX(stretch[1], stretch[2])), smallest = MIN(stretch[0], MIN(stretch[1], stretch[2]));
	if (!(smallest > 1.0e-6 * largest) || !(smallest > 1.0e-12) || !std::isfinite(largest)) {
		r_reason = "the transform scales at least one axis to zero, which would flatten the world";
		return false;
	}
	double q[3][3];
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c) {
			q[r][c] = 0.0;
			r_map.normal[r][c] = 0.0;
			for (int k = 0; k < 3; ++k) {
				q[r][c] += u[r][k] / stretch[k] * v[c][k]; // U V^T
				r_map.normal[r][c] += u[r][k] / (stretch[k] * stretch[k]) * smallest * v[c][k]; // U diag(1/stretch) V^T
			}
		}
	}
	if (!GaussianSHRotation::make_orthogonal(q, r_map.sh)) {
		r_reason = "the rotation of the transform cannot be separated from its scale";
		return false;
	}
	return true;
}

bool apply(const Map &p_map, Gaussian &r_gaussian, Vector3 *r_sh_high_order, uint32_t p_first_count, uint32_t p_high_count) {
	Gaussian &g = r_gaussian;
	const double p[3] = { g.position.x, g.position.y, g.position.z };
	for (int a = 0; a < 3; ++a) {
		g.position[a] = real_t(p_map.m[a][0] * p[0] + p_map.m[a][1] * p[1] + p_map.m[a][2] * p[2] + p_map.origin[a]);
	}
	double rotation[3][3];
	if (matrix_of(g.rotation, rotation) && g.scale.is_finite()) { // the renderer rejects any other splat by itself
		double factor[3][3], axes[3][3], length[3];
		for (int r = 0; r < 3; ++r) {
			for (int c = 0; c < 3; ++c) {
				factor[r][c] = (p_map.m[r][0] * rotation[0][c] + p_map.m[r][1] * rotation[1][c] + p_map.m[r][2] * rotation[2][c]) *
						std::abs(double(g.scale[c]));
			}
		}
		orthogonalise_columns(factor, nullptr);
		unit_columns(factor, axes, length);
		g.scale = Vector3(real_t(length[0]), real_t(length[1]), real_t(length[2]));
		g.rotation = quaternion_of(axes);
	}
	if (!g.normal.is_zero_approx()) {
		g.normal = mul(p_map.normal, g.normal).normalized();
	}
	if (p_first_count == 0u && p_high_count == 0u) {
		return true;
	}
	const uint32_t terms = 1u + p_first_count + p_high_count;
	if (terms > uint32_t(GaussianSHRotation::MAX_TERMS)) {
		return false;
	}
	float block[GaussianSHRotation::MAX_TERMS * 3] = {};
	for (uint32_t k = 1; k < terms; ++k) {
		const Vector3 &term = k <= p_first_count ? g.sh_1[k - 1u] : r_sh_high_order[k - 1u - p_first_count];
		for (int c = 0; c < 3; ++c) { block[k * 3u + uint32_t(c)] = float(term[c]); }
	}
	if (!GaussianSHRotation::rotate_terms(p_map.sh, block, terms)) {
		return false;
	}
	for (uint32_t k = 1; k < terms; ++k) {
		Vector3 &term = k <= p_first_count ? g.sh_1[k - 1u] : r_sh_high_order[k - 1u - p_first_count];
		term = Vector3(block[k * 3u], block[k * 3u + 1u], block[k * 3u + 2u]);
	}
	return true;
}

namespace {

// What neither way of baking takes.
bool admit(const Ref<GaussianSplatWorld> &p_source, const Transform3D &p_transform, Map &r_map, String &r_reason) {
	r_reason = String();
	if (p_source.is_null() || p_source->get_splat_count() == 0u) {
		r_reason = "there is no world with splats to bake into";
		return false;
	}
	if (!make_map(p_transform, r_map, r_reason)) {
		return false;
	}
	const Ref<GaussianData> data = p_source->get_gaussian_data();
	if (data.is_valid() && (data->has_modifications() || data->get_animation_state_machine().is_valid())) {
		r_reason = "the world's splats are animated or edited at runtime";
		return false;
	}
	const Variant islands = p_source->get_metadata().get("islands", Variant());
	if (islands.get_type() == Variant::ARRAY && !Array(islands).is_empty() && !gs_hlod_world_placement::transform_supported(p_transform)) {
		r_reason = "the world has islands, which are objects of their own and cannot take a non-uniform scale, a shear or a reflection. "
				   "Apply the transform to the source data instead";
		return false;
	}
	return true;
}

// The metadata keys that the out-of-core builder does not forward (io/gs_auto_tree_source.cpp).
String metadata_lost_on_disk(const Dictionary &p_metadata) {
	PackedStringArray lost;
	for (const Variant &key : p_metadata.keys()) {
		const String name = key;
		if (name != "regions" && name != "islands" && name != "gs_ply_semantics") {
			lost.push_back(name);
		}
	}
	return String(", ").join(lost);
}

// The end of a refusal in memory.
String build_on_disk_instead(const Ref<GaussianSplatWorld> &p_source) {
	const String lost = metadata_lost_on_disk(p_source->get_metadata());
	return lost.is_empty() ? String("give a file path for the baked world: it is then built on the disk, without this limit")
						   : vformat("take its metadata keys %s out with GaussianSplatWorld.set_metadata() and give a file path for the baked world: it is then built on the disk, "
									 "without this limit, but these keys would be lost there",
									 lost);
}

String over_snapshot_limit(const Ref<GaussianSplatWorld> &p_source) {
	return vformat("its %d splats do not fit the HLOD route's limit of %d MiB for a world that is built in memory, which no setting raises. "
				   "Instead, %s",
			int64_t(p_source->get_splat_count()), int64_t(GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT >> 20), build_on_disk_instead(p_source));
}

// Whether bake() may start.
bool fits_in_memory(const Ref<GaussianSplatWorld> &p_source, uint64_t p_ram_budget_bytes, String &r_reason) {
	// Everything is held in memory. The bake's own reservation (gs_hlod::OfflineJob) is the largest part; beside it live the
	// splats read here and their copy in the new world.
	const uint64_t count = p_source->get_splat_count(), high = p_source->get_sh_high_order_count();
	const uint64_t payload = sizeof(Gaussian) + high * sizeof(Vector3);
	// The result is a world in memory, and the HLOD route takes one only up to a fixed size. What is certain to exceed that is
	// refused before the work; bake() asks the finished world again. The new tree is taken to be as large as the old one, if there is one.
	if (exceeds_snapshot_limit(p_source)) {
		r_reason = over_snapshot_limit(p_source);
		return false;
	}
	gs_hlod::OfflineJob job;
	job.input = count;
	job.nodes = gs_hlod::tiled_bake::node_bound(uint32_t(count));
	job.prepared = MIN(uint64_t(UINT32_MAX), count + (count + 2u) / 3u + job.nodes);
	job.scratch = job.output = uint64_t(1) << 62;
	job.metric.scratch_peak_bytes = 0;
	uint64_t needed = UINT64_MAX, load_peak = 0;
	if (job.reserve(count, high, 0u) && (!p_source->has_hlod_paged_source() || p_source->get_paged_materialize_peak_bytes(load_peak))) {
		needed = MAX(job.reserved + 2u * count * payload, load_peak + count * payload);
	}
	if (needed > p_ram_budget_bytes) {
		r_reason = vformat("%d splats need up to %d MiB of memory, and rendering/gaussian_splatting/lod/hlod_paged_materialize_ram_budget_mb allows %d MiB. Raise it, or %s",
				int64_t(count), int64_t(needed >> 20), int64_t(p_ram_budget_bytes >> 20), build_on_disk_instead(p_source));
		return false;
	}
	return true;
}

#ifdef TESTS_ENABLED
uint64_t in_memory_payload_bytes = IN_MEMORY_PAYLOAD_BYTES;
#else
constexpr uint64_t in_memory_payload_bytes = IN_MEMORY_PAYLOAD_BYTES;
#endif

} // namespace

bool bakes_in_memory(const Ref<GaussianSplatWorld> &p_source, uint64_t p_ram_budget_bytes) {
	if (p_source.is_null()) {
		return true; // bake() refuses it
	}
	const uint64_t payload = uint64_t(p_source->get_splat_count()) * (sizeof(Gaussian) + p_source->get_sh_high_order_count() * sizeof(Vector3));
	String reason;
	return (payload <= in_memory_payload_bytes || !metadata_lost_on_disk(p_source->get_metadata()).is_empty()) &&
			fits_in_memory(p_source, p_ram_budget_bytes, reason);
}

static bool publish(const String &p_finished, const String &p_path, String &r_reason) {
	if (FileAccess::exists(p_path)) { // it was not there when this began
		r_reason = vformat("'%s' was written by someone else meanwhile; choose a new file", p_path);
		return false;
	}
	if (_gs_atomic_rename_temp(p_finished, p_path) != OK) {
		r_reason = vformat("'%s' could not be written", p_path);
		return false;
	}
	return true;
}

bool save_new_file(const Ref<GaussianSplatWorld> &p_baked, const String &p_path, String &r_reason) {
	gs_world_rewrite::StagingDir staging;
	if (staging.create(p_path) != OK) {
		r_reason = vformat("no temporary directory could be made next to '%s'", p_path);
		return false;
	}
	const String package = staging.path.path_join("w.gsplatworld");
	if (p_baked->save_hlod_paged(package) != OK) {
		r_reason = vformat("'%s' could not be written, see the message above", p_path);
		return false;
	}
	return publish(package, p_path, r_reason);
}

Ref<GaussianSplatWorld> bake_to_file(const Ref<GaussianSplatWorld> &p_source, const Transform3D &p_transform, const String &p_path, String &r_reason, bool *r_try_other_way) {
	const auto other_way = [&](bool p_may_work) {
		if (r_try_other_way) {
			*r_try_other_way = p_may_work;
		}
	};
	other_way(false);
	const Ref<GaussianSplatWorld> none;
	Map map;
	if (!admit(p_source, p_transform, map, r_reason)) {
		return none;
	}
	Dictionary metadata = transformed_metadata(p_source, p_transform);
	if (p_source->get_gaussian_data().is_valid() && p_source->get_gaussian_data()->has_meta("gs_ply_semantics")) {
		metadata["gs_ply_semantics"] = p_source->get_gaussian_data()->get_meta("gs_ply_semantics");
	}
	if (gs_world_rewrite::has_island_marks(metadata)) {
		r_reason = "it marks splats as islands, which the bake would cut out into files of their own. Apply the transform to the source data instead";
		return none;
	}
	const String lost = metadata_lost_on_disk(metadata);
	if (!lost.is_empty()) {
		r_reason = vformat("the build on the disk would drop its metadata (%s). Take these keys out with GaussianSplatWorld.set_metadata() first", lost);
		return none;
	}

	const uint32_t first_count = p_source->get_sh_first_order_count(), high_count = p_source->get_sh_high_order_count();
	bool rotatable = true;
	gs_world_rewrite::Options options;
	options.metadata = metadata;
	options.transform = [&](Gaussian &r_gaussian, Vector3 *r_sh) {
		rotatable = apply(map, r_gaussian, r_sh, first_count, high_count);
		return rotatable;
	};
	gs_world_rewrite::StagingDir staging;
	if (staging.create(p_path) != OK) {
		r_reason = vformat("no temporary directory could be made next to '%s'", p_path);
		return none;
	}
	const String plain = staging.path.path_join("s.gsplatworld"), package = staging.path.path_join("w.gsplatworld");
	GS_LOG_INFO_DEFAULT(vformat("The transform is baked into %d splats on the disk. This can take minutes and cannot be cancelled.", int64_t(p_source->get_splat_count())));
	gs_world_rewrite::Report report;
	String reason;
	gs_world_rewrite::PackageReport built;
	Error error = gs_world_rewrite::write_plain(p_source, plain, options, report, reason);
	if (!rotatable) {
		r_reason = vformat("its splats have an incomplete spherical harmonics band (%d + %d terms), which cannot be rotated", int64_t(first_count), int64_t(high_count));
		return none;
	}
	if (error != OK) {
		r_reason = vformat("its splats could not be written to a temporary file (%s)", reason);
		other_way(error == ERR_FILE_CANT_WRITE); // no room. Not a source that changed: the bake in memory would not notice.
		return none;
	}
	const uint64_t splat_bytes = sizeof(Gaussian) + uint64_t(high_count) * sizeof(Vector3);
	error = gs_world_rewrite::build_package(plain, package, gs_world_rewrite::PackageOptions(), String("godotgs world transform bake").sha256_text(),
			gs_world_rewrite::build_limits(p_source->get_splat_count(), splat_bytes), built, reason);
	if (error != OK) {
		r_reason = vformat("its HLOD tree could not be built (error %d, %s)", int(error), reason);
		other_way(true);
		return none;
	}
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> world = loader.load(package, "", &error);
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	if (error != OK || world.is_null() || world->capture_hlod_runtime_snapshot(snapshot, reason) != OK) {
		r_reason = vformat("the HLOD route does not take the result (%s)", reason);
		return none;
	}
	snapshot.unref();
	world.unref();
	if (!publish(package, p_path, r_reason)) {
		return none;
	}
	if (report.repaired > 0u) {
		WARN_PRINT(vformat("%d splats have a normal, area or brush value that is not a finite number. '%s' has zero there, as the renderer takes it.", report.repaired, p_path));
	}
	if (report.dropped > 0u) {
		WARN_PRINT(vformat("%d of the %d splats are not finite numbers (index %s). They draw nothing and are left out of '%s'.", report.dropped, report.splats,
				report.dropped_text(), p_path));
	}
	world = loader.load(p_path, "", &error);
	if (world.is_null()) {
		r_reason = vformat("'%s' was written but does not load (error %d)", p_path, int(error));
	}
	return world;
}

#ifdef TESTS_ENABLED
void set_in_memory_payload_bytes_for_test(int64_t p_bytes) {
	in_memory_payload_bytes = p_bytes < 0 ? IN_MEMORY_PAYLOAD_BYTES : uint64_t(p_bytes);
}
#endif

Ref<GaussianSplatWorld> bake(const Ref<GaussianSplatWorld> &p_source, const Transform3D &p_transform, uint64_t p_ram_budget_bytes, String &r_reason, bool *r_try_other_way) {
	const auto other_way = [&](bool p_may_work) {
		if (r_try_other_way) {
			*r_try_other_way = p_may_work;
		}
	};
	other_way(false);
	Map map;
	if (!admit(p_source, p_transform, map, r_reason)) {
		return Ref<GaussianSplatWorld>();
	}
	if (!fits_in_memory(p_source, p_ram_budget_bytes, r_reason)) {
		other_way(true);
		return Ref<GaussianSplatWorld>();
	}
	Ref<GaussianData> data = p_source->get_gaussian_data();

	if (data.is_null()) {
		// A private copy shares the file source; loading its payload leaves p_source paged or streamed.
		Ref<GaussianSplatWorld> loaded;
		loaded.instantiate();
		String load_reason;
		Error error = loaded->copy_from(p_source);
		if (error == OK) {
			error = p_source->has_hlod_paged_source() ? loaded->materialize_paged_resident(p_ram_budget_bytes, load_reason)
													  : loaded->materialize_resident_gaussian_data();
		}
		data = loaded->get_gaussian_data();
		if (error != OK || data.is_null()) {
			r_reason = vformat("its splats could not be read (error %d %s)", int(error), load_reason);
			return Ref<GaussianSplatWorld>();
		}
	}
	LocalVector<Gaussian> gaussians;
	LocalVector<Vector3> sh;
	uint32_t first_count = 0, high_count = 0;
	if (!data->capture_chunk_snapshot(0, data->get_count(), gaussians, sh, first_count, high_count) || gaussians.is_empty()) {
		r_reason = "its splats could not be read";
		return Ref<GaussianSplatWorld>();
	}
	const bool mode_2d = data->get_2d_mode(), antialiased = data->get_antialiased();
	const bool semantic = data->has_meta("gs_ply_semantics");
	const Variant semantics = semantic ? Variant(data->get_meta("gs_ply_semantics")) : Variant();
	data.unref();

	Vector3 lo, hi;
	bool bounded = false;
	for (uint32_t i = 0; i < gaussians.size(); ++i) {
		Gaussian &g = gaussians[i];
		if (!apply(map, g, high_count ? sh.ptr() + uint64_t(i) * high_count : nullptr, first_count, high_count)) {
			r_reason = vformat("its splats have an incomplete spherical harmonics band (%d + %d terms), which cannot be rotated", int64_t(first_count), int64_t(high_count));
			return Ref<GaussianSplatWorld>();
		}
		double rotation[3][3];
		if (!g.position.is_finite() || !g.scale.is_finite() || !matrix_of(g.rotation, rotation)) {
			continue;
		}
		for (int a = 0; a < 3; ++a) { // three sigma along each axis
			const double x = rotation[a][0] * g.scale.x, y = rotation[a][1] * g.scale.y, z = rotation[a][2] * g.scale.z;
			const real_t reach = real_t(3.0 * std::sqrt(x * x + y * y + z * z));
			lo[a] = bounded ? MIN(lo[a], g.position[a] - reach) : g.position[a] - reach;
			hi[a] = bounded ? MAX(hi[a], g.position[a] + reach) : g.position[a] + reach;
		}
		bounded = true;
	}

	Ref<GaussianData> moved;
	moved.instantiate();
	moved->set_gaussian_payload(gaussians, sh, first_count, high_count, mode_2d, antialiased);
	if (semantic) {
		moved->set_meta("gs_ply_semantics", semantics);
	}
	gaussians.reset();
	sh.reset();
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(moved);
	world->set_metadata(transformed_metadata(p_source, p_transform));
	if (bounded && lo.is_finite() && hi.is_finite()) {
		world->set_bounds(AABB(lo, hi - lo));
	}
	moved.unref();
	const Error error = world->bake_hlod();
	if (error != OK || !world->has_hlod_tree()) {
		r_reason = vformat("its HLOD tree could not be built (error %d, see the message above)", int(error));
		other_way(true);
		return Ref<GaussianSplatWorld>();
	}
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	String snapshot_reason;
	if (world->capture_hlod_runtime_snapshot(snapshot, snapshot_reason) != OK) {
		if (snapshot_reason == "hlod_cpu_admission_limit" || snapshot_reason == "hlod_cpu_chunk_limit") {
			r_reason = over_snapshot_limit(p_source);
			other_way(true);
			return Ref<GaussianSplatWorld>();
		}
		r_reason = vformat("the HLOD route does not take the result (%s)", snapshot_reason);
		return Ref<GaussianSplatWorld>();
	}
	return world;
}

bool exceeds_snapshot_limit(const Ref<GaussianSplatWorld> &p_world) {
	const uint64_t count = p_world->get_splat_count(), high = p_world->get_sh_high_order_count();
	// The largest charges of the capture, each rounded up as there (the allocator rounds to powers of two), and one node.
	const uint64_t interior = p_world->get_hlod_tree().interior_splat_count, total = count + interior;
	const uint64_t charges[][2] = {
		{ count, sizeof(Gaussian) }, { count * high, sizeof(Vector3) }, // the world
		{ total, sizeof(Gaussian) }, { total * high, sizeof(Vector3) }, // the snapshot
		{ interior, sizeof(Gaussian) }, { interior * high, sizeof(Vector3) },
		{ total, 2u * MAX(sizeof(PackedGaussian), sizeof(PackedGaussianQuantized)) },
		{ 1u, sizeof(GaussianSplatHlodRuntimeData::Node) },
	};
	uint64_t sum = 0;
	for (const uint64_t(&charge)[2] : charges) {
		uint64_t bytes = 0;
		if (!gs_hlod_runtime::allocation_bytes(charge[0], charge[1], bytes) || bytes > GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT - sum) {
			return true;
		}
		sum += bytes;
	}
	return false;
}

} // namespace gs_world_transform_bake
