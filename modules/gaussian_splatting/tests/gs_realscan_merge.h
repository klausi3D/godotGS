#pragma once

// Streaming merge of plain GSQ worlds, and its verification (#1549, #1471). Test-side code, no
// doctest assertions: the local tool case in test_realscan_world_tool.h runs it on real tiles,
// test_realscan_merge.h and test_hlod_present_target_gpu.cpp run it on synthetic tiles.
//
// merge(): several plain v3 GSQ worlds (each one tile, e.g. one scan the compose tool case
// levelled, placed and cropped) -> one plain v3 GSQ world, one input chunk at a time. Each input
// is emitted once per copy; a copy turns the tile about +Y around the centre of its header bounds
// and moves it by an offset (SH bands rotated with GaussianSHRotation). The output can be baked
// out of core with GaussianSplatHlodAutoTree::build().
//
// verify(): re-reads every input and the output and compares them splat by splat.
//   The merge decodes GSQ pages and the writer encodes them again, so the output is NOT
//   bit-identical to the input: every page is quantized afresh on its own ranges (D-12), and the
//   decoded floats move by up to half a step. A bit-exact comparison (the reefworld-check
//   prototype hashed the 144-byte Gaussian; it reported every tile as mismatched) cannot tell
//   that from a wrong merge. verify() instead pairs each output splat with its expected splat
//   (the decoded input after the copy's transform, which is exactly what the writer was given)
//   and checks every attribute against 0.6 of the quantization step of the page it was encoded
//   in, the tolerance the writer's own W12 page check uses (gsq_page_builder.cpp,
//   _validate_page). Constants, semantic and equal normals must be bit-identical.
//   Pages: the writer cuts a chunk into pages of kWriterPageSplats consecutive splats in append
//   order when the chunk's page constants agree, and reorders only inside a page (Morton). So
//   page j of an output chunk holds exactly the splats [4096 j, 4096 (j + 1)) of the appended
//   chunk; verify() pairs inside that slice and derives the step from the slice's ranges. A
//   chunk whose page constants differ is refused (verify_heterogeneous_chunk), not guessed.
//   Fail closed: a count difference, an unpaired splat or one attribute past its tolerance makes
//   the status "mismatch"; only "within_tolerance" is a pass.

#include "../core/gaussian_sh_rotation.h"
#include "../core/gaussian_splat_hlod_auto_tree.h"
#include "../io/gs_auto_tree_source.h"
#include "../io/gs_world_writer.h"
#include "../io/gsq/gsq_codec.h"
#include "../io/gsq/gsq_page_builder.h"

#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/variant/dictionary.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace gs_realscan_merge {

struct Copy {
	float yaw_deg = 0.0f;
	Vector3 offset;
};

struct Input {
	String path;
	LocalVector<Copy> copies; // empty = one identity copy
};

struct Transform {
	Basis basis;
	Quaternion rotation;
	Vector3 pivot;
	Vector3 offset;
	GaussianSHRotation::Rotation sh;
	bool identity = true;
};

inline bool make_transform(const Copy &p_copy, const AABB &p_tile, Transform &r_out) {
	const float yaw = Math::deg_to_rad(p_copy.yaw_deg);
	r_out.rotation = Quaternion(Vector3(0, 1, 0), yaw);
	r_out.basis = Basis(r_out.rotation);
	r_out.pivot = p_tile.get_center();
	r_out.offset = p_copy.offset;
	r_out.identity = p_copy.yaw_deg == 0.0f && p_copy.offset == Vector3();
	double r[3][3];
	for (int i = 0; i < 3; ++i) {
		for (int j = 0; j < 3; ++j) {
			r[i][j] = double(r_out.basis.rows[i][j]);
		}
	}
	return GaussianSHRotation::make_rotation(r, r_out.sh);
}

inline bool apply_transform(const Transform &p_t, uint32_t p_first, uint32_t p_high, gs_hlod::TiledBakeChunk &r_chunk) {
	if (p_t.identity) {
		return true;
	}
	const uint32_t terms = 1 + p_first + p_high;
	float t[GaussianSHRotation::MAX_TERMS * 3];
	for (uint32_t s = 0; s < r_chunk.gaussians.size(); ++s) {
		Gaussian &g = r_chunk.gaussians[s];
		g.position = p_t.basis.xform(g.position - p_t.pivot) + p_t.pivot + p_t.offset;
		g.rotation = (p_t.rotation * g.rotation).normalized();
		g.normal = p_t.basis.xform(g.normal);
		if (terms <= 1) {
			continue;
		}
		Vector3 *h = p_high ? r_chunk.sh_high_order.ptr() + uint64_t(s) * p_high : nullptr;
		t[0] = g.sh_dc.r;
		t[1] = g.sh_dc.g;
		t[2] = g.sh_dc.b;
		for (uint32_t k = 0; k < p_first; ++k) {
			for (int c = 0; c < 3; ++c) {
				t[(1 + k) * 3 + c] = g.sh_1[k][c];
			}
		}
		for (uint32_t k = 0; k < p_high; ++k) {
			for (int c = 0; c < 3; ++c) {
				t[(1 + p_first + k) * 3 + c] = h[k][c];
			}
		}
		if (!GaussianSHRotation::rotate_terms(p_t.sh, t, terms)) {
			return false;
		}
		for (uint32_t k = 0; k < p_first; ++k) {
			g.sh_1[k] = Vector3(t[(1 + k) * 3 + 0], t[(1 + k) * 3 + 1], t[(1 + k) * 3 + 2]);
		}
		for (uint32_t k = 0; k < p_high; ++k) {
			h[k] = Vector3(t[(1 + p_first + k) * 3 + 0], t[(1 + p_first + k) * 3 + 1], t[(1 + p_first + k) * 3 + 2]);
		}
	}
	return true;
}

