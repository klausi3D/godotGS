#pragma once

// LOCAL TOOL, not a check. Three doctest cases that are only entry points into the
// production code a real-scan HLOD world needs; tests/runtime/realscan/realscan_world.py
// drives them (see tests/runtime/realscan/README.md).
//
// All three cases carry doctest::skip(): a normal `--test` run, and every CI lane, reports
// them as skipped, never as passed. They run only when invoked with `--no-skip` and a
// filter that names them. Without their environment variable they FAIL, so a run
// that verified nothing can never read as a pass.
//
// 1. Compose (GS_REALSCAN_JOB = path of a JSON job): several real PLY scans -> one
//    plain GSQ .gsplatworld that GaussianSplatHlodAutoTree.build() accepts.
//
//    {"out": "<abs>.gsplatworld",
//     "sources": [{"ply": path, "up": [x,y,z], "ground": [x,y,z], "offset": [x,y,z],
//                  "yaw_deg": 0, "half_extent": 12.5, "y_min": -5, "y_max": 30}]}
//
//    Each source is levelled (its "up" maps to +Y; SH bands are rotated with the
//    production GaussianSHRotation), turned by yaw_deg about +Y, moved so "ground"
//    lands on "offset", and cropped to |x|,|z| <= half_extent, y_min <= y <= y_max in
//    the levelled frame around "ground". The writer recipe is the D2 real-scan test's
//    write_input(). The PLY loader's .gsplatcache is switched off for the case, so
//    nothing is written next to a (read-only) scan. A report goes to
//    <out basename>.tool_report.json.
//
// 2. Node table (GS_REALSCAN_NODES_WORLD = baked world, GS_REALSCAN_NODES_OUT = JSON):
//    loads a baked HLOD world through ResourceLoader and exports its node table
//    (id, height, depth, kind, parent, payload count, geometric error, world AABB,
//    child count, radius) plus the tree's get_info().
//
// 3. Streaming merge (GS_REALSCAN_MERGE_JOB = path of a JSON job): several plain GSQ worlds
//    (tiles, each written by case 1 from one scan) -> one plain GSQ world, one chunk in
//    memory at a time, then a splat-by-splat verification of the output against the inputs
//    (gs_realscan_merge.h). The case fails unless every splat is paired and within the GSQ
//    quantization tolerance. A report goes to <out basename>.merge_report.json.
//
//    {"out": "<abs>.gsplatworld",
//     "inputs": [{"world": path, "copies": [{"yaw_deg": 0, "offset": [x,y,z]}]}]}
//
//    "copies" is optional (default: one copy as it is). A copy turns the tile about +Y around
//    the centre of its header bounds and moves it by "offset".
#include "test_hlod_d2_real_scan.h"

#include "gs_realscan_merge.h"

#include "../core/gaussian_sh_rotation.h"
#include "core/config/project_settings.h"
#include "core/io/resource_loader.h"

