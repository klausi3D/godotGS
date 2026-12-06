#pragma once

// The out-of-core route for large worlds (#1549, #1471) on synthetic tiles: several plain GSQ
// tiles -> streaming merge (gs_realscan_merge.h, the code the real-scan tool runs) -> plain GSQ
// world -> GaussianSplatHlodAutoTree::build() -> paged V4 package -> ResourceLoader.
// The GPU half (the merged package draws on the present target through the HLOD route) is in
// test_hlod_present_target_gpu.cpp.
//
// The merge re-encodes every GSQ page, so its output is not bit-identical to its inputs. The
// verification therefore checks each splat against the GSQ quantization tolerance, and the
// forcing controls below show it fails closed: a moved splat, a changed colour, a changed SH
// coefficient, a wrong copy transform and a missing input each read as "mismatch".

#include "test_macros.h"

#include "gs_realscan_merge.h"

#include "../core/gaussian_splat_world.h"
#include "core/io/dir_access.h"
#include "core/io/resource_loader.h"
#include "core/os/os.h"

namespace TestRealScanMerge {

struct Tiles {
	String dir;
	LocalVector<String> files;
	LocalVector<gs_realscan_merge::Input> inputs;
	uint64_t splats = 0; // over all copies

	// Three tiles (5000, 3000 and 4500 splats; two span two chunks), the second also as a copy
	// turned 90 degrees and moved 8 m.
	bool create(String &r_reason) {
		static uint32_t sequence = 0;
		dir = OS::get_singleton()->get_temp_path().path_join("gs_realscan_merge_" + itos(OS::get_singleton()->get_ticks_usec()) + "_" + itos(sequence++));
		if (DirAccess::make_dir_recursive_absolute(dir.path_join("scratch")) != OK) {
			r_reason = "cannot create " + dir;
			return false;
		}
		const uint32_t counts[3] = { 5000, 3000, 4500 };
		for (uint32_t t = 0; t < 3; ++t) {
			const String path = dir.path_join(vformat("tile_%d.gsplatworld", t));
			files.push_back(path);
			if (!gs_realscan_merge::write_synthetic_tile(path, 11 + t, Vector3(float(t) * 3.0f - 3.0f, 0.5f, -2.0f), 1.2f, counts[t], r_reason)) {
				return false;
			}
			gs_realscan_merge::Input in;
			in.path = path;
			splats += counts[t];
			if (t == 1) {
				in.copies.push_back(gs_realscan_merge::Copy());
				gs_realscan_merge::Copy turned;
				turned.yaw_deg = 90.0f;
				turned.offset = Vector3(0.0f, 0.0f, 8.0f);
				in.copies.push_back(turned);
				splats += counts[t];
			}
			inputs.push_back(in);
		}
		return true;
	}
	String path(const String &p_name) const { return dir.path_join(p_name); }