// Header pass: layout, counts and transformed bounds of every input copy.
struct Plan {
	struct Item {
		String path;
		uint32_t splats = 0;
		uint32_t chunks = 0;
		AABB bounds;
		LocalVector<Copy> copies;
	};
	LocalVector<Item> items;
	uint64_t splats = 0;
	uint64_t chunks = 0;
	uint32_t degree = 0;
	uint32_t first = 0;
	uint32_t high = 0;
	bool is_2d = false;
	AABB bounds;
};

inline Error make_plan(const LocalVector<Input> &p_inputs, Plan &r_plan, String &r_reason) {
	r_plan = Plan();
	if (p_inputs.is_empty()) {
		r_reason = "merge_no_inputs";
		return ERR_INVALID_PARAMETER;
	}
	bool have = false;
	for (const Input &in : p_inputs) {
		GsqAutoTreeSource src;
		String err;
		if (src.open(in.path, &err) != OK) {
			r_reason = vformat("merge_open: %s: %s", in.path, err);
			return ERR_CANT_OPEN;
		}
		// A tile's metadata (named regions, island manifests) refers to its own semantic ids and
		// bounds; the merged world has one metadata dictionary and no remapping exists. Refuse
		// rather than drop it silently.
		if (!src.get_metadata().is_empty()) {
			r_reason = vformat("merge_metadata_unsupported: %s carries world metadata (%s); merging it would drop it", in.path,
					Variant(src.get_metadata().keys()).stringify());
			return ERR_UNAVAILABLE;
		}
		const gs_hlod::TiledBakeSourceInfo info = src.get_info();
		if (!have) {
			r_plan.degree = src.get_sh_degree();
			r_plan.first = info.sh_first_order_count;
			r_plan.high = info.sh_high_order_count;
			r_plan.is_2d = src.is_2d();
		} else if (r_plan.degree != src.get_sh_degree() || r_plan.first != info.sh_first_order_count ||
				r_plan.high != info.sh_high_order_count || r_plan.is_2d != src.is_2d()) {
			r_reason = vformat("merge_sh_layout_differs: %s", in.path);
			return ERR_INVALID_DATA;
		}
		Plan::Item item;
		item.path = in.path;
		item.splats = info.splat_count;
		item.chunks = info.chunk_count;
		item.bounds = src.get_bounds();
		item.copies = in.copies;
		if (item.copies.is_empty()) {
			item.copies.push_back(Copy());
		}
		for (const Copy &c : item.copies) {
			Transform t;
			if (!make_transform(c, item.bounds, t)) {
				r_reason = vformat("merge_bad_copy_transform: %s", in.path);
				return ERR_INVALID_PARAMETER;
			}
			AABB b;
			for (int k = 0; k < 8; ++k) {
				const Vector3 p = t.basis.xform(item.bounds.get_endpoint(k) - t.pivot) + t.pivot + t.offset;
				if (k == 0) {
					b = AABB(p, Vector3());
				} else {
					b.expand_to(p);
				}
			}
			r_plan.bounds = have ? r_plan.bounds.merge(b) : b;
			have = true;
			r_plan.splats += item.splats;
			r_plan.chunks += item.chunks;
		}
		r_plan.items.push_back(item);
	}
	// Writer caps (gs_world_writer.cpp preflight): splat_count and splat_count * sh_high_order are uint32.
	const uint64_t sh_entries = r_plan.splats * uint64_t(MAX(r_plan.high, 1u));
	if (r_plan.splats == 0 || r_plan.splats > UINT32_MAX || sh_entries > UINT32_MAX || r_plan.chunks > UINT32_MAX) {
		r_reason = vformat("merge_writer_caps: splats %d, splats x sh_high %d, chunks %d", int64_t(r_plan.splats), int64_t(sh_entries), int64_t(r_plan.chunks));
		return ERR_INVALID_PARAMETER;
	}
	return OK;
}

// Mutation probes only: called on each chunk after its transform, before it is appended.
typedef void (*PerturbFn)(gs_hlod::TiledBakeChunk &r_chunk, uint64_t p_output_chunk, void *p_user);

