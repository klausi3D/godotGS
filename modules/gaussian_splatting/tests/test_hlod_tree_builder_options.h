#pragma once

// What the offline tree builder takes over from a source, and the options that say otherwise: the parameters of the codec, the
// metadata of the world, and islands that stay in it.

#include "test_macros.h"

#ifdef TOOLS_ENABLED

#include "test_world_import_out_of_core.h"

namespace TestHlodTreeBuilderOptions {

using TestHlodD2AutoTree::bound_build;
using TestHlodD2AutoTree::directory_empty;
using TestHlodD2AutoTree::json_file;
using TestHlodRawV3AutoTree::Dir;
using TestHlodRawV3AutoTree::make_splats;
using TestHlodRawV3AutoTree::Splats;
using TestHlodRawV3AutoTree::text;
using TestWorldImportOutOfCore::leaf_payloads;
using TestWorldImportOutOfCore::package_records;
using TestWorldImportOutOfCore::Record;
using TestWorldImportOutOfCore::regions_only;
using TestWorldImportOutOfCore::same_splats;
using TestWorldImportOutOfCore::source_records;
using TestWorldImportOutOfCore::write_plain;

#define OPTION_NEED(condition) \
	do { \
		if (!(condition)) { \
			FAIL("tree builder options precondition failed: ", #condition); \
			return; \
		} \
	} while (0)

inline Dictionary manifest_of(const String &p_package) {
	return json_file(gs_world_generator::manifest_path_for(p_package));
}

// The largest difference of a spherical harmonics coefficient between the leaves of two packages of the same tree.
inline bool worst_sh_error(const String &p_exact, const String &p_package, double &r_worst) {
	LocalVector<Gaussian> a, b;
	LocalVector<Vector3> a_sh, b_sh;
	LocalVector<uint32_t> a_counts, b_counts;
	uint32_t a_codec = 99, b_codec = 99;
	if (!leaf_payloads(p_exact, a, a_sh, a_counts, a_codec) || !leaf_payloads(p_package, b, b_sh, b_counts, b_codec) || a.is_empty() ||
			a.size() != b.size() || a_sh.size() != b_sh.size() || a_sh.is_empty() || a_codec != 0 || b_codec == 0) {
		return false;
	}
	r_worst = 0.0;
	for (uint32_t i = 0; i < a_sh.size(); ++i) {
		r_worst = MAX(r_worst, double((a_sh[i] - b_sh[i]).abs()[(a_sh[i] - b_sh[i]).abs().max_axis_index()]));
	}
	return true;
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] Tree builder packs GSQ with the parameters it is given, and with the default ones as before") {
	Dir dir;
	OPTION_NEED(dir.make());
	OPTION_NEED(write_plain(make_splats(20000, true), dir.input, false, regions_only()));
	const String exact = dir.dir.path_join("exact.gsplatworld"), usual = dir.dir.path_join("usual.gsplatworld");
	const String named = dir.dir.path_join("named.gsplatworld"), fine = dir.dir.path_join("fine.gsplatworld");
	Dictionary options = dir.options(2);
	OPTION_NEED(int(bound_build(dir.input, exact, options).get("error", FAILED)) == OK);
	options["codec"] = "gsq";
	const Dictionary usual_report = bound_build(dir.input, usual, options);
	OPTION_NEED(int(usual_report.get("error", FAILED)) == OK);
	const gs_world_writer::CodecParams defaults = gs_world_writer::gsq_v2_codec_params();
	Dictionary params;
	params["sh_bits"] = Array{ defaults.sh_bits[0], defaults.sh_bits[1], defaults.sh_bits[2] };
	params["opacity_bits"] = defaults.opacity_bits;
	params["zstd_level"] = defaults.zstd_level;
	params["pos_step_m"] = double(defaults.pos_step_m);
	options["codec_params"] = params;
	const Dictionary named_report = bound_build(dir.input, named, options);
	CHECK_MESSAGE(int(named_report.get("error", FAILED)) == OK, text(named_report));
	// Naming the default values changes nothing, not even the key.
	CHECK(FileAccess::get_sha256(named) == FileAccess::get_sha256(usual));
	CHECK(String(named_report.get("tree_sha", "a")) == String(usual_report.get("tree_sha", "b")));
	Dictionary eight;
	eight["sh_bits"] = Array{ 8, 8, 8 };
	options["codec_params"] = eight; // The others keep their default.
	const Dictionary fine_report = bound_build(dir.input, fine, options);
	CHECK_MESSAGE(int(fine_report.get("error", FAILED)) == OK, text(fine_report));
	OPTION_NEED(int(fine_report.get("error", FAILED)) == OK);
	CHECK(String(fine_report.get("tree_sha", "a")) != String(usual_report.get("tree_sha", "a")));
	const Dictionary manifest = manifest_of(fine), codec = manifest.get("codec", Dictionary());
	CHECK(String(manifest.get("tree_sha", "")) == TestHlodD2AutoTree::tree_sha(manifest));
	const Array bits = codec.get("sh_bits", Array());
	OPTION_NEED(bits.size() == 3);
	for (int band = 0; band < 3; ++band) { CHECK(double(bits[band]) == 8.0); }
	CHECK(double(codec.get("opacity_bits", 0)) == double(defaults.opacity_bits));
	CHECK(double(codec.get("pos_step_m", 0)) == double(defaults.pos_step_m));
	double usual_error = 0.0, fine_error = 0.0;
	OPTION_NEED((worst_sh_error(exact, usual, usual_error) && worst_sh_error(exact, fine, fine_error)));
	MESSAGE("largest SH error: 6/5/5 bits ", usual_error, ", 8 bits ", fine_error);
	CHECK(fine_error > 0.0); // It is packed at all.
	CHECK(fine_error < usual_error / 4.0); // 31 and 63 steps became 255.
	CHECK(directory_empty(dir.scratch));
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] Tree builder takes over the metadata of a world, except the identity of a generated file") {
	Dir dir;
	OPTION_NEED(dir.make());
	Dictionary metadata = regions_only(), nested, generator;
	nested["spawn"] = Array{ 1, 2.5, -3 };
	nested["night"] = true;
	metadata["level"] = nested;
	metadata["note"] = String::utf8("h\u00fctte");
	metadata["fields"] = 7; // A project may call a key like that; it is not the PLY side data.
	metadata["gs_ply"] = "not ours either";
	generator["gen_sha"] = "0123";
	metadata["gs_generator"] = generator;
	bool gsq = false, volumes = false;
	SUBCASE("uncompressed") {}
	SUBCASE("GSQ") { gsq = true; }
	SUBCASE("uncompressed, with volumes") { volumes = true; }
	OPTION_NEED(write_plain(make_splats(5000, true), dir.input, gsq, metadata));
	Dictionary options = dir.options(1);
	if (volumes) {
		Dictionary wind;
		wind["kind"] = "wind";
		wind["path"] = "Root/Wind";
		wind["wind_weight"] = 0.5;
		wind["size"] = Array{ 40, 40, 40 };
		options["volumes"] = Array{ wind };
	}
	const String output = dir.dir.path_join("tree.gsplatworld");
	const Dictionary report = bound_build(dir.input, output, options);
	CHECK_MESSAGE(int(report.get("error", FAILED)) == OK, text(report));
	OPTION_NEED(int(report.get("error", FAILED)) == OK);
	std::vector<Record> records;
	GaussianSplatHlodPagedSource::Info info;
	Dictionary kept;
	OPTION_NEED(package_records(output, records, info, kept));
	CHECK(records.size() == 5000);
	CHECK_FALSE(kept.has("gs_generator"));
	CHECK_FALSE(kept.has("gs_ply_semantics"));
	metadata.erase("gs_generator");
	// Both went through JSON, which knows one kind of number.
	const auto as_json = [](const Dictionary &p_metadata) { return JSON::stringify(JSON::parse_string(JSON::stringify(p_metadata))); };
	CHECK_MESSAGE(as_json(kept) == as_json(metadata), JSON::stringify(kept));
	if (gsq || volumes) {
		return;
	}
	// The builder in memory keeps the same keys, so both write the same file.
	ResourceFormatLoaderGaussianSplatWorld loader;
	OPTION_NEED(write_plain(make_splats(5000, true), dir.input, false, metadata));
	OPTION_NEED(int(bound_build(dir.input, output, options).get("error", FAILED)) == OK);
	Error error = FAILED;
	const Ref<GaussianSplatWorld> world = loader.load_resident(dir.input, &error);
	const String in_memory = dir.dir.path_join("in_memory.gsplatworld");
	OPTION_NEED((world.is_valid() && world->bake_hlod() == OK && world->save_hlod_paged(in_memory) == OK));
	CHECK(FileAccess::get_sha256(in_memory) == FileAccess::get_sha256(output));
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] Tree builder keeps marked islands in the world when it is told to, whatever the source") {
	Dir dir;
	OPTION_NEED(dir.make());
	Splats splats = make_splats(20000, true);
	int64_t fields = 4;
	bool gsq = false;
	SUBCASE("uncompressed") {}
	SUBCASE("GSQ") { gsq = true; }
	SUBCASE("GSQ, with regions from the same side data") {
		gsq = true;
		fields = 5;
	}
	for (uint32_t i = 0; i < 20000 && fields == 5; i += 2) { splats.gaussians[i].semantic = gaussian_pack_semantic(1, 0); }
	PackedInt32Array ids;
	ids.resize_initialized(20000);
	for (int i = 0; i < 6000; ++i) { ids.set(7000 + i, 1 + i / 3000); }
	Dictionary side, metadata = regions_only();
	side["fields"] = fields;
	side["island_ids"] = ids;
	metadata["gs_ply_semantics"] = side;
	OPTION_NEED(write_plain(splats, dir.input, gsq, metadata));
	Dictionary options = dir.options(2);
	const String output = dir.dir.path_join("tree.gsplatworld"), islands = output.get_basename() + ".islands";
	const Dictionary cut = bound_build(dir.input, output, options);
	CHECK_MESSAGE(int(cut.get("error", FAILED)) == OK, text(cut));
	std::vector<Record> source, stored;
	GaussianSplatHlodPagedSource::Info info;
	Dictionary kept;
	OPTION_NEED((source_records(dir.input, source) && package_records(output, stored, info, kept)));
	CHECK(stored.size() == 14000); // As before without the option: two files with the rest.
	CHECK(DirAccess::get_files_at(islands).size() == 2);
	CHECK_FALSE(cut.has("ignored_island_splats"));
	TestHlodD2AutoTree::remove_tree(islands);

	options["ignore_island_marks"] = true;
	const Dictionary whole = bound_build(dir.input, output, options);
	CHECK_MESSAGE(int(whole.get("error", FAILED)) == OK, text(whole));
	OPTION_NEED(int(whole.get("error", FAILED)) == OK);
	CHECK(int64_t(whole.get("ignored_island_splats", 0)) == 6000);
	kept = Dictionary();
	stored.clear();
	OPTION_NEED(package_records(output, stored, info, kept));
	CHECK(same_splats(source, stored));
	CHECK_FALSE(kept.has("gs_ply_semantics"));
	CHECK(Array(kept.get("islands", Array())).is_empty());
	CHECK(Array(kept.get("regions", Array())).size() == 2);
	CHECK_FALSE(DirAccess::dir_exists_absolute(islands));
	const Dictionary manifest = manifest_of(output);
	CHECK(String(manifest.get("tree_sha", "")) == TestHlodD2AutoTree::tree_sha(manifest));
	CHECK(String(whole.get("tree_sha", "a")) != String(cut.get("tree_sha", "a"))); // Another package, so another key.
	CHECK(directory_empty(dir.scratch));
}

#undef OPTION_NEED

} // namespace TestHlodTreeBuilderOptions

#endif // TOOLS_ENABLED