namespace TestRealScanWorldTool {

inline bool vec3(const Variant &p_value, Vector3 &r_out) {
	if (p_value.get_type() != Variant::ARRAY) {
		return false;
	}
	const Array a = p_value;
	if (a.size() != 3) {
		return false;
	}
	for (int i = 0; i < 3; ++i) {
		if (a[i].get_type() != Variant::FLOAT && a[i].get_type() != Variant::INT) {
			return false;
		}
		r_out[i] = float(a[i]);
	}
	return true;
}

inline Array to_array(const Vector3 &p_v) {
	Array a;
	a.push_back(p_v.x);
	a.push_back(p_v.y);
	a.push_back(p_v.z);
	return a;
}

TEST_CASE("[GaussianSplatting][RealScanTool] Compose plain GSQ world from real PLY job" * doctest::skip()) {
	const String job_path = OS::get_singleton()->get_environment("GS_REALSCAN_JOB");
	if (job_path.is_empty()) {
		FAIL("tool case: set GS_REALSCAN_JOB to a compose job (tests/runtime/realscan/README.md)");
		return;
	}
	const Dictionary job = TestHlodD2RealScan::json_file(job_path);
	const String out = job.get("out", "");
	const Array sources = job.get("sources", Array());
	if (out.is_empty() || sources.is_empty()) {
		FAIL("job needs out and sources: ", job_path);
		return;
	}
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (!settings) {
		FAIL("project settings are required to switch the PLY cache off");
		return;
	}
	// The PLY loader would otherwise write a full-size <scan>.gsplatcache next to the scan.
	const String cache_setting = "rendering/gaussian_splatting/import/use_gsplatworld_cache";
	struct RestoreSetting {
		ProjectSettings *settings;
		String key;
		bool present;
		Variant value;
		~RestoreSetting() {
			if (present) {
				settings->set_setting(key, value);
			} else {
				settings->clear(key);
			}
		}
	} restore{ settings, cache_setting, settings->has_setting(cache_setting), settings->get_setting(cache_setting, true) };
	settings->set_setting(cache_setting, false);

	TestHlodD2RealScan::Input merged;
	bool have_layout = false;
	Array rows;
	uint64_t total_input = 0;
	for (int s = 0; s < sources.size(); ++s) {
		const Dictionary src = sources[s];
		const String ply = src.get("ply", "");
		Vector3 up(0, 1, 0);
		Vector3 ground;
		Vector3 offset;
		if ((src.has("up") && !vec3(src["up"], up)) || (src.has("ground") && !vec3(src["ground"], ground)) ||
				(src.has("offset") && !vec3(src["offset"], offset))) {
			FAIL("source ", s, ": up, ground and offset must be [x, y, z]");
			return;
		}
		if (up.length() < 1e-6f) {
			FAIL("source ", s, ": up must not be zero");
			return;
		}
		up.normalize();
		const float half = float(src.get("half_extent", 12.5));
		const float y_min = float(src.get("y_min", -5.0));
		const float y_max = float(src.get("y_max", 30.0));
		const float yaw = Math::deg_to_rad(float(src.get("yaw_deg", 0.0)));
		if (!(half > 0.0f) || !(y_max > y_min)) {
			FAIL("source ", s, ": half_extent must be > 0 and y_max > y_min");
			return;
		}

		Ref<PLYLoader> loader;
		loader.instantiate();
		TestHlodD2RealScan::Input in;
		if (loader->load_file(ply) != OK || !TestHlodD2RealScan::capture(loader->get_gaussian_data(), in)) {
			FAIL("cannot load ", ply);
			return;
		}
		loader.unref();
		if (!have_layout) {
			merged.degree = in.degree;
			merged.first = in.first;
			merged.high = in.high;
			merged.is_2d = in.is_2d;
			have_layout = true;
		} else if (in.degree != merged.degree || in.first != merged.first || in.high != merged.high || in.is_2d != merged.is_2d) {
			FAIL("SH layout differs between sources at ", ply);
			return;
		}
		const uint32_t terms = 1 + in.first + in.high;
		if (terms != 1 && terms != 4 && terms != 9 && terms != 16) {
			FAIL("unsupported SH term count ", terms);
			return;
		}
		const Quaternion q = (Quaternion(Vector3(0, 1, 0), yaw) * Quaternion(up, Vector3(0, 1, 0))).normalized();
		const Basis basis(q);
		double r[3][3];
		for (int i = 0; i < 3; ++i) {
			for (int j = 0; j < 3; ++j) {
				r[i][j] = double(basis.rows[i][j]);
			}
		}
		GaussianSHRotation::Rotation sh_rotation;
		if (!GaussianSHRotation::make_rotation(r, sh_rotation)) {
			FAIL("not a proper rotation for ", ply);
			return;
		}
		uint64_t kept = 0;
		float terms_rgb[GaussianSHRotation::MAX_TERMS * 3];
		for (uint32_t i = 0; i < in.gaussians.size(); ++i) {
			Gaussian g = in.gaussians[i];
			const Vector3 local = basis.xform(g.position - ground);
			if (Math::abs(local.x) > half || Math::abs(local.z) > half || local.y < y_min || local.y > y_max) {
				continue;
			}
			g.position = local + offset;
			g.rotation = (q * g.rotation).normalized();
			g.normal = basis.xform(g.normal);
			const Vector3 *high = in.high ? in.sh.ptr() + uint64_t(i) * in.high : nullptr;
			if (terms > 1) {
				terms_rgb[0] = g.sh_dc.r;
				terms_rgb[1] = g.sh_dc.g;
				terms_rgb[2] = g.sh_dc.b;
				for (uint32_t k = 0; k < in.first; ++k) {
					terms_rgb[(1 + k) * 3 + 0] = g.sh_1[k].x;
					terms_rgb[(1 + k) * 3 + 1] = g.sh_1[k].y;
					terms_rgb[(1 + k) * 3 + 2] = g.sh_1[k].z;
				}
				for (uint32_t k = 0; k < in.high; ++k) {
					terms_rgb[(1 + in.first + k) * 3 + 0] = high[k].x;
					terms_rgb[(1 + in.first + k) * 3 + 1] = high[k].y;
					terms_rgb[(1 + in.first + k) * 3 + 2] = high[k].z;
				}
				if (!GaussianSHRotation::rotate_terms(sh_rotation, terms_rgb, terms)) {
					FAIL("partial SH band");
					return;
				}
				for (uint32_t k = 0; k < in.first; ++k) {
					g.sh_1[k] = Vector3(terms_rgb[(1 + k) * 3 + 0], terms_rgb[(1 + k) * 3 + 1], terms_rgb[(1 + k) * 3 + 2]);
				}
				for (uint32_t k = 0; k < in.high; ++k) {
					merged.sh.push_back(Vector3(terms_rgb[(1 + in.first + k) * 3 + 0], terms_rgb[(1 + in.first + k) * 3 + 1], terms_rgb[(1 + in.first + k) * 3 + 2]));
				}
			}
			merged.gaussians.push_back(g);
			kept++;
		}
		total_input += in.gaussians.size();
		Dictionary row;
		row["source_index"] = s;
		row["input_splats"] = int64_t(in.gaussians.size());
		row["kept_splats"] = int64_t(kept);
		rows.push_back(row);
		MESSAGE("source ", s, ": kept ", kept, " of ", in.gaussians.size());
	}
	if (merged.gaussians.is_empty()) {
		FAIL("no splats kept: every source was cropped away");
		return;
	}
	if (merged.high && merged.sh.size() != merged.gaussians.size() * merged.high) {
		FAIL("high-order SH count ", merged.sh.size(), " does not match ", merged.gaussians.size(), " x ", merged.high);
		return;
	}
	// Same generous header bounds as the D2 recipe.
	Vector3 lo = merged.gaussians[0].position, hi = lo;
	for (const Gaussian &g : merged.gaussians) {
		const float pad = 1 + 4 * MAX(g.scale.x, MAX(g.scale.y, g.scale.z));
		for (int a = 0; a < 3; ++a) {
			lo[a] = MIN(lo[a], g.position[a] - pad);
			hi[a] = MAX(hi[a], g.position[a] + pad);
		}
	}
	merged.bounds = AABB(lo, hi - lo);
	String reason;
	if (!TestHlodD2RealScan::write_input(out, merged, reason)) {
		FAIL("write_input failed: ", reason);
		return;
	}
	Dictionary report;
	report["schema"] = "godotgs-realscan-compose-report/1";
	report["sources"] = rows;
	report["input_splats"] = int64_t(total_input);
	report["splat_count"] = int64_t(merged.gaussians.size());
	report["sh_degree"] = merged.degree;
	report["bounds_min"] = to_array(lo);
	report["bounds_max"] = to_array(hi);
	report["decoded_sha256"] = TestHlodD2RealScan::canonical_digest(merged.gaussians.ptr(), merged.high ? merged.sh.ptr() : nullptr, merged.gaussians.size(), merged.degree);
	report["output_bytes"] = int64_t(FileAccess::get_size(out));
	Ref<FileAccess> f = FileAccess::open(out.get_basename() + ".tool_report.json", FileAccess::WRITE);
	if (f.is_null()) {
		FAIL("cannot write the compose report next to ", out);
		return;
	}
	f->store_string(JSON::stringify(report, "\t", true, true));
	CHECK(FileAccess::exists(out));
	CHECK(int64_t(report["output_bytes"]) > 0);
	MESSAGE("wrote ", out, " with ", merged.gaussians.size(), " of ", total_input, " splats");
}

TEST_CASE("[GaussianSplatting][RealScanTool] Export baked world node table" * doctest::skip()) {
	const String world_path = OS::get_singleton()->get_environment("GS_REALSCAN_NODES_WORLD");
	const String out_path = OS::get_singleton()->get_environment("GS_REALSCAN_NODES_OUT");
	if (world_path.is_empty() || out_path.is_empty()) {
		FAIL("tool case: set GS_REALSCAN_NODES_WORLD and GS_REALSCAN_NODES_OUT (tests/runtime/realscan/README.md)");
		return;
	}
	Error error = FAILED;
	Ref<GaussianSplatWorld> world = ResourceLoader::load(world_path, "", ResourceFormatLoader::CACHE_MODE_IGNORE, &error);
	if (world.is_null()) {
		FAIL("cannot load ", world_path, " error ", error);
		return;
	}
	const GaussianSplatHlodTree &tree = world->get_hlod_tree();
	if (tree.nodes.is_empty()) {
		FAIL("world has no HLOD tree: ", world_path);
		return;
	}
	Array nodes;
	uint32_t max_depth = 0;
	uint32_t leaves = 0;
	for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
		const GaussianSplatHlodNode &n = tree.nodes[i];
		uint32_t depth = 0;
		for (uint32_t p = n.parent; p != gs_hlod::kNoParent && p < tree.nodes.size() && depth < 64; p = tree.nodes[p].parent) {
			depth++;
		}
		max_depth = MAX(max_depth, depth);
		leaves += n.is_leaf() ? 1u : 0u;
		const AABB box = tree.node_world_aabb(n);
		Array row;
		row.push_back(int64_t(i));
		row.push_back(int64_t(n.height));
		row.push_back(int64_t(depth));
		row.push_back(int64_t(n.get_kind()));
		row.push_back(n.parent == gs_hlod::kNoParent ? int64_t(-1) : int64_t(n.parent));
		row.push_back(int64_t(n.payload_count));
		row.push_back(n.geometric_error);
		row.push_back(box.position.x);
		row.push_back(box.position.y);
		row.push_back(box.position.z);
		row.push_back(box.size.x);
		row.push_back(box.size.y);
		row.push_back(box.size.z);
		row.push_back(int64_t(n.child_count));
		row.push_back(n.radius);
		nodes.push_back(row);
	}
	Dictionary out;
	out["schema"] = "godotgs-realscan-node-table/1";
	out["columns"] = String("id,height,depth,kind,parent,payload_count,geometric_error,min_x,min_y,min_z,size_x,size_y,size_z,child_count,radius").split(",");
	out["nodes"] = nodes;
	out["node_count"] = int64_t(tree.nodes.size());
	out["leaf_count"] = int64_t(leaves);
	out["max_depth"] = int64_t(max_depth);
	out["info"] = tree.get_info();
	Ref<FileAccess> f = FileAccess::open(out_path, FileAccess::WRITE);
	if (f.is_null()) {
		FAIL("cannot write ", out_path);
		return;
	}
	f->store_string(JSON::stringify(out));
	CHECK(tree.nodes.size() > 0);
	MESSAGE("exported ", tree.nodes.size(), " nodes, max depth ", max_depth);
}