inline Error merge(const LocalVector<Input> &p_inputs, const String &p_out, Dictionary &r_report, String &r_reason,
		PerturbFn p_perturb = nullptr, void *p_perturb_user = nullptr) {
	Plan plan;
	Error err = make_plan(p_inputs, plan, r_reason);
	if (err != OK) {
		return err;
	}
	gs_world_writer::PlainSpec spec;
	spec.splat_count = uint32_t(plan.splats);
	spec.sh_degree = plan.degree;
	spec.sh_first_order = plan.first;
	spec.sh_high_order = plan.high;
	spec.is_2d = plan.is_2d;
	spec.bounds = plan.bounds;
	spec.chunk_count = uint32_t(plan.chunks);
	spec.write_chunk_table = true;
	gs_world_writer::Writer writer;
	if (writer.begin_plain(p_out, spec, gs_world_writer::gsq_v2_codec_params(), gs_world_writer::SourceMode::SINGLE_PASS,
				gs_world_writer::Limits::unbounded()) != OK) {
		r_reason = "merge_begin_plain: " + writer.get_error_message();
		return FAILED;
	}
	Array rows;
	for (uint32_t pass = writer.current_pass(); pass != gs_world_writer::Writer::kNoPass; pass = writer.current_pass()) {
		rows.clear();
		uint64_t output_chunk = 0;
		for (const Plan::Item &item : plan.items) {
			GsqAutoTreeSource src;
			String e;
			if (src.open(item.path, &e) != OK) {
				r_reason = vformat("merge_reopen: %s: %s", item.path, e);
				return ERR_CANT_OPEN;
			}
			for (uint32_t c = 0; c < item.copies.size(); ++c) {
				Transform t;
				make_transform(item.copies[c], item.bounds, t);
				for (uint32_t k = 0; k < item.chunks; ++k, ++output_chunk) {
					gs_hlod::TiledBakeChunk chunk;
					if (src.read_chunk(k, chunk, &e) != OK) {
						r_reason = vformat("merge_read_chunk: %d of %s: %s", k, item.path, e);
						return FAILED;
					}
					if (!apply_transform(t, plan.first, plan.high, chunk)) {
						r_reason = "merge_sh_rotation_failed";
						return FAILED;
					}
					if (p_perturb) {
						p_perturb(chunk, output_chunk, p_perturb_user);
					}
					const uint32_t n = chunk.gaussians.size();
					gs_world_writer::ChunkDesc desc;
					if (n) {
						desc.bounds = AABB(chunk.gaussians[0].position, Vector3());
						for (uint32_t s = 1; s < n; ++s) {
							desc.bounds.expand_to(chunk.gaussians[s].position);
						}
					}
					desc.center = desc.bounds.get_center();
					desc.radius = desc.bounds.size.length() * 0.5f;
					if (writer.append_chunk(desc, chunk.gaussians.ptr(), plan.high ? chunk.sh_high_order.ptr() : nullptr, n) != OK) {
						r_reason = "merge_append_chunk: " + writer.get_error_message();
						return FAILED;
					}
				}
				Dictionary row;
				row["world"] = item.path;
				row["copy"] = c;
				row["splats"] = int64_t(item.splats);
				row["chunks"] = int64_t(item.chunks);
				row["yaw_deg"] = item.copies[c].yaw_deg;
				Array offset;
				offset.push_back(item.copies[c].offset.x);
				offset.push_back(item.copies[c].offset.y);
				offset.push_back(item.copies[c].offset.z);
				row["offset"] = offset;
				row["identity"] = t.identity;
				rows.push_back(row);
			}
		}
	}
	if (writer.finalize() != OK) {
		r_reason = "merge_finalize: " + writer.get_error_message();
		return FAILED;
	}
	const gs_world_writer::Report &wr = writer.get_report();
	r_report["inputs"] = rows;
	r_report["splat_count"] = int64_t(plan.splats);
	r_report["chunk_count"] = int64_t(plan.chunks);
	r_report["sh_degree"] = plan.degree;
	Array lo, hi;
	for (int a = 0; a < 3; ++a) {
		lo.push_back(plan.bounds.position[a]);
		hi.push_back(plan.bounds.get_end()[a]);
	}
	r_report["bounds_min"] = lo;
	r_report["bounds_max"] = hi;
	r_report["output_bytes"] = int64_t(wr.output_bytes);
	r_report["writer_ram_peak_bytes"] = int64_t(wr.ram_peak_bytes);
	r_report["writer_scratch_peak_bytes"] = int64_t(wr.scratch_peak_bytes);
	r_report["writer_elapsed_usec"] = int64_t(wr.elapsed_usec);
	r_report["writer_pass_count"] = int64_t(wr.pass_count);
	return OK;
}

// ---- verification ----

// Absolute error of one attribute: max, mean, and p99 from a histogram of 0.1-decade bins
// (the p99 reported is the upper edge of its bin, so it is at most 26% above the true value).
// ratio_max is the largest error in units of the attribute's tolerance (<= 1 within tolerance).
struct FieldStats {
	static constexpr int kBins = 160; // bin 0: exactly zero; bin b > 0: [10^(-14 + (b-1)/10), 10^(-14 + b/10))
	uint64_t hist[kBins] = {};
	uint64_t count = 0;
	uint64_t zero = 0;
	double sum = 0.0;
	double max = 0.0;
	double ratio_max = 0.0;