	~Tiles() {
		if (dir.is_empty()) {
			return;
		}
		Ref<DirAccess> scratch = DirAccess::open(dir.path_join("scratch"));
		if (scratch.is_valid()) {
			for (const String &name : scratch->get_files()) {
				DirAccess::remove_absolute(dir.path_join("scratch").path_join(name));
			}
		}
		DirAccess::remove_absolute(dir.path_join("scratch"));
		Ref<DirAccess> d = DirAccess::open(dir);
		if (d.is_valid()) {
			for (const String &name : d->get_files()) {
				DirAccess::remove_absolute(dir.path_join(name));
			}
		}
		DirAccess::remove_absolute(dir);
	}
};

#define MERGE_NEED(condition, ...) \
	do { \
		if (!(condition)) { \
			FAIL(__VA_ARGS__); \
			return; \
		} \
	} while (0)

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][RealScanMerge] streaming merge keeps every splat within the GSQ tolerance and bakes a paged V4 world") {
	Tiles tiles;
	String reason;
	MERGE_NEED(tiles.create(reason), "synthetic tiles: ", reason);
	const String out = tiles.path("merged.gsplatworld");
	Dictionary report;
	MERGE_NEED(gs_realscan_merge::merge(tiles.inputs, out, report, reason) == OK, "merge: ", reason);
	CHECK(int64_t(report["splat_count"]) == int64_t(tiles.splats));
	MERGE_NEED(gs_realscan_merge::verify(tiles.inputs, out, report, reason) == OK, "verify could not run: ", reason);
	MESSAGE("verify: ", JSON::stringify(report.get("verify_error", Dictionary())));
	CHECK(String(report["verify_status"]) == "within_tolerance");
	CHECK(int64_t(report["verify_output_splats"]) == int64_t(tiles.splats));
	CHECK(int64_t(report["verify_paired"]) == int64_t(tiles.splats));
	CHECK(int64_t(report["verify_unpaired"]) == 0);
	CHECK(int64_t(report["verify_outside_tolerance"]) == 0);
	// Four copies: tiles 0, 1, 1 turned, 2, each verified, the turned copy included.
	const Array copies = report.get("verify_copies", Array());
	MERGE_NEED(copies.size() == 4, "expected 4 verified copies, got ", copies.size());
	CHECK_FALSE(bool(Dictionary(copies[2])["identity"]));
	CHECK(int64_t(Dictionary(copies[2])["paired"]) == 3000);
	const Dictionary errors = report["verify_error"];
	for (int f = 0; f < gs_realscan_merge::F_COUNT; ++f) {
		const Dictionary field = errors[gs_realscan_merge::field_name(f)];
		INFO(gs_realscan_merge::field_name(f));
		CHECK(double(field["max_in_tolerance_units"]) <= 1.0);
		CHECK(int64_t(field["count"]) == int64_t(tiles.splats));
	}
	// A re-encode is lossy: the colours move, so the check is not reading identical data.
	CHECK(double(Dictionary(errors["sh_dc"])["max"]) > 0.0);

	// Bake out of core into a paged V4 package and load it the way a scene does.
	const String v4 = tiles.path("merged_v4.gsplatworld");
	const Dictionary bake = gs_realscan_merge::bake_paged(out, v4, tiles.path("scratch"));
	MERGE_NEED(int(bake.get("error", FAILED)) == OK, "auto-tree build: ", String(bake.get("reason", "")));
	Error error = FAILED;
	const Ref<GaussianSplatWorld> world = ResourceLoader::load(v4, "", ResourceFormatLoader::CACHE_MODE_IGNORE, &error);
	MERGE_NEED(error == OK && world.is_valid(), "the V4 package did not load, error ", int(error));
	CHECK(world->has_hlod_paged_source());
	CHECK_FALSE(world->has_resident_gaussian_data());
	const GaussianSplatHlodTree &tree = world->get_hlod_tree();
	MERGE_NEED(!tree.nodes.is_empty(), "the loaded package has no HLOD tree");
	uint64_t leaf_splats = 0;
	for (const GaussianSplatHlodNode &node : tree.nodes) {
		leaf_splats += node.is_leaf() ? node.payload_count : 0u;
	}
	// The leaves hold the source splats: none was lost between the tiles and the package.
	CHECK(leaf_splats == tiles.splats);
	CHECK(int64_t(bake.get("node_count", 0)) == int64_t(tree.nodes.size()));
	DirAccess::remove_absolute(out.get_basename() + ".merge_report.json");
	DirAccess::remove_absolute(v4.get_basename() + ".manifest.json");
}

struct Perturbation {
	uint64_t chunk = 0;
	uint32_t splat = 0;
	int what = 0; // 0 position, 1 colour, 2 high-order SH, 3 opacity
};