TEST_CASE("[GaussianSplatting][RealScanTool] Streaming merge of plain GSQ worlds" * doctest::skip()) {
	const String job_path = OS::get_singleton()->get_environment("GS_REALSCAN_MERGE_JOB");
	if (job_path.is_empty()) {
		FAIL("tool case: set GS_REALSCAN_MERGE_JOB to a merge job (tests/runtime/realscan/README.md)");
		return;
	}
	const Dictionary job = TestHlodD2RealScan::json_file(job_path);
	const String out = job.get("out", "");
	const Array inputs = job.get("inputs", Array());
	if (out.is_empty() || inputs.is_empty()) {
		FAIL("job needs out and inputs: ", job_path);
		return;
	}
	LocalVector<gs_realscan_merge::Input> ins;
	for (int i = 0; i < inputs.size(); ++i) {
		if (inputs[i].get_type() != Variant::DICTIONARY) {
			FAIL("input ", i, " must be an object");
			return;
		}
		const Dictionary d = inputs[i];
		gs_realscan_merge::Input in;
		in.path = d.get("world", "");
		if (in.path.is_empty()) {
			FAIL("input ", i, " needs world");
			return;
		}
		const Array copies = d.get("copies", Array());
		for (int c = 0; c < copies.size(); ++c) {
			const Dictionary cd = copies[c];
			gs_realscan_merge::Copy copy;
			const Variant yaw = cd.get("yaw_deg", 0.0);
			if ((yaw.get_type() != Variant::FLOAT && yaw.get_type() != Variant::INT) || (cd.has("offset") && !vec3(cd["offset"], copy.offset))) {
				FAIL("input ", i, " copy ", c, ": yaw_deg must be a number and offset [x, y, z]");
				return;
			}
			copy.yaw_deg = float(yaw);
			in.copies.push_back(copy);
		}
		ins.push_back(in);
	}
	Dictionary report;
	report["schema"] = "godotgs-realscan-merge-report/1";
	String reason;
	const uint64_t t0 = OS::get_singleton()->get_ticks_usec();
	if (gs_realscan_merge::merge(ins, out, report, reason) != OK) {
		FAIL("merge failed: ", reason);
		return;
	}
	const uint64_t t1 = OS::get_singleton()->get_ticks_usec();
	const Error verify_error = gs_realscan_merge::verify(ins, out, report, reason);
	report["merge_wall_s"] = double(t1 - t0) / 1e6;
	report["verify_wall_s"] = double(OS::get_singleton()->get_ticks_usec() - t1) / 1e6;
	if (verify_error != OK) {
		report["verify_status"] = "not_run";
		report["verify_not_run_reason"] = reason;
	}
	if (!gs_realscan_merge::write_report(out, report)) {
		FAIL("cannot write the merge report next to ", out);
		return;
	}
	MESSAGE("merged ", int64_t(report["splat_count"]), " splats; verify ", String(report["verify_status"]), ": paired ",
			int64_t(report.get("verify_paired", 0)), ", unpaired ", int64_t(report.get("verify_unpaired", 0)), ", outside tolerance ",
			int64_t(report.get("verify_outside_tolerance", 0)));
	if (verify_error != OK) {
		FAIL("verify could not run: ", reason);
		return;
	}
	CHECK(String(report["verify_status"]) == "within_tolerance");
}

} // namespace TestRealScanWorldTool