	void add(double p_error, double p_ratio) {
		count++;
		sum += p_error;
		max = MAX(max, p_error);
		ratio_max = MAX(ratio_max, p_ratio);
		int bin = 0;
		if (p_error > 0.0) {
			bin = 1 + int(std::floor((std::log10(p_error) + 14.0) * 10.0));
			bin = CLAMP(bin, 1, kBins - 1);
		} else {
			zero++;
		}
		hist[bin]++;
	}
	double quantile(double p_q) const {
		if (!count) {
			return 0.0;
		}
		const uint64_t need = uint64_t(std::ceil(p_q * double(count)));
		uint64_t seen = 0;
		for (int b = 0; b < kBins; ++b) {
			seen += hist[b];
			if (seen >= need) {
				return b == 0 ? 0.0 : std::pow(10.0, -14.0 + double(b) / 10.0);
			}
		}
		return max;
	}
	Dictionary to_dict() const {
		Dictionary d;
		d["count"] = int64_t(count);
		d["exact_fraction"] = count ? double(zero) / double(count) : 0.0;
		d["mean"] = count ? sum / double(count) : 0.0;
		d["p99_upper_bin_edge"] = quantile(0.99);
		d["max"] = max;
		d["max_in_tolerance_units"] = ratio_max;
		return d;
	}
};

enum Field {
	F_POSITION_M, // Euclidean distance; ratio per axis
	F_DC, // largest |difference| over r, g, b
	F_OPACITY,
	F_LOG2_SCALE, // largest |log2 difference| over the axes
	F_ROTATION, // 1 - |cos| between the quaternions
	F_SH_FIRST, // largest |difference| over the first-order coefficients
	F_SH_HIGH, // largest |difference| over the high-order coefficients
	F_NORMAL, // largest |difference| over the axes
	F_COUNT
};

inline const char *field_name(int p_field) {
	static const char *names[F_COUNT] = { "position_m", "sh_dc", "opacity", "log2_scale", "rotation_1_minus_cos", "sh_first_order",
		"sh_high_order", "normal" };
	return names[p_field];
}

// Mirrors gsq_page_builder.cpp step_tolerance(): 0.6 of a step plus float rounding at the magnitude.
inline float step_tolerance(float p_lo, float p_hi, float p_steps) {
	const float magnitude = MAX(1.0f, MAX(std::fabs(p_lo), std::fabs(p_hi)));
	return (p_hi - p_lo) / p_steps * 0.6f + magnitude * 1e-6f;
}

// One page's tolerances, from the splats the writer encoded into it (the expected slice).
struct PageTolerance {
	float position[3] = {};
	float dc[3] = {};
	float log2_scale[3] = {};
	float sh[3] = {};
	float opacity = 0.0f;
	bool normals_exact = true; // every splat had the same normal: stored once, bit-exact
	float normal = 0.0f;
	float rotation = 1e-4f; // W12: |cos| >= 0.9999
};

inline uint32_t float_bits(float p_value) {
	uint32_t bits;
	memcpy(&bits, &p_value, sizeof(bits));
	return bits;
}

inline bool same_constants(const Gaussian &a, const Gaussian &b) {
	return float_bits(a.area) == float_bits(b.area) && float_bits(a.sh_dc.a) == float_bits(b.sh_dc.a) &&
			float_bits(a.stroke_age) == float_bits(b.stroke_age) && float_bits(a.brush_axes.x) == float_bits(b.brush_axes.x) &&
			float_bits(a.brush_axes.y) == float_bits(b.brush_axes.y) && a.painterly_meta == b.painterly_meta && a.render_meta == b.render_meta;
}

inline PageTolerance page_tolerance(const Gaussian *p_g, const Vector3 *p_sh, uint32_t p_count, uint32_t p_high,
		const gs_world_writer::CodecParams &p_codec) {
	PageTolerance t;
	float lo[3], hi[3], dlo[3], dhi[3], slo[3], shi[3], shmax[3] = { 0, 0, 0 };
	for (int a = 0; a < 3; ++a) {
		lo[a] = dlo[a] = slo[a] = INFINITY;
		hi[a] = dhi[a] = shi[a] = -INFINITY;
	}
	for (uint32_t i = 0; i < p_count; ++i) {
		const Gaussian &g = p_g[i];
		for (int a = 0; a < 3; ++a) {
			lo[a] = MIN(lo[a], g.position[a]);
			hi[a] = MAX(hi[a], g.position[a]);
			dlo[a] = MIN(dlo[a], g.sh_dc[a]);
			dhi[a] = MAX(dhi[a], g.sh_dc[a]);
			const float s = std::log2(MAX(std::fabs(g.scale[a]), 0x1p-31f));
			slo[a] = MIN(slo[a], s);
			shi[a] = MAX(shi[a], s);
		}
		for (int k = 0; k < 3; ++k) {
			for (int c = 0; c < 3; ++c) {
				shmax[0] = MAX(shmax[0], std::fabs(g.sh_1[k][c]));
			}
		}
		for (uint32_t k = 0; k < p_high; ++k) {
			const Vector3 &v = p_sh[uint64_t(i) * p_high + k];
			for (int c = 0; c < 3; ++c) {
				shmax[k < 5u ? 1 : 2] = MAX(shmax[k < 5u ? 1 : 2], std::fabs(v[c]));
			}
		}
		if (t.normals_exact && i > 0) {
			for (int a = 0; a < 3; ++a) {
				t.normals_exact = t.normals_exact && float_bits(g.normal[a]) == float_bits(p_g[0].normal[a]);
			}
		}
	}
	// The encoder takes 21-bit positions when 16 bits would be coarser than pos_step_m on the
	// longest axis. Right at that boundary (0.1%) take the coarser 16-bit step: the float range
	// here and the encoder's Q24 range may fall on different sides.
	float longest = 0.0f;
	for (int a = 0; a < 3; ++a) {
		longest = MAX(longest, hi[a] - lo[a]);
	}
	const float limit = p_codec.pos_step_m * 65535.0f;
	const uint32_t bits = longest > limit * 1.001f ? 21u : 16u;
	constexpr float kDcSteps[3] = { 2047.0f, 2047.0f, 1023.0f };
	for (int a = 0; a < 3; ++a) {
		t.position[a] = step_tolerance(lo[a], hi[a], float((1u << bits) - 1u));
		t.dc[a] = step_tolerance(dlo[a], dhi[a], kDcSteps[a]);
		t.log2_scale[a] = (shi[a] - slo[a]) / 1023.0f * 0.6f + 1e-4f;
		t.sh[a] = shmax[a] / float((1u << (p_codec.sh_bits[a] - 1u)) - 1u) * 0.6f + 1e-6f;
	}
	t.opacity = 0.6f / float((1u << p_codec.opacity_bits) - 1u) + 1e-6f;
	t.normal = 0.6f / 32767.0f + 1e-6f;
	return t;
}