static void perturb(gs_hlod::TiledBakeChunk &r_chunk, uint64_t p_chunk, void *p_user) {
	const Perturbation &p = *static_cast<const Perturbation *>(p_user);
	if (p_chunk != p.chunk || p.splat >= r_chunk.gaussians.size()) {
		return;
	}
	Gaussian &g = r_chunk.gaussians[p.splat];
	switch (p.what) {
		case 0:
			g.position.y += 0.002f; // 2 mm: far past a step of these 2.4 m pages (16 bits: ~37 um)
			break;
		case 1:
			g.sh_dc.g += 0.05f;
			break;
		case 2:
			r_chunk.sh_high_order[uint64_t(p.splat) * 12 + 7].z += 0.05f;
			break;
		default:
			g.opacity = MIN(1.0f, g.opacity + 0.01f);
			break;
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][RealScanMerge] verification fails closed on a changed splat, a wrong copy and a missing input; a tile with world metadata is refused") {
	Tiles tiles;
	String reason;
	MERGE_NEED(tiles.create(reason), "synthetic tiles: ", reason);
	const char *names[4] = { "position", "colour", "high-order SH", "opacity" };
	for (int what = 0; what < 4; ++what) {
		INFO(names[what]);
		Perturbation p;
		p.chunk = 3; // output chunks: tile 0 -> 0, 1; tile 1 -> 2; tile 1 turned -> 3; tile 2 -> 4, 5
		p.splat = 1234;
		p.what = what;
		const String out = tiles.path(vformat("mutated_%d.gsplatworld", what));
		Dictionary report;
		MERGE_NEED(gs_realscan_merge::merge(tiles.inputs, out, report, reason, perturb, &p) == OK, "merge: ", reason);
		MERGE_NEED(gs_realscan_merge::verify(tiles.inputs, out, report, reason) == OK, "verify could not run: ", reason);
		CHECK(String(report["verify_status"]) == "mismatch");
		// Exactly the one changed splat: unpaired, or paired with an attribute past its tolerance.
		CHECK(int64_t(report["verify_outside_tolerance"]) + int64_t(report["verify_unpaired"]) == 1);
		DirAccess::remove_absolute(out);
	}

	const String out = tiles.path("merged.gsplatworld");
	Dictionary report;
	MERGE_NEED(gs_realscan_merge::merge(tiles.inputs, out, report, reason) == OK, "merge: ", reason);
	MERGE_NEED(gs_realscan_merge::verify(tiles.inputs, out, report, reason) == OK, "verify could not run: ", reason);
	CHECK(String(report["verify_status"]) == "within_tolerance");

	// The turned copy checked as if it were not turned.
	LocalVector<gs_realscan_merge::Input> wrong_copy = tiles.inputs;
	wrong_copy[1].copies[1].yaw_deg = 0.0f;
	Dictionary wrong;
	MERGE_NEED(gs_realscan_merge::verify(wrong_copy, out, wrong, reason) == OK, "verify could not run: ", reason);
	CHECK(String(wrong["verify_status"]) == "mismatch");
	CHECK(int64_t(wrong["verify_paired"]) < int64_t(tiles.splats));

	// The output checked against one input fewer.
	LocalVector<gs_realscan_merge::Input> fewer = tiles.inputs;
	fewer.remove_at(2);
	Dictionary missing;
	MERGE_NEED(gs_realscan_merge::verify(fewer, out, missing, reason) == OK, "verify could not run: ", reason);
	CHECK(String(missing["verify_status"]) == "mismatch");
	DirAccess::remove_absolute(out);
	DirAccess::remove_absolute(out.get_basename() + ".merge_report.json");

	// A tile with semantic world metadata (here a region manifest) is refused, not merged without it.
	Dictionary region;
	region["id"] = 1;
	region["name"] = "reef_a";
	Array regions;
	regions.push_back(region);
	Dictionary metadata;
	metadata["regions"] = regions;
	const String tagged = tiles.path("tagged.gsplatworld");
	MERGE_NEED(gs_realscan_merge::write_synthetic_tile(tagged, 99, Vector3(), 1.0f, 1000, reason, 1, metadata), "tagged tile: ", reason);
	LocalVector<gs_realscan_merge::Input> with_metadata = tiles.inputs;
	with_metadata[0].path = tagged;
	Dictionary refused;
	reason = String();
	CHECK(gs_realscan_merge::merge(with_metadata, tiles.path("refused.gsplatworld"), refused, reason) != OK);
	CHECK_MESSAGE(reason.begins_with("merge_metadata_unsupported"), reason);
	CHECK_FALSE(FileAccess::exists(tiles.path("refused.gsplatworld")));
}

} // namespace TestRealScanMerge