struct PairError {
	double value[F_COUNT] = {};
	double ratio[F_COUNT] = {};
	bool exact_fields_differ = false; // semantic or a page constant
	double score() const {
		double s = exact_fields_differ ? INFINITY : 0.0;
		for (int f = 0; f < F_COUNT; ++f) {
			s = MAX(s, ratio[f]);
		}
		return s;
	}
};

inline void pair_error(const Gaussian &e, const Vector3 *e_sh, const Gaussian &d, const Vector3 *d_sh, uint32_t p_high,
		const PageTolerance &t, PairError &r) {
	r = PairError();
	r.exact_fields_differ = e.semantic != d.semantic || !same_constants(e, d);
	double pos2 = 0.0;
	for (int a = 0; a < 3; ++a) {
		const double dp = std::fabs(double(d.position[a]) - double(e.position[a]));
		pos2 += dp * dp;
		r.ratio[F_POSITION_M] = MAX(r.ratio[F_POSITION_M], dp / t.position[a]);
		const double dc = std::fabs(double(d.sh_dc[a]) - double(e.sh_dc[a]));
		r.value[F_DC] = MAX(r.value[F_DC], dc);
		r.ratio[F_DC] = MAX(r.ratio[F_DC], dc / t.dc[a]);
		const float es = std::fabs(e.scale[a]);
		double ls;
		if (!(d.scale[a] > 0.0f)) {
			ls = INFINITY;
		} else if (es < 0x1p-31f) {
			ls = d.scale[a] > 0x1p-30f ? INFINITY : 0.0; // W12's rule for a scale below the codec floor
		} else {
			ls = std::fabs(std::log2(double(d.scale[a])) - std::log2(double(es)));
		}
		r.value[F_LOG2_SCALE] = MAX(r.value[F_LOG2_SCALE], ls);
		r.ratio[F_LOG2_SCALE] = MAX(r.ratio[F_LOG2_SCALE], ls / t.log2_scale[a]);
		const double dn = std::fabs(double(d.normal[a]) - double(t.normals_exact ? e.normal[a] : CLAMP(e.normal[a], -1.0f, 1.0f)));
		r.value[F_NORMAL] = MAX(r.value[F_NORMAL], dn);
		if (t.normals_exact) {
			r.ratio[F_NORMAL] = MAX(r.ratio[F_NORMAL], float_bits(d.normal[a]) == float_bits(e.normal[a]) ? 0.0 : INFINITY);
		} else {
			r.ratio[F_NORMAL] = MAX(r.ratio[F_NORMAL], dn / t.normal);
		}
	}
	r.value[F_POSITION_M] = std::sqrt(pos2);
	r.value[F_OPACITY] = std::fabs(double(d.opacity) - double(e.opacity));
	r.ratio[F_OPACITY] = r.value[F_OPACITY] / t.opacity;
	const double len = std::sqrt(double(e.rotation.dot(e.rotation)));
	const double cosine = len > 0.0 ? std::fabs(double(e.rotation.dot(d.rotation))) / len : 0.0;
	r.value[F_ROTATION] = MAX(0.0, 1.0 - cosine);
	r.ratio[F_ROTATION] = r.value[F_ROTATION] / t.rotation;
	for (int k = 0; k < 3; ++k) {
		for (int c = 0; c < 3; ++c) {
			const double v = std::fabs(double(d.sh_1[k][c]) - double(e.sh_1[k][c]));
			r.value[F_SH_FIRST] = MAX(r.value[F_SH_FIRST], v);
			r.ratio[F_SH_FIRST] = MAX(r.ratio[F_SH_FIRST], v / t.sh[0]);
		}
	}
	for (uint32_t k = 0; k < p_high; ++k) {
		for (int c = 0; c < 3; ++c) {
			const double v = std::fabs(double(d_sh[k][c]) - double(e_sh[k][c]));
			r.value[F_SH_HIGH] = MAX(r.value[F_SH_HIGH], v);
			r.ratio[F_SH_HIGH] = MAX(r.ratio[F_SH_HIGH], v / t.sh[k < 5u ? 1 : 2]);
		}
	}
}

struct VerifyTotals {
	uint64_t expected = 0; // splats the inputs and copies add up to
	uint64_t output_read = 0; // splats read back from the output
	uint64_t paired = 0;
	uint64_t unpaired = 0; // output splats with no expected partner within 4 position tolerances
	uint64_t outside = 0; // paired, but an attribute past its tolerance
	uint64_t bit_identical = 0; // paired and every compared float bit-identical
	uint64_t pages = 0;
	FieldStats stats[F_COUNT];
};

// Compares one output chunk with its expected chunk, page slice by page slice.
inline Error verify_chunk(const gs_hlod::TiledBakeChunk &p_expected, const gs_hlod::TiledBakeChunk &p_output, uint32_t p_high,
		const gs_world_writer::CodecParams &p_codec, VerifyTotals &r_totals, String &r_reason) {
	const uint32_t n = p_expected.gaussians.size();
	if (p_output.gaussians.size() != n) {
		r_reason = vformat("verify_chunk_count: output chunk has %d splats, expected %d", p_output.gaussians.size(), n);
		return ERR_INVALID_DATA;
	}
	for (uint32_t i = 1; i < n; ++i) {
		if (!same_constants(p_expected.gaussians[i], p_expected.gaussians[0])) {
			r_reason = "verify_heterogeneous_chunk: page constants differ inside one chunk; pages cannot be paired";
			return ERR_INVALID_DATA;
		}
	}
	LocalVector<uint32_t> order;
	LocalVector<uint8_t> used;
	for (uint32_t first = 0; first < n; first += gs_gsq::kWriterPageSplats) {
		const uint32_t count = MIN(gs_gsq::kWriterPageSplats, n - first);
		const Gaussian *e = p_expected.gaussians.ptr() + first;
		const Gaussian *d = p_output.gaussians.ptr() + first;
		const Vector3 *esh = p_high ? p_expected.sh_high_order.ptr() + uint64_t(first) * p_high : nullptr;
		const Vector3 *dsh = p_high ? p_output.sh_high_order.ptr() + uint64_t(first) * p_high : nullptr;
		const PageTolerance tol = page_tolerance(e, esh, count, p_high, p_codec);
		r_totals.pages++;
		order.resize(count);
		used.resize(count);
		for (uint32_t i = 0; i < count; ++i) {
			order[i] = i;
			used[i] = 0;
		}
		std::sort(order.ptr(), order.ptr() + count, [&](uint32_t a, uint32_t b) { return e[a].position.x < e[b].position.x; });
		const float band = 4.0f * tol.position[0];
		PairError err, best_err;
		for (uint32_t j = 0; j < count; ++j) {
			const float x = d[j].position.x;
			const uint32_t *start = std::lower_bound(order.ptr(), order.ptr() + count, x - band,
					[&](uint32_t idx, float v) { return e[idx].position.x < v; });
			int64_t best = -1;
			double best_score = INFINITY;
			for (const uint32_t *it = start; it < order.ptr() + count && e[*it].position.x <= x + band; ++it) {
				if (used[*it]) {
					continue;
				}
				pair_error(e[*it], esh ? esh + uint64_t(*it) * p_high : nullptr, d[j], dsh ? dsh + uint64_t(j) * p_high : nullptr, p_high, tol, err);
				const double s = err.score();
				if (best < 0 || s < best_score) {
					best = *it;
					best_score = s;
					best_err = err;
				}
			}
			r_totals.output_read++;
			if (best < 0) {
				r_totals.unpaired++;
				continue;
			}
			used[best] = 1;
			r_totals.paired++;
			bool identical = !best_err.exact_fields_differ;
			for (int f = 0; f < F_COUNT; ++f) {
				r_totals.stats[f].add(best_err.value[f], best_err.ratio[f]);
				identical = identical && best_err.value[f] == 0.0;
			}
			if (!(best_score <= 1.0)) {
				r_totals.outside++;
			}
			r_totals.bit_identical += identical ? 1 : 0;
		}
	}
	r_totals.expected += n;
	return OK;
}

// Fills r_report with verify_* keys. Returns OK when the comparison ran to the end (its verdict is
// r_report["verify_status"]); an error when it could not run (r_reason says why).
inline Error verify(const LocalVector<Input> &p_inputs, const String &p_out, Dictionary &r_report, String &r_reason) {
	Plan plan;
	Error err = make_plan(p_inputs, plan, r_reason);
	if (err != OK) {
		return err;
	}
	GsqAutoTreeSource merged;
	String e;
	if (merged.open(p_out, &e) != OK) {
		r_reason = "verify_open_output: " + e;
		return ERR_CANT_OPEN;
	}
	const gs_hlod::TiledBakeSourceInfo minfo = merged.get_info();
	r_report["verify_output_splats"] = int64_t(minfo.splat_count);
	r_report["verify_output_chunks"] = int64_t(minfo.chunk_count);
	if (minfo.splat_count != plan.splats || minfo.chunk_count != plan.chunks || merged.get_sh_degree() != plan.degree ||
			minfo.sh_high_order_count != plan.high) {
		r_report["verify_status"] = "mismatch";
		r_report["verify_mismatch_reason"] = vformat("output holds %d splats in %d chunks (degree %d), expected %d in %d (degree %d)",
				minfo.splat_count, minfo.chunk_count, merged.get_sh_degree(), int64_t(plan.splats), int64_t(plan.chunks), plan.degree);
		return OK;
	}
	const gs_world_writer::CodecParams codec = gs_world_writer::gsq_v2_codec_params();
	VerifyTotals all;
	Array rows;
	uint32_t output_chunk = 0;
	for (const Plan::Item &item : plan.items) {
		GsqAutoTreeSource src;
		if (src.open(item.path, &e) != OK) {
			r_reason = vformat("verify_open_input: %s: %s", item.path, e);
			return ERR_CANT_OPEN;
		}
		for (uint32_t c = 0; c < item.copies.size(); ++c) {
			Transform t;
			make_transform(item.copies[c], item.bounds, t);
			VerifyTotals one;
			for (uint32_t k = 0; k < item.chunks; ++k, ++output_chunk) {
				gs_hlod::TiledBakeChunk expected, output;
				if (src.read_chunk(k, expected, &e) != OK || !apply_transform(t, plan.first, plan.high, expected)) {
					r_reason = vformat("verify_read_input: chunk %d of %s: %s", k, item.path, e);
					return FAILED;
				}
				if (merged.read_chunk(output_chunk, output, &e) != OK) {
					r_reason = vformat("verify_read_output: chunk %d: %s", output_chunk, e);
					return FAILED;
				}
				if (verify_chunk(expected, output, plan.high, codec, one, r_reason) != OK) {
					r_reason = vformat("%s (output chunk %d, %s copy %d)", r_reason, output_chunk, item.path, c);
					return ERR_INVALID_DATA;
				}
			}
			Dictionary row;
			row["world"] = item.path;
			row["copy"] = c;
			row["identity"] = t.identity;
			row["expected"] = int64_t(one.expected);
			row["paired"] = int64_t(one.paired);
			row["unpaired"] = int64_t(one.unpaired);
			row["outside_tolerance"] = int64_t(one.outside);
			row["bit_identical"] = int64_t(one.bit_identical);
			Dictionary copy_fields;
			for (int f = 0; f < F_COUNT; ++f) {
				copy_fields[field_name(f)] = one.stats[f].to_dict();
			}
			row["error"] = copy_fields;
			rows.push_back(row);
			all.expected += one.expected;
			all.output_read += one.output_read;
			all.paired += one.paired;
			all.unpaired += one.unpaired;
			all.outside += one.outside;
			all.bit_identical += one.bit_identical;
			all.pages += one.pages;
			for (int f = 0; f < F_COUNT; ++f) {
				FieldStats &a = all.stats[f];
				const FieldStats &b = one.stats[f];
				for (int h = 0; h < FieldStats::kBins; ++h) {
					a.hist[h] += b.hist[h];
				}
				a.count += b.count;
				a.zero += b.zero;
				a.sum += b.sum;
				a.max = MAX(a.max, b.max);
				a.ratio_max = MAX(a.ratio_max, b.ratio_max);
			}
		}
	}
	Dictionary fields;
	for (int f = 0; f < F_COUNT; ++f) {
		fields[field_name(f)] = all.stats[f].to_dict();
	}
	r_report["verify_copies"] = rows;
	r_report["verify_expected_splats"] = int64_t(all.expected);
	r_report["verify_output_splats_read"] = int64_t(all.output_read);
	r_report["verify_paired"] = int64_t(all.paired);
	r_report["verify_unpaired"] = int64_t(all.unpaired);
	r_report["verify_outside_tolerance"] = int64_t(all.outside);
	r_report["verify_bit_identical"] = int64_t(all.bit_identical);
	r_report["verify_pages"] = int64_t(all.pages);
	r_report["verify_error"] = fields;
	r_report["verify_tolerance"] = "0.6 of the GSQ quantization step of each attribute's page range (gsq_page_builder.cpp W12)";
	const bool ok = all.expected == plan.splats && all.output_read == plan.splats && all.paired == plan.splats && all.unpaired == 0 && all.outside == 0;
	r_report["verify_status"] = ok ? "within_tolerance" : "mismatch";
	return OK;
}

// A synthetic tile for the tests: p_count splats with degree-3 SH in a p_half x p_half box (thin in
// y) around p_centre, written as a plain GSQ world with the compose tool's writer recipe
// (test_hlod_d2_real_scan.h write_input: 4096-splat chunks, chunk table, GSQ v2). Deterministic.
// p_thin_axis: the axis the tile is thin along (1: a ground sheet, 2: a wall facing +Z).
inline bool write_synthetic_tile(const String &p_path, uint32_t p_seed, const Vector3 &p_centre, float p_half, uint32_t p_count,
		String &r_reason, int p_thin_axis = 1, const Dictionary &p_metadata = Dictionary()) {
	uint64_t state = 0x9E3779B97F4A7C15ull ^ (uint64_t(p_seed) * 0xD1B54A32D192ED03ull);
	auto next = [&]() -> float {
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		return float(state >> 40) / float(1u << 24); // [0, 1)
	};
	auto range = [&](float p_lo, float p_hi) { return p_lo + (p_hi - p_lo) * next(); };
	constexpr uint32_t kHigh = 12; // degree 3
	LocalVector<Gaussian> gaussians;
	LocalVector<Vector3> sh;
	gaussians.resize(p_count);
	sh.resize(p_count * kHigh);
	Vector3 lo = p_centre, hi = p_centre;
	for (uint32_t i = 0; i < p_count; ++i) {
		Gaussian &g = gaussians[i];
		Vector3 local(range(-p_half, p_half), range(-p_half, p_half), range(-p_half, p_half));
		local[CLAMP(p_thin_axis, 0, 2)] *= 0.05f;
		g.position = p_centre + local;
		g.scale = Vector3(range(0.005f, 0.04f), range(0.005f, 0.04f), range(0.002f, 0.02f));
		g.rotation = Quaternion(range(-1, 1), range(-1, 1), range(-1, 1), range(0.2f, 1)).normalized();
		g.opacity = range(0.3f, 0.95f);
		g.sh_dc = Color(range(0.2f, 0.9f), range(0.2f, 0.9f), range(0.2f, 0.9f), 1.0f);
		for (int k = 0; k < 3; ++k) {
			g.sh_1[k] = Vector3(range(-0.2f, 0.2f), range(-0.2f, 0.2f), range(-0.2f, 0.2f));
		}
		for (uint32_t k = 0; k < kHigh; ++k) {
			sh[i * kHigh + k] = Vector3(range(-0.1f, 0.1f), range(-0.1f, 0.1f), range(-0.1f, 0.1f));
		}
		const float pad = 1 + 4 * MAX(g.scale.x, MAX(g.scale.y, g.scale.z));
		for (int a = 0; a < 3; ++a) {
			lo[a] = MIN(lo[a], g.position[a] - pad);
			hi[a] = MAX(hi[a], g.position[a] + pad);
		}
	}
	gs_world_writer::PlainSpec spec;
	spec.splat_count = p_count;
	spec.sh_degree = 3;
	spec.sh_first_order = 3;
	spec.sh_high_order = kHigh;
	spec.bounds = AABB(lo, hi - lo);
	spec.chunk_count = (p_count + 4095) / 4096;
	spec.write_chunk_table = true;
	spec.metadata = p_metadata;
	gs_world_writer::Writer writer;
	if (writer.begin_plain(p_path, spec, gs_world_writer::gsq_v2_codec_params(), gs_world_writer::SourceMode::REITERABLE,
				gs_world_writer::Limits::unbounded()) != OK) {
		r_reason = writer.get_error_message();
		return false;
	}
	for (uint32_t pass = writer.current_pass(); pass != gs_world_writer::Writer::kNoPass; pass = writer.current_pass()) {
		for (uint32_t first = 0; first < p_count; first += 4096) {
			const uint32_t count = MIN(4096u, p_count - first);
			gs_world_writer::ChunkDesc desc;
			desc.bounds = spec.bounds;
			desc.center = desc.bounds.get_center();
			desc.radius = desc.bounds.size.length() * 0.5f;
			if (writer.append_chunk(desc, gaussians.ptr() + first, sh.ptr() + uint64_t(first) * kHigh, count) != OK) {
				r_reason = writer.get_error_message();
				return false;
			}
		}
	}
	if (writer.finalize() != OK) {
		r_reason = writer.get_error_message();
		return false;
	}
	return true;
}

// The bake step of the tool (tests/runtime/realscan/realscan_bake.gd) for small test worlds: the
// production out-of-core builder, plain GSQ -> paged V4 with GSQ node payloads.
inline Dictionary bake_paged(const String &p_plain, const String &p_v4, const String &p_scratch) {
	Dictionary limits;
	limits["max_ram_bytes"] = int64_t(2) << 30;
	limits["max_scratch_bytes"] = int64_t(1) << 30;
	limits["max_output_bytes"] = int64_t(1) << 30;
	limits["deadline_sec"] = 120;
	Dictionary options;
	options["scratch_dir"] = p_scratch;
	options["source_fingerprint"] = String("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
	options["worker_count"] = 1;
	options["max_tile_splats"] = 65536;
	options["codec"] = "gsq";
	options["limits"] = limits;
	return GaussianSplatHlodAutoTree::build(p_plain, p_v4, options);
}

// Writes p_report as JSON next to p_out: <out basename>.merge_report.json.
inline bool write_report(const String &p_out, const Dictionary &p_report) {
	Ref<FileAccess> f = FileAccess::open(p_out.get_basename() + ".merge_report.json", FileAccess::WRITE);
	if (f.is_null()) {
		return false;
	}
	f->store_string(JSON::stringify(p_report, "\t", true, true));
	return true;
}

} // namespace gs_realscan_merge
