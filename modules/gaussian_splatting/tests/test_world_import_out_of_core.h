#pragma once

// 2.2b, 2.3, 2.8: the world importer's default output, a paged V4 package, over every source kind; its out-of-core build; the
// check that tells which worlds the HLOD route cannot draw (node warnings, export preflight). Host only, synthetic worlds and
// the captured version 1 and 2 files. More on the in-memory path is in test_hlod_paged_package.cpp, the builder in
// test_hlod_d2_auto_tree.h and test_hlod_raw_v3_auto_tree.h, whose fixtures are used here.
// [WorldIO] alone selects the CPU lane; [Importer] would run these cases, a minute and a half, in a second lane too.
#ifdef TOOLS_ENABLED

#include "test_hlod_raw_v3_auto_tree.h"
#include "test_macros.h"

#include "../animation/animation_state_machine.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gs_vector_alloc.h"
#include "../editor/gaussian_world_export_plugin.h"
#include "../io/gs_world_writer.h"
#include "../io/resource_importer_gsplatworld.h"
#include "../lod/hlod_auto_route.h"
#include "../lod/hlod_resident_auto_tree.h"
#include "../io/gs_world_rewrite.h"
#include "../lod/hlod_world_route_check.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "gs_realscan_merge.h"
#include "core/io/config_file.h"
#include "core/io/resource_saver.h"
#include "core/object/worker_thread_pool.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "scene/resources/packed_scene.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace TestWorldImportOutOfCore {

using TestHlodD2AutoTree::directory_names;
using TestHlodRawV3AutoTree::Dir;
using TestHlodRawV3AutoTree::HeapPeak;
using TestHlodRawV3AutoTree::make_splats;
using TestHlodRawV3AutoTree::peek;
using TestHlodRawV3AutoTree::poke;
using TestHlodRawV3AutoTree::Saver;
using TestHlodRawV3AutoTree::Splats;

#define IMPORT_NEED(condition) \
	do { \
		if (!(condition)) { \
			FAIL("world import precondition failed: ", #condition); \
			return; \
		} \
	} while (0)

struct ImportErrors {
	ErrorHandlerList handler;
	String all;
	static void record(void *p_user, const char *, const char *, int, const char *p_error, const char *p_message, bool, ErrorHandlerType p_type) {
		if (p_type == ERR_HANDLER_ERROR) {
			static_cast<ImportErrors *>(p_user)->all += String::utf8(p_error) + String::utf8(p_message) + "\n";
		}
	}
	ImportErrors() {
		handler.errfunc = record;
		handler.userdata = this;
		add_error_handler(&handler);
	}
	~ImportErrors() { remove_error_handler(&handler); }
};

struct ImportWarnings {
	ErrorHandlerList handler;
	String all;
	static void record(void *p_user, const char *, const char *, int, const char *p_error, const char *p_message, bool, ErrorHandlerType p_type) {
		if (p_type == ERR_HANDLER_WARNING) {
			static_cast<ImportWarnings *>(p_user)->all += String::utf8(p_error) + String::utf8(p_message) + "\n";
		}
	}
	ImportWarnings() {
		handler.errfunc = record;
		handler.userdata = this;
		add_error_handler(&handler);
	}
	~ImportWarnings() { remove_error_handler(&handler); }
};

// Sends sources of every size out of core, so a small world exercises that builder.
struct OutOfCoreOnly {
	OutOfCoreOnly() { ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(0); }
	~OutOfCoreOnly() { ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(-1); }
};

// Every build of a package finds the drive full.
struct BuildsOnFullDisk {
	int builds = 0;
	BuildsOnFullDisk() { gs_world_rewrite::set_disk_full_for_test(&builds); }
	~BuildsOnFullDisk() { gs_world_rewrite::set_disk_full_for_test(nullptr); }
};

// Treats GSQ sources of every size as large ones, which are packed as GSQ again.
struct GsqStaysGsq {
	GsqStaysGsq() { ResourceImporterGSplatWorld::set_lossless_gsq_bytes_for_test(0); }
	~GsqStaysGsq() { ResourceImporterGSplatWorld::set_lossless_gsq_bytes_for_test(-1); }
};

inline Dictionary regions_only() {
	Dictionary metadata;
	metadata["regions"] = TestHlodRawV3AutoTree::region_metadata()["regions"];
	return metadata;
}

// More than the 16 MiB that a package takes.
inline Dictionary too_much_metadata() {
	Dictionary metadata = regions_only();
	metadata["note"] = String("x").repeat(17 << 20);
	return metadata;
}

// Writes the splats in file order in chunks of 4096, uncompressed or as GSQ v2 pages, without a resident world.
inline bool write_plain(const Splats &p_splats, const String &p_path, bool p_gsq, const Dictionary &p_metadata, bool p_2d = false,
		const gs_world_writer::CodecParams &p_gsq_codec = gs_world_writer::gsq_v2_codec_params()) {
	AABB bounds(p_splats.gaussians[0].position, Vector3());
	for (const Gaussian &g : p_splats.gaussians) {
		bounds.expand_to(g.position);
	}
	bounds = bounds.grow(1.0f);
	const uint32_t count = p_splats.gaussians.size();
	gs_world_writer::PlainSpec spec;
	spec.splat_count = count;
	spec.sh_degree = p_splats.high > 0 ? 3 : 0;
	spec.sh_first_order = p_splats.high > 0 ? 3 : 0;
	spec.sh_high_order = p_splats.high;
	spec.is_2d = p_2d;
	spec.bounds = bounds;
	spec.chunk_count = (count + 4095u) / 4096u;
	spec.write_chunk_table = true;
	spec.metadata = p_metadata;
	gs_world_writer::Writer writer;
	Error error = writer.begin_plain(p_path, spec, p_gsq ? p_gsq_codec : gs_world_writer::CodecParams(),
			gs_world_writer::SourceMode::REITERABLE, gs_world_writer::Limits::unbounded());
	while (error == OK && writer.current_pass() != gs_world_writer::Writer::kNoPass) {
		for (uint32_t first = 0; first < count && error == OK; first += 4096u) {
			gs_world_writer::ChunkDesc desc;
			desc.bounds = bounds;
			desc.center = bounds.get_center();
			desc.radius = bounds.size.length() * 0.5f;
			error = writer.append_chunk(desc, p_splats.gaussians.ptr() + first,
					p_splats.high > 0 ? p_splats.sh.ptr() + uint64_t(first) * p_splats.high : nullptr, MIN(4096u, count - first));
		}
	}
	return error == OK && writer.finalize() == OK;
}

inline Error import_with_options(const String &p_source, const String &p_output, const HashMap<StringName, Variant> &p_options, Dictionary *r_metadata = nullptr) {
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	Variant metadata;
	const Error error = importer->import(ResourceUID::INVALID_ID, p_source, p_output.get_basename(), p_options, nullptr, nullptr, &metadata);
	if (r_metadata && metadata.get_type() == Variant::DICTIONARY) {
		*r_metadata = metadata;
	}
	return error;
}

// The options of a new import, as the editor passes them: the defaults the importer offers.
inline HashMap<StringName, Variant> default_options() {
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	List<ResourceImporter::ImportOption> offered;
	importer->get_import_options(String(), &offered, 0);
	HashMap<StringName, Variant> options;
	for (const ResourceImporter::ImportOption &option : offered) {
		options[option.option.name] = option.default_value;
	}
	return options;
}

inline Error import_paged(const String &p_source, const String &p_output, Dictionary *r_metadata = nullptr) {
	return import_with_options(p_source, p_output, default_options(), r_metadata);
}

// What versions 1 to 7 of the importer wrote: the source with a tree, streamed from the file. No route draws it.
inline Error write_old_import(const String &p_source, const String &p_output) {
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error error = FAILED;
	Ref<GaussianSplatWorld> world = loader.load_resident(p_source, &error);
	if (error == OK && world.is_valid() && !world->has_hlod_tree()) {
		error = world->bake_hlod();
	}
	return error != OK || world.is_null() ? ERR_INVALID_DATA : Saver().save_with_payload_mode(world, p_output, Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED);
}

inline Ref<GaussianSplatWorld> load_world(const String &p_path) {
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error error = FAILED;
	Ref<GaussianSplatWorld> world = loader.load(p_path, "", &error);
	return error == OK ? world : Ref<GaussianSplatWorld>();
}

// What is wrong with the empty world that stands for a failed import and with the metadata of that import; empty if nothing is.
inline String stand_in_faults(const String &p_output, const String &p_source, const Dictionary &p_md, const String &p_reason, bool p_temporary) {
	String faults;
	const auto need = [&](bool p_ok, const String &p_what) { faults += p_ok ? String() : p_what + "; "; };
	need(!p_md.has("output_format"), "output_format " + String(p_md.get("output_format", "")));
	need(String(p_md.get("hlod_skip_reason", "")) == "import_failed", "hlod_skip_reason " + String(p_md.get("hlod_skip_reason", "")));
	need(String(p_md.get("paged_v4_refusal", "")).contains(p_reason), "paged_v4_refusal " + String(p_md.get("paged_v4_refusal", "")));
	need(!bool(p_md.get("paged_v4", true)) && !bool(p_md.get("kept_previous_import", true)), "paged_v4 or kept_previous_import");
	need(int64_t(p_md.get("splat_count", -1)) == 0, "splat_count");
	const Ref<GaussianSplatWorld> world = load_world(p_output);
	if (world.is_null()) {
		return faults + "the file does not load";
	}
	need(world->get_splat_count() == 0u, "it has splats");
	need(gs_hlod_world_route_check::find(**world) == gs_hlod_world_route_check::Problem::IMPORT_FAILED, "the route check does not know it");
	// As a script in a game reads it.
	const Dictionary failure = world->get_metadata().get("gs_import_failure", Dictionary());
	need(String(failure.get("source", "")) == p_source, "source " + String(failure.get("source", "")));
	need(String(failure.get("reason", "")).contains(p_reason), "reason " + String(failure.get("reason", "")));
	need(!String(failure.get("remedy", "")).is_empty(), "no remedy");
	need(int(failure.get("error", OK)) != OK, "no error");
	need(bool(failure.get("temporary", !p_temporary)) == p_temporary, "temporary");
	return faults;
}
#define CHECK_STAND_IN(m_output, m_md, m_reason, m_temporary) \
	CHECK_MESSAGE(stand_in_faults(m_output, dir.input, m_md, m_reason, m_temporary).is_empty(), stand_in_faults(m_output, dir.input, m_md, m_reason, m_temporary))

// One splat with its position apart: the tree moves leaf centres by at most a rounding step, every other byte is kept.
struct Record {
	Vector3 position;
	std::vector<uint8_t> rest;
	void set(const Gaussian &p_g, const Vector3 *p_sh, uint32_t p_high) {
		position = p_g.position;
		Gaussian g = p_g;
		g.position = Vector3();
		rest.resize(sizeof(Gaussian) + p_high * sizeof(Vector3));
		std::memcpy(rest.data(), &g, sizeof(Gaussian));
		if (p_high > 0) {
			std::memcpy(rest.data() + sizeof(Gaussian), p_sh, p_high * sizeof(Vector3));
		}
	}
	bool operator<(const Record &p_other) const { return rest < p_other.rest; }
};

inline bool source_records(const String &p_path, std::vector<Record> &r_records) {
	Error error = FAILED;
	String reason;
	const std::unique_ptr<AutoTreeSource> source = open_auto_tree_source(p_path, error, &reason, UINT64_MAX, UINT64_MAX);
	if (!source || error != OK) {
		return false;
	}
	const uint32_t high = source->get_info().sh_high_order_count;
	for (uint32_t c = 0; c < source->get_info().chunk_count; ++c) {
		gs_hlod::TiledBakeChunk chunk;
		if (source->read_chunk(c, chunk, &reason) != OK) {
			return false;
		}
		for (uint32_t i = 0; i < chunk.gaussians.size(); ++i) {
			r_records.emplace_back();
			r_records.back().set(chunk.gaussians[i], chunk.sh_high_order.ptr() + size_t(i) * high, high);
		}
	}
	std::sort(r_records.begin(), r_records.end());
	return true;
}

inline bool package_records(const String &p_path, std::vector<Record> &r_records, GaussianSplatHlodPagedSource::Info &r_info, Dictionary &r_metadata) {
	Ref<GaussianSplatHlodPagedSource> paged;
	paged.instantiate();
	GaussianSplatHlodTree tree;
	String reason;
	if (paged->open(p_path, tree, r_metadata, reason) != OK) {
		return false;
	}
	r_info = paged->get_info();
	for (uint32_t n = 0; n < tree.nodes.size(); ++n) {
		if (tree.nodes[n].child_count != 0) {
			continue;
		}
		Vector<Gaussian> gaussians;
		Vector<Vector3> sh;
		if (paged->read_node_payload(n, gaussians, sh, reason) != OK) {
			return false;
		}
		for (uint32_t i = 0; i < gaussians.size(); ++i) {
			r_records.emplace_back();
			r_records.back().set(gaussians[i], sh.ptr() + size_t(i) * r_info.sh_high_order, r_info.sh_high_order);
		}
	}
	std::sort(r_records.begin(), r_records.end());
	return true;
}

inline PackedStringArray names(const String &p_dir) {
	PackedStringArray out;
	directory_names(p_dir, out);
	return out;
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] paged V4 import out of core keeps every field of an uncompressed source") {
	const OutOfCoreOnly out_of_core;
	bool mode_2d = false;
	uint32_t high = 12;
	SUBCASE("uncompressed") {}
	SUBCASE("uncompressed, 2D") { mode_2d = true; }
	SUBCASE("uncompressed, no spherical harmonics") { high = 0; }
	Dir dir;
	IMPORT_NEED(dir.make());
	const Splats splats = make_splats(70000, false, high);
	IMPORT_NEED(write_plain(splats, dir.input, false, regions_only(), mode_2d));
	const String source_sha = FileAccess::get_sha256(dir.input);
	const String output = dir.dir.path_join("out.gsplatworld");
	Dictionary md;
	const Error error = import_paged(dir.input, output, &md);
	CHECK(error == OK);
	IMPORT_NEED(error == OK);
	CHECK(String(md.get("paged_v4_builder", "")) == "out_of_core");
	CHECK(String(md.get("paged_v4_codec", "")) == "none");
	CHECK(String(md.get("payload_mode", "")) == "paged_hlod");
	CHECK(String(md.get("paged_v4_tree_sha", "")).length() == 64);
	const Dictionary limits = md.get("paged_v4_limits", Dictionary());
	for (const char *key : { "max_ram_bytes", "max_scratch_bytes", "max_output_bytes", "deadline_sec" }) {
		CHECK_MESSAGE(int64_t(limits.get(key, 0)) > 0, String(key));
	}
	CHECK(FileAccess::get_sha256(dir.input) == source_sha); // only read
	CHECK_MESSAGE(names(dir.dir) == PackedStringArray({ "input.gsplatworld", "out.gsplatworld", "scratch" }), String(", ").join(names(dir.dir)));

	std::vector<Record> expected, actual;
	GaussianSplatHlodPagedSource::Info info;
	Dictionary world_metadata;
	IMPORT_NEED(source_records(dir.input, expected));
	IMPORT_NEED(package_records(output, actual, info, world_metadata));
	CHECK(info.sh_degree == (high > 0 ? 3 : 0));
	CHECK(info.sh_first_order == (high > 0 ? 3 : 0));
	CHECK(info.sh_high_order == high);
	CHECK(info.is_2d == mode_2d);
	CHECK(info.codec_id == 0);
	CHECK(info.interior_splat_count > 0);
	IMPORT_NEED(expected.size() == splats.gaussians.size() && actual.size() == expected.size());
	uint32_t changed = 0, regions[3] = {};
	double moved = 0.0;
	for (size_t i = 0; i < expected.size(); ++i) {
		changed += expected[i].rest != actual[i].rest ? 1 : 0;
		moved = MAX(moved, double((expected[i].position - actual[i].position).abs()[(expected[i].position - actual[i].position).abs().max_axis_index()]));
		Gaussian g;
		std::memcpy(&g, actual[i].rest.data(), sizeof(g));
		++regions[MIN(gaussian_semantic_region(g.semantic), 2u)];
	}
	// Opacity, colour, SH, scale, rotation, normal, area, render_meta and the semantic word: all bytes of every splat.
	CHECK(changed == 0);
	CHECK_MESSAGE(moved <= 1.6e-5, moved); // one float32 step at 128 m
	CHECK(regions[0] == 0);
	CHECK(regions[1] > 0);
	CHECK(regions[2] > 0);
	// Through JSON once, as the file stores it: numbers come back as floats.
	CHECK(JSON::stringify(world_metadata) == JSON::stringify(JSON::parse_string(JSON::stringify(regions_only()))));
}

inline bool leaf_payloads(const String &p_path, LocalVector<Gaussian> &r_gaussians, LocalVector<Vector3> &r_sh, LocalVector<uint32_t> &r_counts, uint32_t &r_codec) {
	Ref<GaussianSplatHlodPagedSource> paged;
	paged.instantiate();
	GaussianSplatHlodTree tree;
	Dictionary metadata;
	String reason;
	if (paged->open(p_path, tree, metadata, reason) != OK) {
		return false;
	}
	r_codec = paged->get_info().codec_id;
	for (uint32_t n = 0; n < tree.nodes.size(); ++n) {
		if (tree.nodes[n].child_count != 0) {
			continue;
		}
		Vector<Gaussian> gaussians;
		Vector<Vector3> sh;
		if (paged->read_node_payload(n, gaussians, sh, reason) != OK) {
			return false;
		}
		r_counts.push_back(gaussians.size());
		for (const Gaussian &g : gaussians) {
			r_gaussians.push_back(g);
		}
		for (const Vector3 &v : sh) {
			r_sh.push_back(v);
		}
	}
	return true;
}

// A large GSQ source stays GSQ, with 8 bits for the spherical harmonics and at least its own position step, whatever it was encoded
// with. The builder's uncompressed package of the same source, which holds the decoded source splats (checked against the source
// here), has the same tree and leaf order, so the two compare splat by splat.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] an import keeps a large GSQ source GSQ, within one rounding with the finest parameters") {
	constexpr uint32_t COUNT = 20000; // two leaves and more
	const GsqStaysGsq gsq_stays_gsq;
	gs_world_writer::CodecParams codec = gs_world_writer::gsq_v2_codec_params(); // the source's
	SUBCASE("default parameters") {}
	SUBCASE("coarser parameters") {
		codec.sh_bits[0] = codec.sh_bits[1] = codec.sh_bits[2] = 4;
		codec.opacity_bits = 8;
		codec.pos_step_m = 0.001f;
	}
	SUBCASE("finer spherical harmonics") { codec.sh_bits[0] = codec.sh_bits[1] = codec.sh_bits[2] = 8; }
	Splats splats = make_splats(COUNT, false);
	SUBCASE("finer positions") {
		codec.pos_step_m = 0.00001f;
		// The step only chooses between 16 and 21 bits, by the longest side of a page: over 16.4 m with the default step it is
		// always 21, and over 0.66 m with this one. So the pages have to be between the two for the step to matter.
		for (Gaussian &gaussian : splats.gaussians) {
			gaussian.position *= 1.0f / 32.0f;
		}
	}
	Dir dir;
	IMPORT_NEED(dir.make());
	IMPORT_NEED(write_plain(splats, dir.input, true, regions_only(), false, codec));
	const String output = dir.dir.path_join("out.gsplatworld"), exact = dir.dir.path_join("exact.gsplatworld");
	Dictionary md;
	const Error error = import_paged(dir.input, output, &md);
	CHECK(error == OK);
	IMPORT_NEED(error == OK);
	CHECK(String(md.get("paged_v4_builder", "")) == "out_of_core"); // small, but only the builder reads GSQ
	CHECK(String(md.get("paged_v4_codec", "")) == "gsq");
	CHECK(String(md.get("paged_v4_codec_reason", "missing")) == "gsq_source_over_lossless_limit");
	const float step = codec.pos_step_m;
	codec = gs_world_writer::gsq_v2_codec_params(); // what the package was rounded with, at least as fine as the source
	codec.sh_bits[0] = codec.sh_bits[1] = codec.sh_bits[2] = 8;
	const bool finer_positions = step < codec.pos_step_m;
	codec.pos_step_m = MIN(codec.pos_step_m, step);
	Dictionary params;
	params["sh_bits"] = Array{ 8, 8, 8 };
	if (finer_positions) {
		params["pos_step_m"] = double(step);
	}
	CHECK((Dictionary(md.get("paged_v4_codec_params", Dictionary())) == params));
	Dictionary options = dir.options(2);
	options["max_tile_splats"] = 65536;
	options["limits"] = md.get("paged_v4_limits", Dictionary());
	IMPORT_NEED(int(GaussianSplatHlodAutoTree::build(dir.input, exact, options).get("error", FAILED)) == OK);
	{
		std::vector<Record> source, stored;
		GaussianSplatHlodPagedSource::Info info;
		Dictionary metadata;
		IMPORT_NEED((source_records(dir.input, source) && package_records(exact, stored, info, metadata)));
		IMPORT_NEED((source.size() == COUNT && stored.size() == source.size()));
		uint32_t changed = 0;
		for (size_t i = 0; i < source.size(); ++i) {
			changed += source[i].rest != stored[i].rest ? 1 : 0;
		}
		CHECK(changed == 0);
	}
	LocalVector<Gaussian> a, b;
	LocalVector<Vector3> a_sh, b_sh;
	LocalVector<uint32_t> a_counts, b_counts;
	uint32_t a_codec = 99, b_codec = 99;
	IMPORT_NEED((leaf_payloads(exact, a, a_sh, a_counts, a_codec) && leaf_payloads(output, b, b_sh, b_counts, b_codec)));
	CHECK(a_codec == 0);
	CHECK(b_codec != 0);
	IMPORT_NEED((a.size() == COUNT && b.size() == a.size() && a_sh.size() == a.size() * 12 && b_sh.size() == a_sh.size() && a_counts.size() == b_counts.size()));
	uint32_t first = 0, outside = 0, exact_fields = 0, rounded = 0;
	double worst = 0.0;
	for (uint32_t leaf = 0; leaf < a_counts.size(); ++leaf) {
		IMPORT_NEED(a_counts[leaf] == b_counts[leaf]);
		const gs_realscan_merge::PageTolerance tolerance = gs_realscan_merge::page_tolerance(a.ptr() + first, a_sh.ptr() + first * 12, a_counts[leaf], 12, codec);
		for (uint32_t i = first; i < first + a_counts[leaf]; ++i) {
			gs_realscan_merge::PairError pair;
			gs_realscan_merge::pair_error(a[i], a_sh.ptr() + i * 12, b[i], b_sh.ptr() + i * 12, 12, tolerance, pair);
			exact_fields += pair.exact_fields_differ ? 1 : 0;
			outside += pair.score() > 1.0 ? 1 : 0;
			worst = MAX(worst, pair.score());
			rounded += std::memcmp(&a[i], &b[i], sizeof(Gaussian)) != 0 ? 1 : 0;
		}
		first += a_counts[leaf];
	}
	CHECK(exact_fields == 0); // region, wind weight, render meta
	CHECK_MESSAGE(outside == 0, outside, " splats past the codec's tolerance, worst ", worst);
	CHECK(rounded > 0); // the comparison sees the codec at all
	CHECK(FileAccess::get_file_as_bytes(output).size() * 2 < FileAccess::get_file_as_bytes(exact).size());
}

// A GSQ source gets an exact package up to a size, and is packed as GSQ again above it. The size is estimated from the header:
// every splat, and a third more for the tree.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] an import stores a GSQ source exactly up to the size limit, and as GSQ above it") {
	Dir dir;
	IMPORT_NEED(dir.make());
	IMPORT_NEED(write_plain(make_splats(20000, false), dir.input, true, regions_only()));
	const String output = dir.dir.path_join("out.gsplatworld");
	const int64_t estimate = 20000 * int64_t(sizeof(Gaussian) + 12 * sizeof(Vector3)) / 3 * 4;
	std::vector<Record> source;
	IMPORT_NEED(source_records(dir.input, source));
	bool over = false;
	SUBCASE("exactly at the limit") {}
	SUBCASE("one byte over") { over = true; }
	ResourceImporterGSplatWorld::set_lossless_gsq_bytes_for_test(over ? estimate - 1 : estimate);
	Dictionary md;
	String warnings;
	Error error = FAILED;
	{
		ImportWarnings heard;
		error = import_paged(dir.input, output, &md);
		warnings = heard.all;
	}
	ResourceImporterGSplatWorld::set_lossless_gsq_bytes_for_test(-1);
	CHECK(error == OK);
	IMPORT_NEED(error == OK);
	CHECK_MESSAGE(warnings.is_empty(), warnings); // There is nothing for the user to do.
	CHECK(String(md.get("output_format", "")) == "paged_v4");
	CHECK(String(md.get("paged_v4_refusal", "missing")).is_empty());
	{
		const Ref<GaussianSplatWorld> world = load_world(output);
		CHECK((world.is_valid() && world->has_hlod_paged_source() && world->get_splat_count() == 20000));
	}
	CHECK(Dictionary(md.get("paged_v4_codec_params", Dictionary())).has("sh_bits") == over);
	CHECK(String(md.get("paged_v4_codec", "")) == (over ? "gsq" : "none"));
	CHECK(String(md.get("paged_v4_codec_reason", "")) == (over ? "gsq_source_over_lossless_limit" : "gsq_source_within_lossless_limit"));
	std::vector<Record> stored;
	GaussianSplatHlodPagedSource::Info info;
	Dictionary metadata;
	IMPORT_NEED((package_records(output, stored, info, metadata) && stored.size() == source.size()));
	uint32_t changed = 0;
	for (size_t i = 0; i < source.size(); ++i) {
		changed += source[i].rest != stored[i].rest ? 1 : 0;
	}
	CHECK((changed == 0) == !over);
	if (!over) {
		CHECK(int64_t(FileAccess::get_file_as_bytes(output).size()) <= estimate); // so the limit is one on the real size
	}
	CHECK(ResourceImporterGSplatWorld::get_lossless_gsq_bytes() == int64_t(1) << 30); // 2,796,202 splats of SH degree 3
}

// The importer builds a small uncompressed source in memory, because it is faster there. That choice shows nowhere in the
// package: both builders write the same bytes.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] paged V4 import writes the same package in memory and out of core, and picks memory for small sources") {
	uint32_t count = 1;
	SUBCASE("one splat") {}
	SUBCASE("one leaf") { count = 5000; }
	SUBCASE("several tiles, each with several leaves") { count = 70000; }
	Dir dir;
	IMPORT_NEED(dir.make());
	Splats splats = make_splats(count, false);
	IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
	const String output = dir.dir.path_join("out.gsplatworld"), reference = dir.dir.path_join("reference.gsplatworld");
	Dictionary md, reference_md;
	{
		const OutOfCoreOnly out_of_core;
		CHECK(import_paged(dir.input, output, &md) == OK);
	}
	CHECK(String(md.get("paged_v4_builder", "")) == "out_of_core");
	CHECK(import_paged(dir.input, reference, &reference_md) == OK);
	CHECK(String(reference_md.get("paged_v4_builder", "")) == "in_memory");
	CHECK(String(reference_md.get("paged_v4_in_memory_reason", "")) == "small_source");
	CHECK(FileAccess::get_sha256(output) == FileAccess::get_sha256(reference));
	if (count > 65536) { // the importer's tile: the root is stitched from several, and a child of it with children is a tile with inner nodes
		Ref<GaussianSplatHlodPagedSource> paged;
		paged.instantiate();
		GaussianSplatHlodTree hlod;
		Dictionary metadata;
		String reason;
		IMPORT_NEED(paged->open(output, hlod, metadata, reason) == OK);
		uint32_t tiles_with_inner_nodes = 0;
		for (uint32_t i = 1; i < hlod.nodes.size(); ++i) {
			tiles_with_inner_nodes += hlod.nodes[i].parent == 0u && !hlod.nodes[i].is_leaf() ? 1u : 0u;
		}
		CHECK(tiles_with_inner_nodes > 0u);
	}
	// The limit is on the payload: exactly at it in memory, one byte under it out of core.
	const int64_t payload = int64_t(count) * int64_t(sizeof(Gaussian) + 12 * sizeof(Vector3));
	for (const int64_t limit : { payload, payload - 1 }) {
		ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(limit);
		CHECK(import_paged(dir.input, output, &md) == OK);
		CHECK(String(md.get("paged_v4_builder", "")) == (limit == payload ? "in_memory" : "out_of_core"));
	}
	ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(-1);
}

// A world that the in-memory builder refuses is imported without it, with the metadata of the project. The control sends the same
// file there first. The import holds no copy of the world: its heap peak is the builder's own.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] paged V4 import takes a world over the in-memory limit with bounded memory") {
	if (OS::get_singleton()->get_static_memory_usage() == 0) {
		FAIL("this build does not track heap use, so the case can prove nothing");
		return;
	}
	constexpr uint32_t COUNT = 1000000;
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	Dictionary extra = regions_only();
	extra["note"] = "x";
	IMPORT_NEED(write_plain(make_splats(COUNT, true, 0), dir.input, false, extra));
	int64_t in_memory_peak = 0, out_of_core_peak = 0;
	{
		ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(int64_t(1) << 40);
		Dictionary forced;
		HeapPeak heap;
		const Error error = import_paged(dir.input, output, &forced);
		in_memory_peak = int64_t(heap.finish());
		ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(-1);
		CHECK(error == OK);
		CHECK(String(forced.get("paged_v4_refusal", "")).contains("hlod_cpu_admission_limit")); // also after it was written again
	}
	DirAccess::remove_absolute(output);
	Dictionary md;
	{
		HeapPeak heap;
		CHECK(import_paged(dir.input, output, &md) == OK);
		out_of_core_peak = int64_t(heap.finish());
	}
	CHECK(String(md.get("paged_v4_builder", "")) == "out_of_core");
	CHECK(String(md.get("paged_v4_rewritten_reason", "missing")).is_empty());
	CHECK(int64_t(md.get("splat_count", 0)) == COUNT);
	{
		const Ref<GaussianSplatWorld> world = load_world(output);
		CHECK((world.is_valid() && world->get_splat_count() == COUNT && String(world->get_metadata().get("note", "")) == "x"));
	}
	MESSAGE("heap peak: in memory ", in_memory_peak, " (refused), out of core ", out_of_core_peak, ", payload ", int64_t(COUNT) * int64_t(sizeof(Gaussian)));
	DirAccess::remove_absolute(output);
	// The builder alone, with what the importer gives it, on a quarter of the world: its memory does not follow the size ("Raw v3
	// bake memory stays inside its budget"). An import that held its world would add the payload, 144 MB.
	const String quarter = dir.dir.path_join("quarter.gsplatworld");
	IMPORT_NEED(write_plain(make_splats(COUNT / 4, true, 0), quarter, false, regions_only()));
	Dictionary options = dir.options(CLAMP(OS::get_singleton()->get_processor_count() - 1, 1, 4));
	options["max_tile_splats"] = 65536;
	options["limits"] = md.get("paged_v4_limits", Dictionary());
	HeapPeak heap;
	const Dictionary report = GaussianSplatHlodAutoTree::build(quarter, output, options);
	const int64_t builder_peak = int64_t(heap.finish());
	CHECK(int(report.get("error", FAILED)) == OK);
	MESSAGE("heap peak of the builder alone ", builder_peak);
	CHECK(out_of_core_peak > 0);
	CHECK(out_of_core_peak < builder_peak + int64_t(COUNT) * int64_t(sizeof(Gaussian)) / 2);
	CHECK(out_of_core_peak < in_memory_peak);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a failed out-of-core import leaves nothing behind and names the cause and its effect") {
	const OutOfCoreOnly out_of_core;
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	const Splats splats = make_splats(20000, true);
	bool gsq = false;
	SUBCASE("uncompressed") {}
	SUBCASE("GSQ") { gsq = true; }
	IMPORT_NEED(write_plain(splats, dir.input, gsq, regions_only()));
	// What a crash leaves: the staging directory with a half-built package. The next import removes it.
	const String staging = ResourceImporterGSplatWorld::paged_staging_dir_for_test(output);
	IMPORT_NEED(DirAccess::make_dir_recursive_absolute(staging.path_join(".gs_auto_tree_1_2_3")) == OK);
	IMPORT_NEED(TestHlodD2AutoTree::write_bytes(staging.path_join(".gs_auto_tree_1_2_3/world"), { 1, 2, 3 }));
	IMPORT_NEED(TestHlodD2AutoTree::write_bytes(staging.path_join("w.gsplatworld"), { 1, 2, 3 }));
	IMPORT_NEED(import_paged(dir.input, output) == OK);
	const PackedStringArray clean = { "input.gsplatworld", "out.gsplatworld", "scratch" };
	CHECK_MESSAGE(names(dir.dir) == clean, String(", ").join(names(dir.dir)));
	const String good = FileAccess::get_sha256(output);

	struct Site {
		const char *site;
		const char *reason;
	};
	const Site sites[] = {
		{ "gs_auto_tree hash_file buffer", "limit_ram: file_hash_buffer" }, // before any scratch
		{ "gs_auto_tree RAM frontier", "limit_ram" }, // while tiles are baked
		{ "gs_auto_tree BFS writer nodes", "limit_ram" }, // with the whole tree in scratch
	};
	for (const Site &site : sites) {
		CAPTURE(String(site.site));
		const String fresh = dir.dir.path_join("fresh.gsplatworld");
		Dictionary md;
		ImportErrors errors;
		gs_vector_alloc_force_failure_at(site.site);
		const Error error = import_paged(dir.input, fresh, &md);
		const bool fired = !gs_vector_alloc_forced_failure_is_armed();
		gs_vector_alloc_clear_forced_failure();
		CHECK_MESSAGE(fired, "the forced failure never fired");
		CHECK(error == OK);
		CHECK_STAND_IN(fresh, md, site.reason, false);
		CHECK_MESSAGE((errors.all.count("could not import " + dir.input) == 1 && errors.all.contains(site.reason) && errors.all.contains("show nothing in its place") && errors.all.contains("larger limits")), errors.all);
		DirAccess::remove_absolute(fresh);
		CHECK(FileAccess::get_sha256(output) == good);
		CHECK_MESSAGE(names(dir.dir) == clean, String(", ").join(names(dir.dir)));
	}
	{
		// A source cut after its header.
		PackedByteArray bytes = FileAccess::get_file_as_bytes(dir.input);
		bytes.resize(bytes.size() / 2);
		const String cut = dir.scratch.path_join("cut.gsplatworld");
		IMPORT_NEED(TestHlodD2AutoTree::write_bytes(cut, bytes));
		ImportErrors errors;
		const String fresh = dir.dir.path_join("fresh.gsplatworld");
		Dictionary md;
		CHECK(import_paged(cut, fresh, &md) == OK);
		CHECK_MESSAGE(stand_in_faults(fresh, cut, md, "source_damaged", false).is_empty(), stand_in_faults(fresh, cut, md, "source_damaged", false));
		DirAccess::remove_absolute(fresh);
		CHECK(names(dir.dir) == clean);
	}
	{
		// The finished package cannot replace the destination.
		const String blocked = dir.dir.path_join("blocked.gsplatworld");
		IMPORT_NEED(DirAccess::make_dir_absolute(blocked) == OK);
		IMPORT_NEED(TestHlodD2AutoTree::write_bytes(blocked.path_join("keep"), { 1 }));
		ImportErrors errors;
		CHECK(import_paged(dir.input, blocked) != OK);
		CHECK_MESSAGE((errors.all.contains("paged_v4_replace_failed") && errors.all.contains("nor write a file that says so")), errors.all);
		CHECK(names(blocked) == PackedStringArray({ "keep" }));
		CHECK_FALSE(DirAccess::dir_exists_absolute(ResourceImporterGSplatWorld::paged_staging_dir_for_test(blocked)));
	}
#ifdef WINDOWS_ENABLED
	{
		// A handle that does not share delete access, as a program reading the import holds it (#714).
		Ref<FileAccess> held = FileAccess::open(output, FileAccess::READ);
		IMPORT_NEED(held.is_valid());
		ImportErrors errors;
		CHECK(import_paged(dir.input, output) != OK);
		held.unref();
		CHECK_MESSAGE(errors.all.contains("paged_v4_replace_failed"), errors.all);
		CHECK(FileAccess::get_sha256(output) == good);
		CHECK_FALSE(DirAccess::dir_exists_absolute(staging));
	}
#endif
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] paged V4 import names every source it does not build out of core and never writes the source") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	Splats splats = make_splats(3000, true);
	Dictionary noted = regions_only();
	noted["note"] = "kept";
	const auto in_memory = [&](const char *p_reason) {
		Dictionary md;
		CHECK(import_paged(dir.input, output, &md) == OK);
		CHECK(String(md.get("paged_v4_builder", "")) == "in_memory");
		CHECK(String(md.get("paged_v4_in_memory_reason", "")) == p_reason);
		CHECK(Dictionary(md.get("paged_v4_limits", Dictionary())).is_empty());
	};
	SUBCASE("small and uncompressed") {
		IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
		in_memory("small_source");
	}
	SUBCASE("compressed") {
		IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = FAILED;
		Ref<GaussianSplatWorld> world = loader.load_resident(dir.input, &error);
		IMPORT_NEED(world.is_valid());
		Saver saver;
		IMPORT_NEED(saver.save_with_payload_mode(world, dir.input, Saver::SAVE_PAYLOAD_RESIDENT_COMPRESSED) == OK);
		in_memory("source_compressed");
	}
	SUBCASE("with a tree") {
		IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = FAILED;
		Ref<GaussianSplatWorld> world = loader.load_resident(dir.input, &error);
		IMPORT_NEED((world.is_valid() && world->bake_hlod() == OK));
		IMPORT_NEED(ResourceSaver::save(world, dir.input) == OK);
		in_memory("source_has_tree");
	}
	SUBCASE("version 1") {
		// Version 1 is this header without its last two words, and it knows no semantic word.
		for (Gaussian &g : splats.gaussians) {
			g.semantic = 0;
		}
		IMPORT_NEED(write_plain(splats, dir.input, false, Dictionary()));
		const PackedByteArray v3 = FileAccess::get_file_as_bytes(dir.input);
		PackedByteArray v1 = v3.slice(0, 104);
		v1.append_array(v3.slice(112));
		poke<uint32_t>(v1, 4, 1);
		for (uint64_t offset = 56; offset < 96; offset += 8) {
			const uint64_t value = peek<uint64_t>(v1, offset);
			poke<uint64_t>(v1, offset, value > 0 ? value - 8 : 0);
		}
		IMPORT_NEED(TestHlodD2AutoTree::write_bytes(dir.input, v1));
		in_memory("source_version_1");
	}
	SUBCASE("uncompressed with metadata of the project: kept") {
		IMPORT_NEED(write_plain(splats, dir.input, false, noted));
		in_memory("small_source");
		std::vector<Record> unused;
		GaussianSplatHlodPagedSource::Info info;
		Dictionary metadata;
		IMPORT_NEED(package_records(output, unused, info, metadata));
		CHECK(String(metadata.get("note", "")) == "kept");
	}
	SUBCASE("metadata over the limit of a package: refused, with what to do") {
		IMPORT_NEED(write_plain(splats, dir.input, true, too_much_metadata()));
		ImportErrors errors;
		Dictionary md;
		CHECK(import_paged(dir.input, output, &md) == OK);
		CHECK_MESSAGE((errors.all.contains("v4_metadata_not_representable") && errors.all.contains("16 MiB")), errors.all.left(2000));
		CHECK_STAND_IN(output, md, "v4_metadata_not_representable", false);
	}
	SUBCASE("in place: refused") {
		bool gsq = false;
		SUBCASE("uncompressed") {}
		SUBCASE("GSQ") { gsq = true; }
		IMPORT_NEED(write_plain(splats, dir.input, gsq, regions_only()));
		const String before = FileAccess::get_sha256(dir.input);
		ImportErrors errors;
		CHECK(import_paged(dir.input, dir.input) == ERR_INVALID_PARAMETER);
		CHECK_MESSAGE(errors.all.contains("paged_v4_destination_is_source"), errors.all);
		CHECK(FileAccess::get_sha256(dir.input) == before);
	}
	const PackedStringArray left = names(dir.dir);
	for (const String &name : left) {
		CHECK_MESSAGE((name == "input.gsplatworld" || name == "out.gsplatworld" || name == "scratch"), name);
	}
}


// Whether the HLOD route takes the world as it was loaded from the import: the snapshot GaussianSplatWorld3D submits.
inline bool route_takes(const Ref<GaussianSplatWorld> &p_world) {
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	String reason;
	return p_world.is_valid() && p_world->capture_hlod_runtime_snapshot(snapshot, reason) == OK && snapshot.is_valid() && snapshot->is_paged();
}

using RouteProblem = gs_hlod_world_route_check::Problem;

inline String world_node_warnings(const Ref<GaussianSplatWorld> &p_world) {
	// A project loads the file by its path, these cases call the loader. The node also warns about a world without a file.
	if (p_world.is_valid() && p_world->get_path().is_empty()) { p_world->set_path_cache("res://gs_imported_world.gsplatworld"); }
	GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
	node->set_world(p_world);
	const String text = String("\n").join(node->get_configuration_warnings());
	memdelete(node);
	return text;
}

// The import matrix (plan 2.2b): every kind of source, imported with the options a new import has, is a world the HLOD
// route takes. The control is the source itself, or the file version 7 made of it, which the route does not take.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] import matrix: a default import of every source kind takes the HLOD route") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const Splats splats = make_splats(20000, true);
	const String output = dir.dir.path_join("out.gsplatworld"), old_output = dir.dir.path_join("old.gsplatworld");
	String builder = "in_memory", reason;
	int64_t count = 20000;
	RouteProblem old_problem = RouteProblem::FILE_BACKED_TREE;
	bool large_gsq = false;
	const auto resave = [&](bool p_tree, Saver::PayloadSaveMode p_mode) {
		if (!write_plain(splats, dir.input, false, regions_only())) {
			return false;
		}
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = FAILED;
		Ref<GaussianSplatWorld> world = loader.load_resident(dir.input, &error);
		Saver saver;
		return world.is_valid() && (!p_tree || world->bake_hlod() == OK) && saver.save_with_payload_mode(world, dir.input, p_mode) == OK;
	};
	const auto captured = [&](const char *p_name) {
		// Files written by the builds of those versions.
		const PackedByteArray bytes = FileAccess::get_file_as_bytes(String("tests/fixtures/legacy_world_producer/") + p_name);
		count = 2;
		return !bytes.is_empty() && TestHlodD2AutoTree::write_bytes(dir.input, bytes);
	};
	SUBCASE("version 1") {
		IMPORT_NEED(captured("plain_v1_streamable.gsplatworld"));
		reason = "source_version_1";
	}
	SUBCASE("version 2") {
		IMPORT_NEED(captured("hlod_v2_streamable.gsplatworld"));
		reason = "source_has_tree";
	}
	SUBCASE("version 3, uncompressed") {
		IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
		reason = "small_source";
	}
	SUBCASE("version 3, uncompressed, over the in-memory size") {
		ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(20000);
		IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
		builder = "out_of_core";
	}
	SUBCASE("version 3, GSQ") {
		IMPORT_NEED(write_plain(splats, dir.input, true, regions_only()));
		builder = "out_of_core";
		old_problem = RouteProblem::FILE_BACKED_NO_TREE; // the old output copied GSQ files without a tree
	}
	SUBCASE("version 3, large GSQ with metadata of the project") {
		large_gsq = true;
		Dictionary noted = regions_only();
		noted["note"] = "kept";
		IMPORT_NEED(write_plain(splats, dir.input, true, noted));
		builder = "out_of_core";
		old_problem = RouteProblem::FILE_BACKED_NO_TREE;
	}
	SUBCASE("version 3 with a tree") {
		IMPORT_NEED(resave(true, Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED));
		reason = "source_has_tree";
	}
	SUBCASE("version 3 with a tree from before the centre snap") {
		// The file stores centres relative to their node, so they load in the exact form the snapshot asks for (#1582).
		gs_hlod::set_leaf_centre_snap_enabled_for_test(false);
		const bool saved = resave(true, Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED);
		gs_hlod::set_leaf_centre_snap_enabled_for_test(true);
		IMPORT_NEED(saved);
		reason = "source_has_tree";
	}
	SUBCASE("version 3, marked resident") {
		IMPORT_NEED(resave(false, Saver::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED));
		reason = "small_source";
		old_problem = RouteProblem::NONE;
	}
	SUBCASE("version 3, compressed") {
		IMPORT_NEED(resave(false, Saver::SAVE_PAYLOAD_RESIDENT_COMPRESSED));
		reason = "source_compressed";
		old_problem = RouteProblem::NONE; // resident and small enough for the automatic tree
	}
	const PackedByteArray source_bytes = FileAccess::get_file_as_bytes(dir.input);
	Dictionary md;
	if (large_gsq) { ResourceImporterGSplatWorld::set_lossless_gsq_bytes_for_test(0); }
	const Error error = import_paged(dir.input, output, &md);
	ResourceImporterGSplatWorld::set_lossless_gsq_bytes_for_test(-1);
	// Version 7 copied a GSQ source and a compressed one as they were.
	const bool copied = old_problem != RouteProblem::FILE_BACKED_TREE;
	const Error old_error = copied ? DirAccess::copy_absolute(dir.input, old_output) : write_old_import(dir.input, old_output);
	ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(-1);
	CHECK(error == OK);
	IMPORT_NEED(error == OK);
	CHECK(String(md.get("output_format", "")) == "paged_v4");
	CHECK(String(md.get("payload_mode", "")) == "paged_hlod");
	CHECK(bool(md.get("streamable", false)));
	CHECK(String(md.get("resident_only_reason", "missing")).is_empty());
	CHECK(String(md.get("paged_v4_builder", "")) == builder);
	CHECK(String(md.get("paged_v4_in_memory_reason", "")) == reason);
	CHECK(int64_t(md.get("splat_count", 0)) == count);
	CHECK(FileAccess::get_file_as_bytes(dir.input) == source_bytes);
	{
		const Ref<GaussianSplatWorld> world = load_world(output);
		IMPORT_NEED(world.is_valid());
		CHECK(world->has_hlod_paged_source());
		CHECK(int64_t(world->get_splat_count()) == count);
		CHECK(gs_hlod_world_route_check::find(**world) == RouteProblem::NONE);
		CHECK((String(world->get_metadata().get("note", "")) == "kept") == large_gsq);
		CHECK(route_takes(world));
		CHECK_MESSAGE(world_node_warnings(world).is_empty(), world_node_warnings(world));
	}
	{
		CHECK(old_error == OK);
		const Ref<GaussianSplatWorld> world = load_world(old_output);
		IMPORT_NEED(world.is_valid());
		CHECK_FALSE(world->has_hlod_paged_source());
		CHECK_FALSE(route_takes(world));
		CHECK(gs_hlod_world_route_check::find(**world) == old_problem);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] import matrix: an empty world is copied, an in-place import is refused, a V4 package is copied") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	SUBCASE("empty") {
		Ref<GaussianSplatWorld> empty;
		empty.instantiate();
		Ref<GaussianData> data;
		data.instantiate();
		empty->set_gaussian_data(data);
		Saver saver;
		IMPORT_NEED(saver.save(empty, dir.input) == OK);
		Dictionary md;
		CHECK(import_paged(dir.input, output, &md) == OK);
		CHECK(String(md.get("hlod_skip_reason", "")) == "empty_world");
		CHECK_FALSE(bool(md.get("paged_v4", true)));
		CHECK(FileAccess::get_file_as_bytes(output) == FileAccess::get_file_as_bytes(dir.input));
		const Ref<GaussianSplatWorld> world = load_world(output);
		IMPORT_NEED(world.is_valid());
		CHECK(gs_hlod_world_route_check::find(**world) == RouteProblem::NONE); // nothing to draw, nothing to warn about
	}
	SUBCASE("in place") {
		IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, false, regions_only()));
		const PackedByteArray before = FileAccess::get_file_as_bytes(dir.input);
		ImportErrors errors;
		CHECK(import_paged(dir.input, dir.input) == ERR_INVALID_PARAMETER);
		CHECK_MESSAGE(errors.all.contains("paged_v4_destination_is_source"), errors.all);
		CHECK(FileAccess::get_file_as_bytes(dir.input) == before);
	}
	SUBCASE("a V4 package") {
		const String package = dir.dir.path_join("package.gsplatworld");
		IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, false, regions_only()));
		IMPORT_NEED(import_paged(dir.input, package) == OK);
		Dictionary md;
		CHECK(import_paged(package, output, &md) == OK);
		CHECK(String(md.get("hlod_skip_reason", "")) == "paged_v4_source");
		CHECK(FileAccess::get_file_as_bytes(output) == FileAccess::get_file_as_bytes(package));
		CHECK(route_takes(load_world(output)));
	}
}

// A failed import would take the world out of the scenes that use it, so a source that can never become a package gets an empty
// world that says why. tests/runtime/test_world_upgrade.gd shows the same in an editor.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a source that cannot become a package gives an empty world that says why, at every import") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	Splats splats = make_splats(20000, true);
	Dictionary metadata = regions_only();
	String reason, remedy;
	bool gsq = false;
	SUBCASE("GSQ with more metadata than a package takes") {
		gsq = true;
		metadata = too_much_metadata();
		reason = "v4_metadata_not_representable";
		remedy = "16 MiB";
	}
	SUBCASE("more regions in one place than its tree can keep apart") {
		gsq = true;
		for (uint32_t i = 0; i < 20000; ++i) {
			splats.gaussians[i].semantic = gaussian_pack_semantic(1 + i % 9000, 0);
		}
		reason = "hlod_region_encoding_merge_target_exceeded";
		remedy = "Too many different regions";
	}
	SUBCASE("a splat too far away for the tree's cells") {
		splats.gaussians[7].position.x = 1e30f;
		reason = "paged_v4_bake_failed";
		remedy = "export the world again";
	}
	SUBCASE("a tree with instances") {
		reason = "paged_v4_instanced_tree_unsupported";
		remedy = "without its tree";
	}
	if (reason == "paged_v4_instanced_tree_unsupported") {
		LocalVector<Gaussian> one;
		one.push_back(splats.gaussians[0]);
		Ref<GaussianData> data;
		data.instantiate();
		data->set_gaussian_payload(one, LocalVector<Vector3>(), 3, 0, false, false);
		Ref<GaussianSplatWorld> world;
		world.instantiate();
		world->set_gaussian_data(data);
		IMPORT_NEED(world->bake_hlod() == OK);
		GaussianSplatHlodTree tree = world->get_hlod_tree();
		GaussianSplatHlodNode top;
		top.cell = tree.nodes[0].cell;
		tree.top_level_nodes.push_back(top);
		GaussianSplatHlodInstance instance;
		instance.instance_key = 42;
		instance.asset_uid = 7;
		tree.instances.push_back(instance);
		world->set_hlod_tree(std::move(tree));
		IMPORT_NEED(Saver().save_with_payload_mode(world, dir.input, Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED) == OK);
	} else {
		IMPORT_NEED(write_plain(splats, dir.input, gsq, metadata));
	}
	const String source = FileAccess::get_sha256(dir.input);
	for (int import = 0; import < 2; ++import) {
		CAPTURE(import);
		Dictionary md;
		ImportErrors errors;
		CHECK(import_paged(dir.input, output, &md) == OK);
		CHECK_MESSAGE((errors.all.count("could not import " + dir.input) == 1 && errors.all.contains(reason) && errors.all.contains(remedy) &&
							  errors.all.contains("show nothing in its place") && !errors.all.contains("Streamable Copy")),
				errors.all);
		CHECK_STAND_IN(output, md, reason, false);
		Ref<ResourceImporterGSplatWorld> importer;
		importer.instantiate();
		CHECK(importer->are_import_settings_valid(dir.input, md)); // the editor does not import it at every start
		CHECK(names(dir.dir) == PackedStringArray({ "input.gsplatworld", "out.gsplatworld", "scratch" }));
	}
	CHECK(FileAccess::get_sha256(dir.input) == source);
	// The repaired source gives the real world, under the same path.
	IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, false, regions_only()));
	Dictionary md;
	CHECK(import_paged(dir.input, output, &md) == OK);
	CHECK(String(md.get("output_format", "")) == "paged_v4");
	CHECK(route_takes(load_world(output)));
}

// A project without its large files, or one whose download stopped: the scenes must not lose the world, and the file that comes
// later is all it takes.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a source that is not a world gives an empty world until it is one") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, false, regions_only()));
	const PackedByteArray whole = FileAccess::get_file_as_bytes(dir.input);
	PackedByteArray broken;
	String reason, remedy;
	SUBCASE("a Git LFS pointer") {
		broken = String("version https://git-lfs.github.com/spec/v1\noid sha256:4d7a214614ab2935c943f9e0ff69d22eadbb8f32b1258daaa5e2ca24d17e2393\nsize 12345\n").to_utf8_buffer();
		reason = "source_is_git_lfs_pointer";
		remedy = "git lfs pull";
	}
	SUBCASE("cut inside its splats") {
		broken = whole.slice(0, whole.size() / 2);
		reason = "source_damaged";
		remedy = "Export the world again";
	}
	SUBCASE("cut inside its header") {
		broken = whole.slice(0, 50);
		reason = "source_damaged";
		remedy = "Export the world again";
	}
	SUBCASE("empty") {
		reason = "source_damaged";
		remedy = "Export the world again";
	}
	IMPORT_NEED(TestHlodD2AutoTree::write_bytes(dir.input, broken));
	Dictionary md;
	{
		ImportErrors errors;
		CHECK(import_paged(dir.input, output, &md) == OK);
		CHECK_MESSAGE((errors.all.count("could not import " + dir.input) == 1 && errors.all.contains(remedy)), errors.all);
	}
	CHECK_STAND_IN(output, md, reason, false);
	CHECK(FileAccess::get_file_as_bytes(dir.input) == broken);
	{
		ImportErrors errors;
		CHECK(import_paged(dir.input, dir.input) != OK); // In place, nothing is written.
		CHECK(FileAccess::get_file_as_bytes(dir.input) == broken);
	}
	IMPORT_NEED(TestHlodD2AutoTree::write_bytes(dir.input, whole));
	CHECK(import_paged(dir.input, output, &md) == OK);
	CHECK(String(md.get("output_format", "")) == "paged_v4");
	CHECK(route_takes(load_world(output)));
}

// After a full disk the next start of the editor tries again, but not at every start for good.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] an import that a full disk stops is due again three times, until it works or fails for good") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const OutOfCoreOnly out_of_core;
	const String output = dir.dir.path_join("out.gsplatworld");
	IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, false, regions_only()));
	const auto on_full_disk = [&]() {
		BuildsOnFullDisk disk;
		ImportErrors errors;
		Dictionary md;
		CHECK(import_paged(dir.input, output, &md) == OK);
		CHECK_FALSE(md.has("import_retry")); // The .import file is in version control.
		return errors.all;
	};
	CHECK_FALSE(ResourceImporterGSplatWorld::is_retry_due(dir.input));
	for (int failure = 1; failure <= 5; ++failure) {
		CAPTURE(failure);
		const String said = on_full_disk();
		CHECK(ResourceImporterGSplatWorld::is_retry_due(dir.input) == (failure <= 3));
		CHECK_MESSAGE(said.contains("or start the editor again") == (failure <= 3), said);
	}
	SUBCASE("it works") { CHECK(import_paged(dir.input, output) == OK); }
	SUBCASE("it fails for good") {
		IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, true, too_much_metadata()));
		ImportErrors expected;
		CHECK(import_paged(dir.input, output) == OK);
	}
	CHECK_FALSE(ResourceImporterGSplatWorld::is_retry_due(dir.input));
	on_full_disk(); // counted from the start again
	CHECK(ResourceImporterGSplatWorld::is_retry_due(dir.input));
	CHECK(import_paged(dir.input, output) == OK);
	CHECK_FALSE(ResourceImporterGSplatWorld::is_retry_due(dir.input));
}

// "Make Unique" in the inspector copies the world into the scene. A copy of the empty world has no way back to the file.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a scene that is saved with a copy of the empty world says so, and so does the node") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld"), scene_path = dir.dir.path_join("scene.tscn");
	IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, true, too_much_metadata()));
	{
		ImportErrors expected;
		IMPORT_NEED(import_paged(dir.input, output) == OK);
	}
	const Ref<GaussianSplatWorld> file = load_world(output);
	IMPORT_NEED(file.is_valid());
	file->set_path_cache(dir.input); // as the project loads it
	const auto save_with = [&](const Ref<GaussianSplatWorld> &p_world) {
		GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
		node->set_name("Harbour");
		node->set_world(p_world);
		Ref<PackedScene> scene;
		scene.instantiate();
		scene->pack(node);
		memdelete(node);
		ImportErrors errors;
		CHECK(ResourceSaver::save(scene, scene_path) == OK);
		return errors.all;
	};
	const Ref<GaussianSplatWorld> copy = file->duplicate();
	IMPORT_NEED(copy.is_valid());
	const String said = save_with(copy);
	CHECK_MESSAGE((said.count("copy of the empty world") == 1 && said.contains("Harbour") && said.contains(dir.input) && said.contains("Assign the file itself again")), said);
	CHECK_FALSE(said.contains("was saved without splats"));
	const String clean = save_with(file);
	CHECK_MESSAGE(!clean.contains("copy of the empty world"), clean);
	// The node says it, before the scene is saved and after it is loaded again.
	const auto warnings_of = [](const Ref<GaussianSplatWorld> &p_world) {
		GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
		node->set_world(p_world);
		const String text = String("\n").join(node->get_configuration_warnings());
		memdelete(node);
		return text;
	};
	CHECK_MESSAGE((warnings_of(copy).contains("has a copy of the empty world") && warnings_of(copy).contains("assign " + dir.input + " again")), warnings_of(copy));
	CHECK_MESSAGE(!warnings_of(file).contains("has a copy"), warnings_of(file));
	save_with(copy);
	const Ref<PackedScene> loaded = ResourceLoader::load(scene_path, "", ResourceFormatLoader::CACHE_MODE_IGNORE);
	IMPORT_NEED(loaded.is_valid());
	Node *root = loaded->instantiate();
	IMPORT_NEED(root);
	const String after = String("\n").join(root->get_configuration_warnings());
	memdelete(root);
	CHECK_MESSAGE(after.contains("has a copy of the empty world"), after);
}

// Nothing may write the empty world over a source: a scene that is saved would end the splats for good (#1794).
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] no way to save writes the empty world of a failed import") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, true, too_much_metadata()));
	{
		ImportErrors expected;
		IMPORT_NEED(import_paged(dir.input, output) == OK);
	}
	const Ref<GaussianSplatWorld> world = load_world(output);
	IMPORT_NEED((world.is_valid() && gs_hlod_world_route_check::import_failure(**world).failed));
	const String source = FileAccess::get_sha256(dir.input);
	const PackedStringArray before = names(dir.dir);
	ImportErrors errors;
	for (const String &path : { dir.input, dir.dir.path_join("new.gsplatworld") }) {
		CAPTURE(path);
		CHECK(world->save_to_file(path) != OK);
		CHECK(world->save_hlod_paged(path) != OK);
		CHECK(ResourceSaver::save(world, path) != OK);
	}
	for (const char *extension : { "new.tres", "new.res" }) {
		CAPTURE(String(extension));
		CHECK(ResourceSaver::save(world, dir.dir.path_join(extension)) != OK);
	}
	CHECK_MESSAGE(errors.all.contains("its import failed"), errors.all);
	// A script gives it data in memory, but no splats (#1874).
	Ref<GaussianData> no_splats;
	no_splats.instantiate();
	world->set_gaussian_data(no_splats);
	IMPORT_NEED(gs_hlod_world_route_check::import_failure(**world).failed);
	for (const String &path : { dir.input, dir.dir.path_join("new.gsplatworld") }) {
		CAPTURE(path);
		errors.all = String();
		CHECK(world->save_to_file(path) == ERR_UNAVAILABLE);
		CHECK_MESSAGE(errors.all.contains("because its import failed"), errors.all);
		CHECK(ResourceSaver::save(world, path) != OK);
		CHECK(world->save_hlod_paged(path) != OK);
	}
	CHECK(FileAccess::get_sha256(dir.input) == source);
	CHECK(names(dir.dir) == before);
	// With splats it is a world like any other.
	const Splats splats = make_splats(300, true);
	Ref<GaussianData> data;
	data.instantiate();
	data->set_gaussian_payload(splats.gaussians, splats.sh, 3, 12, false, false);
	world->set_gaussian_data(data);
	const String repaired = dir.dir.path_join("repaired.gsplatworld");
	CHECK(world->save_to_file(repaired) == OK);
	const Ref<GaussianSplatWorld> read = load_world(repaired);
	CHECK((read.is_valid() && read->get_splat_count() == 300u));
	// And if a script empties it later, that is no failed import.
	CHECK_FALSE(world->get_metadata().has("gs_import_failure"));
	world->set_gaussian_data(no_splats);
	CHECK_FALSE(gs_hlod_world_route_check::import_failure(**world).failed);
	CHECK(world->save_to_file(dir.dir.path_join("emptied.gsplatworld")) == OK);
}

// 5,000,000 splats need more than the 1 GiB of the snapshot. This file only says that it has them, so an importer that loads
// it to find out reports a damaged file instead.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a source that the header shows to be too large for memory is not baked there") {
	Dir dir;
	IMPORT_NEED(dir.make());
	IMPORT_NEED(write_plain(make_splats(3000, true, 0), dir.input, false, regions_only()));
	{
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = FAILED;
		Ref<GaussianSplatWorld> world = loader.load_resident(dir.input, &error);
		Saver saver;
		IMPORT_NEED((world.is_valid() && saver.save_with_payload_mode(world, dir.input, Saver::SAVE_PAYLOAD_RESIDENT_COMPRESSED) == OK));
	}
	PackedByteArray bytes = FileAccess::get_file_as_bytes(dir.input);
	IMPORT_NEED(peek<uint32_t>(bytes, 12) == 3000);
	poke<uint32_t>(bytes, 12, 5000000);
	IMPORT_NEED(TestHlodD2AutoTree::write_bytes(dir.input, bytes));
	ImportErrors errors;
	// The file is cut as well, and that is what the empty world says.
	const String output = dir.dir.path_join("out.gsplatworld");
	Dictionary md;
	CHECK(import_paged(dir.input, output, &md) == OK);
	CHECK_MESSAGE((errors.all.contains("hlod_cpu_admission_limit") && errors.all.contains("1 GiB")), errors.all);
	CHECK_STAND_IN(output, md, "source_damaged", false);
}

// The splats a source has, as they load into memory.
inline bool loaded_records(const String &p_path, std::vector<Record> &r_records) {
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error error = FAILED;
	const Ref<GaussianSplatWorld> world = loader.load_resident(p_path, &error);
	if (world.is_null() || world->get_gaussian_data().is_null()) {
		return false;
	}
	LocalVector<Gaussian> gaussians;
	LocalVector<Vector3> sh;
	uint32_t first = 0, high = 0;
	if (!world->get_gaussian_data()->capture_chunk_snapshot(0, world->get_splat_count(), gaussians, sh, first, high)) {
		return false;
	}
	for (uint32_t i = 0; i < gaussians.size(); ++i) {
		r_records.emplace_back();
		r_records.back().set(gaussians[i], sh.ptr() + size_t(i) * high, high);
	}
	std::sort(r_records.begin(), r_records.end());
	return true;
}

// The same splats: every byte but the position, and that within one rounding step (the bake moves leaf centres by less).
inline bool same_splats(const std::vector<Record> &p_a, const std::vector<Record> &p_b) {
	if (p_a.size() != p_b.size()) {
		return false;
	}
	for (size_t i = 0; i < p_a.size(); ++i) {
		if (p_a[i].rest != p_b[i].rest || (p_a[i].position - p_b[i].position).length() > 3e-5f) {
			return false;
		}
	}
	return true;
}

// The SH degree and every coefficient, for every payload mode, with and without a tree in the source.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD][WorldSH4][MalformedCorpus] an import keeps SH degrees 0 to 4 and refuses a file with another one") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	for (uint32_t degree = 0; degree <= 4; ++degree) {
		const uint32_t first = degree ? 3 : 0, high = degree >= 2 ? (degree + 1) * (degree + 1) - 4 : 0;
		LocalVector<Gaussian> gaussians;
		LocalVector<Vector3> sh;
		gaussians.resize(3);
		sh.resize(3 * high);
		for (uint32_t i = 0; i < 3; ++i) {
			Gaussian &g = gaussians[i];
			g.position = Vector3(real_t(i), 1, 2);
			g.scale = Vector3(0.0625f, 0.125f, 0.25f);
			g.rotation = Quaternion();
			g.opacity = 0.25f * (i + 1);
			g.sh_dc = Color(0.125f, -0.25f, 0.5f, 1);
			g.render_meta = gaussian_set_dc_encoding(0u, i == 1 ? GAUSSIAN_DC_ENCODING_LINEAR_RGB : GAUSSIAN_DC_ENCODING_LEGACY_BIAS);
			for (uint32_t j = 0; j < first; ++j) {
				g.sh_1[j] = Vector3(0.03125f, -0.015625f, 0.0625f) * real_t(1 + i * 3 + j);
			}
			for (uint32_t j = 0; j < high; ++j) {
				sh[i * high + j] = Vector3(0.00390625f, -0.0078125f, 0.015625f) * real_t(1 + i * high + j);
			}
		}
		for (const bool tree : { false, true }) {
			for (const Saver::PayloadSaveMode mode : { Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED, Saver::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED, Saver::SAVE_PAYLOAD_RESIDENT_COMPRESSED }) {
				CAPTURE(degree);
				CAPTURE(tree);
				CAPTURE(int(mode));
				Ref<GaussianData> data;
				data.instantiate();
				data->set_gaussian_payload(gaussians, sh, first, high, false, false);
				Ref<GaussianSplatWorld> world;
				world.instantiate();
				world->set_gaussian_data(data);
				IMPORT_NEED((!tree || world->bake_hlod() == OK));
				IMPORT_NEED(Saver().save_with_payload_mode(world, dir.input, mode) == OK);
				const PackedByteArray source_bytes = FileAccess::get_file_as_bytes(dir.input);
				Dictionary md;
				CHECK(import_paged(dir.input, output, &md) == OK);
				CHECK_MESSAGE(String(md.get("output_format", "")) == "paged_v4", String(md.get("paged_v4_refusal", "")));
				CHECK(int64_t(md.get("sh_degree", -1)) == degree);
				CHECK(FileAccess::get_file_as_bytes(dir.input) == source_bytes);
				std::vector<Record> source, stored;
				GaussianSplatHlodPagedSource::Info info;
				Dictionary metadata;
				IMPORT_NEED((loaded_records(dir.input, source) && package_records(output, stored, info, metadata)));
				CHECK(source.size() == 3);
				CHECK(info.sh_high_order == high);
				CHECK(same_splats(source, stored));
				if (degree < 4) {
					continue;
				}
				for (const uint32_t unsupported : { 5u, UINT32_MAX }) {
					PackedByteArray damaged = source_bytes;
					poke<uint32_t>(damaged, 16, unsupported);
					IMPORT_NEED(TestHlodD2AutoTree::write_bytes(dir.input, damaged));
					ImportErrors expected;
					Dictionary refused;
					CHECK(import_paged(dir.input, output, &refused) == OK);
					CHECK_STAND_IN(output, refused, "source_damaged", false);
					CHECK(FileAccess::get_file_as_bytes(dir.input) == damaged);
				}
			}
		}
	}
}

// Neither builder takes these sources as they are once they are too large for memory: the importer writes them again as a plain
// world first. The limit is lowered here, so small sources stand for large ones.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] import of a source too large for memory that has a tree, is compressed or old gives a package with its splats") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	String why;
	const auto resave = [&](bool p_tree, Saver::PayloadSaveMode p_mode) {
		if (!write_plain(make_splats(20000, true), dir.input, false, regions_only())) {
			return false;
		}
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = FAILED;
		Ref<GaussianSplatWorld> world = loader.load_resident(dir.input, &error);
		Saver saver;
		return world.is_valid() && (!p_tree || world->bake_hlod() == OK) && saver.save_with_payload_mode(world, dir.input, p_mode) == OK;
	};
	// Written by the builds of those versions. Their metadata has keys of its own, which only the in-memory builder keeps, so the
	// flag for it is cleared here; the case below leaves it.
	const auto captured = [&](const char *p_name) {
		PackedByteArray bytes = FileAccess::get_file_as_bytes(String("tests/fixtures/legacy_world_producer/") + p_name);
		if (bytes.is_empty()) {
			return false;
		}
		poke<uint32_t>(bytes, 8, peek<uint32_t>(bytes, 8) & ~1u);
		return TestHlodD2AutoTree::write_bytes(dir.input, bytes);
	};
	SUBCASE("with a tree, streamed") { IMPORT_NEED(resave(true, Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED)); }
	SUBCASE("with a tree, resident") { IMPORT_NEED(resave(true, Saver::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED)); }
	SUBCASE("with a tree, compressed") { IMPORT_NEED(resave(true, Saver::SAVE_PAYLOAD_RESIDENT_COMPRESSED)); }
	SUBCASE("compressed") { IMPORT_NEED(resave(false, Saver::SAVE_PAYLOAD_RESIDENT_COMPRESSED)); }
	SUBCASE("version 1") { IMPORT_NEED(captured("plain_v1_streamable.gsplatworld")); }
	SUBCASE("version 1, compressed") { IMPORT_NEED(captured("plain_v1_compressed.gsplatworld")); }
	SUBCASE("version 2 with a tree") { IMPORT_NEED(captured("hlod_v2_streamable.gsplatworld")); }
	const String before = FileAccess::get_sha256(dir.input);
	std::vector<Record> expected, stored;
	IMPORT_NEED(loaded_records(dir.input, expected));
	const OutOfCoreOnly out_of_core;
	ResourceImporterGSplatWorld::set_in_memory_admission_bytes_for_test(100);
	Dictionary md;
	const Error error = import_paged(dir.input, output, &md);
	ResourceImporterGSplatWorld::set_in_memory_admission_bytes_for_test(-1);
	CHECK(error == OK);
	IMPORT_NEED(error == OK);
	CHECK(String(md.get("output_format", "")) == "paged_v4");
	CHECK(String(md.get("paged_v4_builder", "")) == "out_of_core");
	CHECK(String(md.get("paged_v4_rewritten_reason", "")) == "hlod_cpu_admission_limit");
	CHECK(int64_t(md.get("paged_v4_dropped_splats", -1)) == 0);
	GaussianSplatHlodPagedSource::Info info;
	Dictionary metadata;
	IMPORT_NEED(package_records(output, stored, info, metadata));
	CHECK(same_splats(expected, stored));
	CHECK(route_takes(load_world(output)));
	CHECK(FileAccess::get_sha256(dir.input) == before);
	CHECK(names(dir.dir) == PackedStringArray({ "input.gsplatworld", "out.gsplatworld", "scratch" }));
}

// Metadata that the out-of-core builder drops keeps a source in memory. The refusal has to name the keys, also when they came
// to light only in the file that was written again.
// PLY side data can mark splats as islands. The builder cuts those out into files of their own, which an import cannot ship.
// They stay in the world; only the marks are left in the source.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] import keeps the splats of islands in the package and says that the marks stay in the source") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	Splats splats = make_splats(20000, true);
	Dictionary metadata = regions_only(), side;
	int64_t fields = 4, in_memory_bytes = -1;
	uint32_t dropped = 0;
	bool gsq = false, large = false, tree = false, compressed = false, note = false;
	SUBCASE("in memory") {}
	SUBCASE("out of core") { in_memory_bytes = 0; }
	SUBCASE("compressed") { compressed = true; }
	SUBCASE("with a tree") { tree = true; }
	SUBCASE("GSQ") { gsq = true; }
	SUBCASE("large GSQ") { gsq = large = true; }
	SUBCASE("with metadata of the project") { note = true; }
	SUBCASE("out of core, with metadata of the project") {
		note = true;
		in_memory_bytes = 0;
	}
	SUBCASE("with a splat that is not finite") {
		splats.gaussians[3].scale.x = NAN; // before the marks, so they would move on by one
		dropped = 1;
	}
	SUBCASE("with regions from the same side data") {
		fields = 5;
		for (uint32_t i = 0; i < 20000; i += 2) {
			splats.gaussians[i].semantic = gaussian_pack_semantic(1, 0);
		}
	}
	PackedInt32Array ids;
	ids.resize_initialized(20000);
	for (int i = 0; i < 6000; ++i) { // two islands, a third of the world
		ids.set(7000 + i, 1 + i / 3000);
	}
	side["fields"] = fields;
	side["island_ids"] = ids;
	metadata["gs_ply_semantics"] = side;
	if (note) {
		metadata["note"] = "kept";
	}
	IMPORT_NEED(write_plain(splats, dir.input, gsq, metadata));
	if (compressed || tree) {
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = FAILED;
		Ref<GaussianSplatWorld> world = loader.load_resident(dir.input, &error);
		IMPORT_NEED(world.is_valid());
		if (tree) { // the bake refuses the marks, so they come after it
			world->set_metadata(regions_only());
			IMPORT_NEED(world->bake_hlod() == OK);
			world->set_metadata(metadata);
		}
		Saver saver;
		IMPORT_NEED(saver.save_with_payload_mode(world, dir.input, compressed ? Saver::SAVE_PAYLOAD_RESIDENT_COMPRESSED : Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED) == OK);
	}
	const String before = FileAccess::get_sha256(dir.input);
	std::vector<Record> expected, stored;
	IMPORT_NEED(loaded_records(dir.input, expected));
	if (dropped > 0) {
		expected.clear();
		for (uint32_t i = 0; i < 20000; ++i) {
			if (i != 3) {
				expected.emplace_back();
				expected.back().set(splats.gaussians[i], splats.sh.ptr() + size_t(i) * 12, 12);
			}
		}
		std::sort(expected.begin(), expected.end());
	}
	ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(in_memory_bytes);
	ResourceImporterGSplatWorld::set_lossless_gsq_bytes_for_test(large ? 0 : -1);
	Dictionary md;
	String warnings;
	Error error = FAILED;
	{
		ImportWarnings heard;
		error = import_paged(dir.input, output, &md);
		warnings = heard.all;
	}
	ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(-1);
	ResourceImporterGSplatWorld::set_lossless_gsq_bytes_for_test(-1);
	CHECK(error == OK);
	IMPORT_NEED(error == OK);
	CHECK_MESSAGE(String(md.get("output_format", "")) == "paged_v4", warnings);
	CHECK(String(md.get("paged_v4_codec", "")) == (large ? "gsq" : "none"));
	CHECK(int64_t(md.get("splat_count", 0)) == 20000 - dropped);
	CHECK(int64_t(md.get("paged_v4_island_splats", -1)) == 6000);
	CHECK(String(md.get("paged_v4_builder", "")) == (gsq || in_memory_bytes == 0 ? "out_of_core" : "in_memory"));
	CHECK(String(md.get("paged_v4_rewritten_reason", "")).is_empty() == (dropped == 0)); // no second copy of the splats on the disk
	CHECK(int64_t(md.get("paged_v4_dropped_splats", -1)) == dropped);
	CHECK_MESSAGE((warnings.contains("6000 of the 20000 splats") && warnings.contains("marked as islands") && warnings.contains("stay in the source file") && warnings.contains("island_output_dir")), warnings);
	CHECK_MESSAGE(warnings.contains("export the world as format version 3 first") == (compressed || tree || dropped > 0), warnings); // build() refuses these
	GaussianSplatHlodPagedSource::Info info;
	Dictionary kept;
	IMPORT_NEED(package_records(output, stored, info, kept));
	if (large) {
		CHECK(stored.size() == expected.size()); // rounded; the case above compares the values
	} else {
		CHECK(same_splats(expected, stored));
	}
	CHECK_FALSE(Dictionary(kept.get("gs_ply_semantics", Dictionary())).has("island_ids"));
	CHECK(Array(kept.get("regions", Array())).size() == 2);
	CHECK(kept.has("note") == note);
	CHECK(route_takes(load_world(output)));
	CHECK(FileAccess::get_sha256(dir.input) == before);
	CHECK(names(dir.dir) == PackedStringArray({ "input.gsplatworld", "out.gsplatworld", "scratch" })); // no island files
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] import of an old source too large for memory keeps the metadata of the project in the package") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	const PackedByteArray bytes = FileAccess::get_file_as_bytes("tests/fixtures/legacy_world_producer/plain_v1_streamable.gsplatworld");
	IMPORT_NEED((!bytes.is_empty() && TestHlodD2AutoTree::write_bytes(dir.input, bytes)));
	ResourceImporterGSplatWorld::set_in_memory_admission_bytes_for_test(100);
	Dictionary md;
	String warnings;
	{
		ImportWarnings heard;
		CHECK(import_paged(dir.input, output, &md) == OK);
		warnings = heard.all;
	}
	ResourceImporterGSplatWorld::set_in_memory_admission_bytes_for_test(-1);
	CHECK_MESSAGE(String(md.get("output_format", "")) == "paged_v4", warnings);
	CHECK(String(md.get("paged_v4_rewritten_reason", "")).contains("hlod_cpu_admission_limit"));
	const Ref<GaussianSplatWorld> source = load_world(dir.input), world = load_world(output);
	IMPORT_NEED((source.is_valid() && world.is_valid()));
	CHECK_FALSE(source->get_metadata().is_empty());
	for (const Variant &key : source->get_metadata().keys()) { CHECK_MESSAGE(world->get_metadata().has(key), String(key)); }
	CHECK(names(dir.dir) == PackedStringArray({ "input.gsplatworld", "out.gsplatworld", "scratch" }));
}

// A few splats of a training run may not be finite. They draw nothing; the world must not stay off the route for them.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] import leaves splats out that are not finite, says which, and builds no package from a source with too many") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	constexpr uint32_t COUNT = 20000, LIMIT = 20; // one in 1000
	Splats splats = make_splats(COUNT, true);
	Dictionary source_metadata = regions_only();
	uint32_t broken = 3;
	int64_t in_memory_bytes = -1;
	bool compressed = false;
	SUBCASE("in memory") {}
	SUBCASE("out of core") { in_memory_bytes = 0; }
	SUBCASE("compressed") { compressed = true; }
	SUBCASE("as many as allowed") { broken = LIMIT; }
	SUBCASE("one more") { broken = LIMIT + 1; }
	SUBCASE("with one value of side data for every splat") {
		PackedInt32Array ids;
		ids.resize_initialized(COUNT); // no islands
		Dictionary side;
		side["fields"] = 4;
		side["island_ids"] = ids;
		source_metadata["gs_ply_semantics"] = side;
	}
	// Each breaks another field, spread over several runs; the first ones are 7, 907 and 1807.
	for (uint32_t i = 0; i < broken; ++i) {
		Gaussian &g = splats.gaussians[7 + i * 900];
		switch (i % 5) {
			case 0: g.scale.x = NAN; break;
			case 1: g.position.y = INFINITY; break;
			case 2: splats.sh[size_t(7 + i * 900) * 12 + 11].z = NAN; break;
			case 3: g.opacity = NAN; break;
			case 4: g.rotation.w = -INFINITY; break;
		}
	}
	IMPORT_NEED(write_plain(splats, dir.input, false, source_metadata));
	std::vector<Record> expected;
	for (uint32_t i = 0; i < COUNT; ++i) {
		if (i < 7 || (i - 7) % 900 != 0 || (i - 7) / 900 >= broken) {
			expected.emplace_back();
			expected.back().set(splats.gaussians[i], splats.sh.ptr() + size_t(i) * 12, 12);
		}
	}
	std::sort(expected.begin(), expected.end());
	if (compressed) {
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = FAILED;
		Ref<GaussianSplatWorld> world = loader.load_resident(dir.input, &error);
		Saver saver;
		IMPORT_NEED((world.is_valid() && saver.save_with_payload_mode(world, dir.input, Saver::SAVE_PAYLOAD_RESIDENT_COMPRESSED) == OK));
	}
	const String before = FileAccess::get_sha256(dir.input);
	Dictionary md;
	String warnings, errors;
	ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(in_memory_bytes);
	Error error = FAILED;
	{
		ImportWarnings heard;
		ImportErrors heard_errors;
		error = import_paged(dir.input, output, &md);
		warnings = heard.all;
		errors = heard_errors.all;
	}
	ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(-1);
	CHECK(FileAccess::get_sha256(dir.input) == before);
	if (broken > LIMIT) {
		CHECK_MESSAGE(error == OK, errors);
		CHECK_STAND_IN(output, md, "paged_v4_too_many_splats_not_finite: 21 of 20000", false);
		CHECK_MESSAGE((errors.contains("21 of 20000") && errors.contains("damaged") && errors.contains(dir.input)), errors);
		CHECK(names(dir.dir) == PackedStringArray({ "input.gsplatworld", "out.gsplatworld", "scratch" }));
		return;
	}
	CHECK_MESSAGE(error == OK, errors);
	IMPORT_NEED(error == OK);
	CHECK(String(md.get("output_format", "")) == "paged_v4");
	CHECK(int64_t(md.get("splat_count", 0)) == COUNT - broken);
	CHECK(int64_t(md.get("paged_v4_dropped_splats", 0)) == broken);
	const PackedInt64Array first = md.get("paged_v4_first_dropped_splats", PackedInt64Array());
	CHECK(first.size() == int(MIN(broken, 8u)));
	CHECK((first.size() >= 3 && first[0] == 7 && first[1] == 907 && first[2] == 1807));
	CHECK_MESSAGE((warnings.contains(vformat("%d of the 20000 splats", broken)) && warnings.contains(dir.input) && warnings.contains("index 7, 907, 1807")), warnings);
	CHECK(warnings.contains("and more") == (broken > 8));
	std::vector<Record> stored;
	GaussianSplatHlodPagedSource::Info info;
	Dictionary metadata;
	IMPORT_NEED(package_records(output, stored, info, metadata));
	CHECK(same_splats(expected, stored));
	CHECK(route_takes(load_world(output)));
	CHECK(names(dir.dir) == PackedStringArray({ "input.gsplatworld", "out.gsplatworld", "scratch" }));
}

// The renderer draws a splat whose normal, area or brush value is not finite. Leaving such splats out would thin the world.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] import keeps splats whose normal, area or brush value is not finite, whatever their number") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	Splats splats = make_splats(20000, true);
	for (uint32_t i = 0; i < 4000; ++i) { // far more than the limit for splats that are left out
		Gaussian &g = splats.gaussians[i * 5];
		switch (i % 4) {
			case 0: g.normal.y = NAN; break;
			case 1: g.area = INFINITY; break;
			case 2: g.stroke_age = NAN; break;
			case 3: g.brush_axes.x = NAN; break;
		}
	}
	SUBCASE("in memory") {}
	SUBCASE("out of core") { ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(0); }
	IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
	Dictionary md;
	String warnings;
	Error error = FAILED;
	{
		ImportWarnings heard;
		error = import_paged(dir.input, output, &md);
		warnings = heard.all;
	}
	ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(-1);
	CHECK(error == OK);
	IMPORT_NEED(error == OK);
	CHECK(String(md.get("output_format", "")) == "paged_v4");
	CHECK(int64_t(md.get("splat_count", 0)) == 20000);
	CHECK(int64_t(md.get("paged_v4_dropped_splats", -1)) == 0);
	CHECK(int64_t(md.get("paged_v4_repaired_splats", -1)) == 4000);
	CHECK_MESSAGE((warnings.contains("4000 splats") && warnings.contains("zero")), warnings);
	std::vector<Record> expected, stored;
	for (uint32_t i = 0; i < 20000; ++i) {
		Gaussian g = splats.gaussians[i];
		if (i % 5 == 0) {
			const uint32_t broken = i / 5;
			if (broken < 4000) {
				switch (broken % 4) {
					case 0: g.normal.y = 0.0f; break; // the other two components stay
					case 1: g.area = 0.0f; break;
					case 2: g.stroke_age = 0.0f; break;
					case 3: g.brush_axes.x = 0.0f; break;
				}
			}
		}
		expected.emplace_back();
		expected.back().set(g, splats.sh.ptr() + size_t(i) * 12, 12);
	}
	std::sort(expected.begin(), expected.end());
	GaussianSplatHlodPagedSource::Info info;
	Dictionary metadata;
	IMPORT_NEED(package_records(output, stored, info, metadata));
	CHECK(same_splats(expected, stored));
}

// Which numbers of broken splats a source may have: the floor for small worlds, a block of the copy that ends up empty, and a
// lost block in a world so large that one in 1000 would not see it.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] import tells a few broken splats from a damaged source") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	uint32_t count = 2000, first = 4090, broken = 16; // the row crosses from one block of the copy into the next
	int64_t in_a_row = -1;
	bool damaged = false, mode_2d = false;
	SUBCASE("16 of 2000") { first = 100; }
	SUBCASE("17 of 2000") {
		first = 100;
		broken = 17;
		damaged = true;
	}
	SUBCASE("a block of the copy without any splat left, 2D") {
		count = 4096 + 10;
		first = 4096;
		broken = 10;
		mode_2d = true;
	}
	// The real limit in a row, 1024, binds from 1,024,000 splats on. Lowered to 12, 20,000 splats show it.
	SUBCASE("as many in a row as allowed") {
		count = 20000;
		broken = 12;
		in_a_row = 12;
	}
	SUBCASE("one more in a row") {
		count = 20000;
		broken = 13;
		in_a_row = 12;
		damaged = true;
	}
	ResourceImporterGSplatWorld::set_max_dropped_in_a_row_for_test(in_a_row);
	{
		Splats splats = make_splats(count, true);
		for (uint32_t i = 0; i < broken; ++i) {
			splats.gaussians[first + i].opacity = NAN;
		}
		IMPORT_NEED(write_plain(splats, dir.input, false, regions_only(), mode_2d));
	}
	Dictionary md;
	CHECK(import_paged(dir.input, output, &md) == OK);
	ResourceImporterGSplatWorld::set_max_dropped_in_a_row_for_test(-1);
	CHECK(String(md.get("output_format", "")) == (damaged ? "" : "paged_v4"));
	CHECK(int64_t(md.get("splat_count", 0)) == (damaged ? 0 : int64_t(count) - broken));
	CHECK(String(md.get("paged_v4_refusal", "")) == (!damaged ? String() : broken == 17 ? String("paged_v4_too_many_splats_not_finite: 17 of 2000") : String("paged_v4_too_many_splats_not_finite: 13 of 20000, 13 in a row")));
	const Ref<GaussianSplatWorld> world = load_world(output);
	IMPORT_NEED(world.is_valid());
	CHECK((damaged || world->get_2d_mode() == mode_2d));
	CHECK(route_takes(world) == !damaged);
	CHECK(gs_hlod_world_route_check::import_failure(**world).failed == damaged);
}

// What goes wrong after the source was read once. The hooks reach the code between the passes.
struct RewriteScanHook {
	static inline String path;
	static void change_source() {
		Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ_WRITE);
		if (file.is_valid()) {
			file->seek(gs_world_format::kPrefixBytes + 4096 + 12); // the opacity or another value of an early splat
			file->store_float(0.123f);
		}
	}
	// What the splats do not show, such as the metadata.
	static void append_a_byte() {
		Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ_WRITE);
		if (file.is_valid()) {
			file->seek_end();
			file->store_8(0);
		}
	}
	static void write_the_same_byte() {
		OS::get_singleton()->delay_usec(2100000); // the time of a file counts in seconds
		Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ_WRITE);
		if (file.is_valid()) {
			const uint8_t byte = file->get_8();
			file->seek(0);
			file->store_8(byte);
		}
	}
	explicit RewriteScanHook(void (*p_hook)()) { ResourceImporterGSplatWorld::set_rewrite_scan_done_hook_for_test(p_hook); }
	~RewriteScanHook() { ResourceImporterGSplatWorld::set_rewrite_scan_done_hook_for_test(nullptr); }
};

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] import never mixes two states of a source that changes while it is written again") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	Splats splats = make_splats(20000, true);
	splats.gaussians[7].scale.x = NAN;
	IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
	const String before = FileAccess::get_sha256(dir.input);
	const uint64_t time_before = FileAccess::get_modified_time(dir.input);
	RewriteScanHook::path = dir.input;
	void (*change)() = nullptr;
	SUBCASE("a splat") { change = &RewriteScanHook::change_source; }
	SUBCASE("the size alone") { change = &RewriteScanHook::append_a_byte; }
	SUBCASE("the time alone") { change = &RewriteScanHook::write_the_same_byte; }
	{
		const RewriteScanHook hook(change);
		ImportErrors errors;
		Dictionary changed;
		CHECK(import_paged(dir.input, output, &changed) == OK);
		CHECK_STAND_IN(output, changed, "paged_v4_source_changed", true);
		CHECK_MESSAGE((errors.all.contains("paged_v4_source_changed") && errors.all.contains("changed during the import")), errors.all);
	}
	CHECK((FileAccess::get_sha256(dir.input) != before || FileAccess::get_modified_time(dir.input) != time_before)); // or the hook did nothing
	CHECK(names(dir.dir) == PackedStringArray({ "input.gsplatworld", "out.gsplatworld", "scratch" }));
	Dictionary md;
	CHECK(import_paged(dir.input, output, &md) == OK);
	CHECK(String(md.get("output_format", "")) == "paged_v4");
}

// The drive fills up after the importer's own check: the writer of the copy asks again.
struct DiskFullAfterCheck {
	int calls = 0;
	static uint64_t hook(const String &, void *p_user) { return uint64_t(++static_cast<DiskFullAfterCheck *>(p_user)->calls); }
	DiskFullAfterCheck() {
		gs_world_writer::Writer::free_space_test_hook = &hook;
		gs_world_writer::Writer::free_space_test_userdata = this;
	}
	~DiskFullAfterCheck() {
		gs_world_writer::Writer::free_space_test_hook = nullptr;
		gs_world_writer::Writer::free_space_test_userdata = nullptr;
	}
};

// A build that waits after its first tile, with the builder's only slot taken.
struct HeldBuild {
	Semaphore reached, go_on;
	std::atomic<bool> holds{ false };
	Dictionary result;
	static void hold(void *p_self) {
		HeldBuild *self = static_cast<HeldBuild *>(p_self);
		if (!self->holds.exchange(true)) {
			self->reached.post();
			self->go_on.wait();
		}
	}
};

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] an import that cannot finish the way over a rewritten source gives an empty world and names what to do") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const OutOfCoreOnly out_of_core;
	const String output = dir.dir.path_join("out.gsplatworld");
	IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, false, regions_only()));
	{
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = FAILED;
		Ref<GaussianSplatWorld> world = loader.load_resident(dir.input, &error);
		Saver saver;
		IMPORT_NEED((world.is_valid() && world->bake_hlod() == OK && saver.save_with_payload_mode(world, dir.input, Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED) == OK));
	}
	ResourceImporterGSplatWorld::set_in_memory_admission_bytes_for_test(100); // too large for memory because of its tree
	Dictionary md;
	String errors;
	SUBCASE("the disk is full") {
		DiskFullAfterCheck disk;
		ImportErrors heard;
		CHECK(import_paged(dir.input, output, &md) == OK);
		errors = heard.all;
		CHECK_MESSAGE(disk.calls > 0, "nobody asked for the free space");
		CHECK_MESSAGE((errors.contains("disk") && errors.contains("Free the space")), errors);
	}
	SUBCASE("another build is running") {
		const String other = dir.scratch.path_join("other.gsplatworld");
		IMPORT_NEED(write_plain(make_splats(70000, false), other, false, regions_only()));
		HeldBuild held;
		std::thread build([&]() {
			Dictionary options = dir.options(1);
			options["max_tile_splats"] = 65536;
			gs_hlod::TiledBakeTestHooks tiled;
			tiled.tile_completed = &HeldBuild::hold;
			tiled.userdata = &held;
			GaussianSplatHlodAutoTree::TestHooks hooks;
			hooks.tiled = &tiled;
			held.result = GaussianSplatHlodAutoTree::build_streamed_for_test(other, dir.scratch.path_join("other_out.gsplatworld"), options, hooks);
			held.reached.post(); // also when it never got to a tile
		});
		held.reached.wait();
		CHECK(held.holds.load());
		{
			ImportErrors heard;
			CHECK(import_paged(dir.input, output, &md) == OK);
			errors = heard.all;
		}
		held.go_on.post();
		build.join();
		CHECK_MESSAGE(int(held.result.get("error", -1)) == OK, String(held.result.get("reason", "")));
		CHECK_MESSAGE((errors.contains("auto_tree_busy") && errors.contains("Import again when it is done")), errors);
	}
	ResourceImporterGSplatWorld::set_in_memory_admission_bytes_for_test(-1);
	CHECK_STAND_IN(output, md, "writing it again as a plain world did not help", true);
	CHECK_FALSE(errors.contains("format version 3 without an HLOD tree")); // the remedy for the limit, which is not what stopped it
	CHECK_FALSE(DirAccess::dir_exists_absolute(ResourceImporterGSplatWorld::paged_staging_dir_for_test(output)));
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] the advice for a source that was refused twice is about the second refusal") {
	const auto advice = [](Error p_error, const char *p_reason) {
		return ResourceImporterGSplatWorld::paged_failure_remedy_for_test("hlod_cpu_admission_limit", p_error, p_reason);
	};
	for (const char *reason : { "deadline", "limit_ram: x", "limit_scratch: x" }) {
		CHECK_MESSAGE(advice(ERR_TIMEOUT, reason).begins_with("The import's limits are"), reason, ": ", advice(ERR_TIMEOUT, reason));
	}
	CHECK(advice(ERR_INVALID_DATA, "v4_metadata_not_representable").contains("16 MiB"));
	CHECK(advice(ERR_INVALID_DATA, "hlod_region_encoding_merge_target_exceeded: x").begins_with("Too many different regions"));
	CHECK(advice(ERR_FILE_CANT_WRITE, "paged_v4_rewrite_failed: x").contains("Free the space"));
	CHECK(advice(ERR_BUSY, "auto_tree_busy").contains("when it is done"));
	CHECK(advice(ERR_OUT_OF_MEMORY, "x").contains("free memory"));
	// Nothing known about the second one: the advice for the first.
	CHECK(advice(ERR_BUG, "x").contains("CPU snapshot limit"));
}

// GSQ stores some fields once per page, and a package has one page per tree node. A source has pages of its own for each value.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a large GSQ source with splats of several palettes, brushes or colour encodings gets an exact package") {
	const GsqStaysGsq gsq_stays_gsq;
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	Splats splats = make_splats(20000, true);
	bool mixed = true;
	SUBCASE("one value for all") {
		mixed = false;
		for (Gaussian &gaussian : splats.gaussians) {
			gaussian.painterly_meta = 3;
			gaussian.stroke_age = 0.5f;
		}
	}
	SUBCASE("palette and brush") {
		for (uint32_t i = 0; i < 20000; i += 3) {
			splats.gaussians[i].painterly_meta = 3;
			splats.gaussians[i].stroke_age = 0.5f;
		}
	}
	SUBCASE("area") { splats.gaussians[19999].area = 0.002f; }
	SUBCASE("colour encoding") {
		for (uint32_t i = 10000; i < 20000; ++i) {
			splats.gaussians[i].render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LEGACY_BIAS);
		}
	}
	IMPORT_NEED(write_plain(splats, dir.input, true, regions_only()));
	Dictionary md;
	CHECK(import_paged(dir.input, output, &md) == OK);
	CHECK_MESSAGE(String(md.get("output_format", "")) == "paged_v4", String(md.get("paged_v4_refusal", "")));
	CHECK(String(md.get("paged_v4_codec", "")) == (mixed ? "none" : "gsq"));
	CHECK(String(md.get("paged_v4_codec_reason", "")) == (mixed ? "gsq_source_mixed_page_constants" : "gsq_source_over_lossless_limit"));
	if (mixed) {
		std::vector<Record> source, stored;
		GaussianSplatHlodPagedSource::Info info;
		Dictionary metadata;
		IMPORT_NEED((source_records(dir.input, source) && package_records(output, stored, info, metadata)));
		IMPORT_NEED((source.size() == 20000 && stored.size() == source.size()));
		uint32_t changed = 0;
		for (size_t i = 0; i < source.size(); ++i) {
			changed += source[i].rest != stored[i].rest ? 1 : 0;
		}
		CHECK(changed == 0);
	}
}

struct CopyFails {
	CopyFails() { ResourceImporterGSplatWorld::set_copy_error_for_test(ERR_FILE_CANT_WRITE); }
	~CopyFails() { ResourceImporterGSplatWorld::set_copy_error_for_test(OK); }
};

// A new importer version runs every import again. A failed one takes a working world away.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] an import on a full disk keeps the world working") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const OutOfCoreOnly out_of_core;
	const String output = dir.dir.path_join("out.gsplatworld"), digests = output.get_basename() + ".md5";
	IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, false, regions_only()));
	const auto write_digests = [&](bool p_succeeded) { // as EditorFileSystem does after an import
		const Ref<FileAccess> file = FileAccess::open(digests, FileAccess::WRITE);
		if (file.is_valid()) {
			file->store_line("source_md5=\"" + FileAccess::get_md5(dir.input) + "\"");
			if (p_succeeded) {
				const Vector<String> files = { output };
				file->store_line("dest_md5=\"" + FileAccess::get_multiple_md5(files) + "\"\n");
			}
		}
	};
	Dictionary md;
	SUBCASE("with room for the empty world") {
		{
			BuildsOnFullDisk disk;
			ImportErrors errors;
			CHECK(import_paged(dir.input, output, &md) == OK);
			CHECK(disk.builds == 1);
			CHECK_MESSAGE((errors.all.contains("disk") && errors.all.contains("or start the editor again")), errors.all);
		}
		CHECK_STAND_IN(output, md, "disk", true);
		Dictionary again;
		CHECK(import_paged(dir.input, output, &again) == OK); // the next import, with room
		CHECK(String(again.get("output_format", "")) == "paged_v4");
	}
	SUBCASE("a package of the previous import stays") {
		IMPORT_NEED(import_paged(dir.input, output) == OK);
		write_digests(true);
		const String before = FileAccess::get_sha256(output);
		ImportErrors errors;
		SUBCASE("the disk is full") {
			BuildsOnFullDisk disk;
			CHECK(import_paged(dir.input, output, &md) == OK);
			CHECK_MESSAGE(errors.all.contains("disk"), errors.all);
		}
		SUBCASE("no memory") {
			gs_vector_alloc_force_failure_at("gs_auto_tree hash_file buffer");
			CHECK(import_paged(dir.input, output, &md) == OK);
			gs_vector_alloc_clear_forced_failure();
			CHECK_MESSAGE(errors.all.contains("limit_ram"), errors.all);
		}
		CHECK(FileAccess::get_sha256(output) == before);
		CHECK_MESSAGE((errors.all.contains("keeps the file of its previous import") && errors.all.contains("still loads as before")), errors.all);
		CHECK(bool(md.get("kept_previous_import", false)));
		CHECK(String(md.get("output_format", "")) == "paged_v4");
		CHECK(String(md.get("payload_mode", "")) == "paged_hlod");
	}
	// Nothing draws the old format, so such a file is not kept while there is room to say so.
	SUBCASE("a file of the previous import in the old format does not stay") {
		IMPORT_NEED(write_old_import(dir.input, output) == OK);
		write_digests(true);
		BuildsOnFullDisk disk;
		ImportErrors errors;
		CHECK(import_paged(dir.input, output, &md) == OK);
		CHECK_STAND_IN(output, md, "disk", true);
	}
#ifdef WINDOWS_ENABLED
	SUBCASE("a program holds the previous import open") {
		bool paged = true;
		SUBCASE("a package") {}
		SUBCASE("the old format") { paged = false; }
		IMPORT_NEED((paged ? import_paged(dir.input, output) : write_old_import(dir.input, output)) == OK);
		write_digests(true);
		const String before = FileAccess::get_sha256(output);
		Ref<FileAccess> held = FileAccess::open(output, FileAccess::READ); // does not share delete access (#714)
		IMPORT_NEED(held.is_valid());
		ImportErrors errors;
		CHECK(import_paged(dir.input, output, &md) == OK);
		held.unref();
		CHECK_MESSAGE((errors.all.contains("paged_v4_replace_failed") && errors.all.contains("keeps the file of its previous import")), errors.all);
		CHECK_MESSAGE(errors.all.contains("nothing draws") == !paged, errors.all); // not silently empty
		CHECK(String(md.get("output_format", "")) == (paged ? "paged_v4" : "streamable"));
		CHECK(ResourceImporterGSplatWorld::is_retry_due(dir.input) == !paged);
		CHECK(FileAccess::get_sha256(output) == before);
	}
#endif
	SUBCASE("without any room") {
		bool paged = true;
		SUBCASE("the previous import is a package") {}
		SUBCASE("the previous import has the old format") { paged = false; }
		IMPORT_NEED((paged ? import_paged(dir.input, output) : write_old_import(dir.input, output)) == OK);
		const String before = FileAccess::get_sha256(output);
		BuildsOnFullDisk disk;
		const CopyFails copy_fails;
		ImportErrors errors;
		CHECK(import_paged(dir.input, output) != OK); // nothing says what the file was made from
		write_digests(false);
		CHECK(import_paged(dir.input, output) != OK); // the previous import failed
		CHECK_FALSE(errors.all.contains("previous import"));
		write_digests(true);
		CHECK(import_paged(dir.input, output, &md) == OK);
		CHECK_MESSAGE((errors.all.contains("keeps the file of its previous import") && errors.all.contains("press Reimport")), errors.all);
		CHECK_MESSAGE(errors.all.contains("nothing draws") == !paged, errors.all);
		CHECK(bool(md.get("kept_previous_import", false)));
		CHECK(String(md.get("output_format", "")) == (paged ? "paged_v4" : "streamable"));
		CHECK(bool(md.get("paged_v4", !paged)) == paged);
		CHECK(String(md.get("paged_v4_refusal", "")).is_empty() == paged);
		CHECK(int64_t(md.get("splat_count", 0)) == 3000);
		IMPORT_NEED(write_plain(make_splats(2000, true), dir.input, false, regions_only()));
		CHECK(import_paged(dir.input, output) != OK); // the old file shows another source
		CHECK(FileAccess::get_sha256(output) == before);
	}
}

// Island ids are the only metadata that grows with the splats, and they do not get into the package. Here blanks make the
// metadata as large as that of a world with many marked splats.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] island ids do not count for the size of the metadata an import takes") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const OutOfCoreOnly out_of_core;
	const String output = dir.dir.path_join("out.gsplatworld");
	bool gsq = false, large_note = false, many_ids = false;
	int marked = 500;
	uint64_t padded = uint64_t(33) << 20; // over a 128th of the 4 GiB a build may reserve
	SUBCASE("uncompressed") {}
	SUBCASE("GSQ") { gsq = true; }
	SUBCASE("ids instead of blanks") { many_ids = true; } // the importer takes them out before it measures the rest
	SUBCASE("all ids are 0") { marked = 0; }
	SUBCASE("exactly a 128th of the usual limit, which has to hold more than the metadata") { padded = uint64_t(32) << 20; }
	SUBCASE("other metadata counts") { large_note = true; }
	Dictionary metadata = regions_only(), side;
	PackedInt32Array ids;
	ids.resize_initialized(3000);
	for (int i = 0; i < marked; ++i) {
		ids.set(i, 1);
	}
	side["fields"] = 4;
	side["island_ids"] = ids;
	metadata["gs_ply_semantics"] = side;
	if (large_note) {
		metadata["note"] = String("x").repeat(33 << 20);
	}
	IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, gsq, metadata));
	if (!large_note) {
		PackedByteArray bytes = FileAccess::get_file_as_bytes(dir.input);
		const uint64_t offset = peek<uint64_t>(bytes, 88), size = peek<uint64_t>(bytes, 96);
		IMPORT_NEED((size > 2 && offset + size == uint64_t(bytes.size()) && bytes[offset + size - 1] == '}'));
		if (many_ids) { // "0,0,..." at the front of the array, more than there are splats
			const String text = String::utf8(reinterpret_cast<const char *>(bytes.ptr() + offset), size);
			const int at = text.find("[", text.find("island_ids")) + 1;
			IMPORT_NEED((at > 0 && text.length() == int64_t(size)));
			padded += (padded - size) % 2;
			bytes.resize(offset + padded);
			uint8_t *json = bytes.ptrw() + offset;
			memmove(json + at + (padded - size), json + at, size - at);
			for (uint64_t i = 0; i < padded - size; i += 2) {
				json[at + i] = '0';
				json[at + i + 1] = ',';
			}
		} else {
			bytes.resize(offset + padded);
			memset(bytes.ptrw() + offset + size - 1, ' ', padded - size);
			bytes.set(offset + padded - 1, '}');
		}
		poke<uint64_t>(bytes, 96, padded);
		IMPORT_NEED(TestHlodD2AutoTree::write_bytes(dir.input, bytes));
	}
	Dictionary md;
	CHECK(import_paged(dir.input, output, &md) == OK);
	if (!large_note) {
		CHECK_MESSAGE(String(md.get("output_format", "")) == "paged_v4", String(md.get("paged_v4_refusal", "")));
		CHECK(int64_t(md.get("paged_v4_island_splats", -1)) == marked);
		CHECK(int64_t(md.get("splat_count", 0)) == 3000);
	} else {
		CHECK(String(md.get("paged_v4_refusal", "")) == "limit_ram: paged_v4_source_metadata");
		CHECK_STAND_IN(output, md, "limit_ram: paged_v4_source_metadata", false);
	}
}

// Writing the source again needs disk space for a second copy of the splats. Without it an empty world says so.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] import checks the disk space before it writes a source again") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	Splats splats = make_splats(20000, true);
	splats.gaussians[7].scale.x = NAN;
	IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
	ResourceImporterGSplatWorld::set_free_disk_bytes_for_test(int64_t(70) << 20);
	Dictionary md;
	{
		ImportErrors errors;
		CHECK(import_paged(dir.input, output, &md) == OK);
		// 19,999 splats of 288 bytes, the builder's sorted copy, the package at 4/3, and 64 MiB that stay free.
		CHECK_MESSAGE((errors.all.contains("paged_v4_rewrite_disk: needs 83 MiB, 70 MiB free") && errors.all.contains("Free the space")), errors.all);
	}
	CHECK_STAND_IN(output, md, "paged_v4_rewrite_disk", true);
	ResourceImporterGSplatWorld::set_free_disk_bytes_for_test(-1);
	CHECK(import_paged(dir.input, output, &md) == OK);
	CHECK(String(md.get("output_format", "")) == "paged_v4");
	CHECK(names(dir.dir) == PackedStringArray({ "input.gsplatworld", "out.gsplatworld", "scratch" }));
}

#ifdef WINDOWS_ENABLED
// A displayed V4 world opens its file for every node it reads. Windows refuses to replace a file that is open.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] an import waits for a read of the file it replaces") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, false, regions_only()));
	IMPORT_NEED(import_paged(dir.input, output) == OK);
	IMPORT_NEED(write_plain(make_splats(4000, true), dir.input, false, regions_only()));
	Ref<FileAccess> held = FileAccess::open(output, FileAccess::READ);
	IMPORT_NEED(held.is_valid());
	const String staged = ResourceImporterGSplatWorld::paged_staging_dir_for_test(output).path_join("w.gsplatworld");
	std::atomic<bool> seen{ false };
	std::thread reader([&]() {
		// Ends the read half a second after the new package is there, long after its check.
		const uint64_t until = OS::get_singleton()->get_ticks_msec() + 30000;
		while (!FileAccess::exists(staged) && OS::get_singleton()->get_ticks_msec() < until) {
			OS::get_singleton()->delay_usec(200);
		}
		seen.store(FileAccess::exists(staged));
		OS::get_singleton()->delay_usec(500000);
		held.unref();
	});
	const Error error = import_paged(dir.input, output);
	reader.join();
	CHECK_MESSAGE(seen.load(), "the read did not overlap the import");
	CHECK(error == OK);
	const Ref<GaussianSplatWorld> world = load_world(output);
	IMPORT_NEED(world.is_valid());
	CHECK(world->get_splat_count() == 4000);
}
#endif

// Version 7 stored hlod/output_format = 0 in every .import file, chosen or not. Godot passes stored values on, so the
// reimport that version 8 triggers sees it. The world must end up on the HLOD route, and the user must read why.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a project imported by version 7 moves to the paged package and is told so once") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, false, regions_only()));
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	CHECK(importer->get_format_version() == 9); // a .import file of version 7 is older, so the editor imports it again,
	// but only if it looks at the file. In a project it knows it does so when the settings string changed (version 7: empty)
	// and the import's metadata is not valid (version 7 recorded no version). A new import must be valid, or it would repeat.
	CHECK(importer->get_import_settings_string().begins_with("format_version=9;only_packages")); // the start after a full disk adds to it
	CHECK_FALSE(importer->are_import_settings_valid(dir.input, Dictionary()));
	{
		Dictionary old_metadata, metadata;
		old_metadata["output_format"] = "streamable";
		CHECK_FALSE(importer->are_import_settings_valid(dir.input, old_metadata));
		IMPORT_NEED(import_paged(dir.input, output, &metadata) == OK);
		CHECK(importer->are_import_settings_valid(dir.input, metadata));
		// An import of version 9 that kept the old format is due as well, but once for each start.
		const String elsewhere = dir.dir.path_join("not_imported_in_this_process.gsplatworld");
		CHECK(importer->are_import_settings_valid(elsewhere, metadata));
		metadata["output_format"] = "streamable";
		CHECK_FALSE(importer->are_import_settings_valid(elsewhere, metadata));
		CHECK(importer->are_import_settings_valid(dir.input, metadata));
	}
	HashMap<StringName, Variant> options = default_options();
	// The .import file keeps only offered options, so an old key is gone after one import and the warning with it.
	CHECK(options.is_empty());
	const auto run = [&](String &r_warnings) {
		ImportWarnings warnings;
		const Error error = import_with_options(dir.input, output, options);
		r_warnings = warnings.all;
		return error;
	};
	// Version 7 and version 8 named the option differently, and 0 was the old format in both.
	for (const char *key : { ResourceImporterGSplatWorld::LEGACY_OPTION_OUTPUT_FORMAT, ResourceImporterGSplatWorld::OPTION_WORLD_FORMAT }) {
		CAPTURE(String(key));
		String warnings;
		options.clear();
		options[StringName(key)] = 0;
		CHECK(run(warnings) == OK);
		CHECK(route_takes(load_world(output)));
		CHECK_MESSAGE((warnings.count("is ignored") == 1 && warnings.contains(dir.input)), warnings);
		// Somebody who had already chosen the package reads nothing.
		options[StringName(key)] = 1;
		CHECK(run(warnings) == OK);
		CHECK(route_takes(load_world(output)));
		CHECK_FALSE(warnings.contains("is ignored"));
	}
}

// The log says once why a world is not drawn: the import does, and the nodes that show the world only where it did not.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] the log names an import's refusal once - by the import, or by the first node with the world") {
	SceneTree *tree = SceneTree::get_singleton();
	Window *root = tree ? tree->get_root() : nullptr;
	IMPORT_NEED((root && root->get_world_3d().is_valid()));
	GaussianSplatSceneDirector *owned = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	struct OwnedDirector {
		GaussianSplatSceneDirector *director;
		~OwnedDirector() { if (director) { memdelete(director); } }
	} owner{ owned };
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	Dictionary md;
	IMPORT_NEED(write_plain(make_splats(3000, true), dir.input, true, too_much_metadata())); // It cannot become a package.
	String refusal;
	{
		ImportErrors said;
		IMPORT_NEED(import_paged(dir.input, output, &md) == OK);
		refusal = md.get("paged_v4_refusal", "");
		IMPORT_NEED(!refusal.is_empty());
		CHECK_MESSAGE(said.all.contains(refusal), said.all);
	}
	// The imported file as the project loads it: under the path of its source, next to the source's .import.
	const auto imported_as = [&](const String &p_file, const String &p_path, bool p_note) {
		if (p_note) {
			Ref<ConfigFile> config;
			config.instantiate();
			config->set_value("remap", "importer", "gaussian_splat_world");
			config->set_value("remap", "type", "GaussianSplatWorld");
			config->set_value("remap", "path", p_file);
			config->set_value("remap", "metadata", md);
			if (config->save(p_path + ".import") != OK) { return Ref<GaussianSplatWorld>(); }
		}
		Ref<GaussianSplatWorld> world = load_world(p_file);
		if (world.is_valid()) { world->set_path_cache(p_path); }
		return world;
	};
	// Every world a new node in the tree shows, one after the other; the node's messages as they were printed.
	const auto shown = [&](const Vector<Ref<GaussianSplatWorld>> &p_worlds, bool p_errors) {
		ImportWarnings warnings;
		ImportErrors errors;
		GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
		node->set_auto_apply_on_ready(false);
		root->add_child(node);
		for (const Ref<GaussianSplatWorld> &world : p_worlds) {
			node->set_world(world);
			node->apply_world();
			node->apply_world();
		}
		root->remove_child(node);
		memdelete(node);
		String own;
		for (const String &line : (p_errors ? errors.all : warnings.all).split("\n")) {
			if (line.contains("[GaussianSplatWorld3D]") && line.contains("It is not drawn")) { own += line + "\n"; }
		}
		return own;
	};
	const Ref<GaussianSplatWorld> named_by_import = imported_as(output, dir.input, true);
	IMPORT_NEED(named_by_import.is_valid());
	CHECK_MESSAGE(shown({ named_by_import }, true).is_empty(), "the node repeats what the import said");
	CHECK_MESSAGE(shown({ named_by_import }, false).is_empty(), "the node warns about what the import said");

	// The same empty world in a game, where no import ran: an error, once for each file.
	const auto in_a_game = [&](const String &p_source) {
		gs_hlod_world_route_check::ImportFailure failure;
		failure.failed = true;
		failure.source = p_source;
		failure.reason = "a_reason";
		failure.remedy = "Do this.";
		failure.error = int(ERR_INVALID_DATA);
		const String file = dir.dir.path_join("game.gsplatworld");
		return Saver().save_with_payload_mode(gs_hlod_world_route_check::make_failed_import(failure), file, Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED) == OK
				? load_world(file) : Ref<GaussianSplatWorld>();
	};
	const String c_path = dir.dir.path_join("c.gsplatworld"), d_path = dir.dir.path_join("d.gsplatworld");
	const Ref<GaussianSplatWorld> game_c = in_a_game(c_path), game_d = in_a_game(d_path);
	IMPORT_NEED((game_c.is_valid() && game_d.is_valid()));
	const String game = shown({ game_c, game_d }, true);
	CHECK_MESSAGE((game.count("[GaussianSplatWorld3D]") == 2 && game.contains(c_path) && game.contains(d_path) && game.contains("a_reason") &&
						  game.contains("Do this.") && game.contains(gs_hlod_auto_route::IMPORT_FAILED_REASON)),
			game);
	CHECK_MESSAGE(shown({ game_c, game_d }, true).is_empty(), "a second node with the same world reports it again");

	// A file that an earlier version kept in the old format, with its refusal in the import metadata.
	const String other = dir.dir.path_join("other.gsplatworld");
	const Ref<GaussianSplatWorld> unnamed = imported_as(dir.input, other, true); // As in a game, or an editor that did not import it now.
	IMPORT_NEED(unnamed.is_valid());
	const String first = shown({ unnamed }, true);
	CHECK_MESSAGE((first.count("[GaussianSplatWorld3D]") == 1 && first.contains(refusal) && first.contains(other)), first);
	CHECK_MESSAGE(shown({ unnamed }, true).is_empty(), "a second node with the same world warns again");

	// Without a refusal each node speaks for itself, once for each world it is given, and names the file.
	const String a = dir.dir.path_join("a.gsplatworld"), b = dir.dir.path_join("b.gsplatworld");
	const Ref<GaussianSplatWorld> world_a = imported_as(dir.input, a, false), world_b = imported_as(dir.input, b, false);
	IMPORT_NEED((world_a.is_valid() && world_b.is_valid()));
	const String both = shown({ world_a, world_b }, true);
	CHECK_MESSAGE((both.count("[GaussianSplatWorld3D]") == 2 && both.contains(a) && both.contains(b)), both);
}

// Plan 2.8: the scene editor shows why a world will not draw, one text per cause, and nothing for a world the route takes.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] GaussianSplatWorld3D warns about every kind of world file the HLOD route does not take") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const Splats splats = make_splats(3000, true);
	const String disappears = "disappears as soon as a splat object is visible";
	const auto resident = [&]() {
		Ref<GaussianData> data;
		data.instantiate();
		data->set_gaussian_payload(splats.gaussians, splats.sh, 3, 12, false, false);
		Ref<GaussianSplatWorld> world;
		world.instantiate();
		world->set_gaussian_data(data);
		return world;
	};
	SUBCASE("old streamable import") {
		const String output = dir.dir.path_join("out.gsplatworld");
		IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
		IMPORT_NEED(write_old_import(dir.input, output) == OK);
		const Ref<GaussianSplatWorld> world = load_world(output);
		IMPORT_NEED(world.is_valid());
		const String text = world_node_warnings(world);
		CHECK_MESSAGE((text.contains("old streamable format") && text.contains("It is not drawn") && text.contains("Put the .gsplatworld into the project")), text);
		CHECK_MESSAGE(!text.contains("GaussianSplatHlodAutoTree"), text); // It refuses a file that has a tree.
		// The same world with an .import next to it, as the project has it.
		Ref<ConfigFile> config;
		config.instantiate();
		config->set_value("remap", "importer", "gaussian_splat_world");
		config->set_value("remap", "path", output);
		IMPORT_NEED(config->save(dir.input + ".import") == OK);
		world->set_path_cache(dir.input);
		const String imported = world_node_warnings(world);
		CHECK_MESSAGE((imported.contains("Reimport") && !imported.contains("into the project")), imported);
	}
	SUBCASE("the import failed") {
		const String output = dir.dir.path_join("out.gsplatworld");
		Dictionary noted = regions_only(), md;
		noted = too_much_metadata();
		IMPORT_NEED((write_plain(splats, dir.input, true, noted) && import_paged(dir.input, output, &md) == OK));
		const String refusal = md.get("paged_v4_refusal", "");
		IMPORT_NEED(!refusal.is_empty());
		Ref<ConfigFile> config;
		config.instantiate();
		config->set_value("remap", "importer", "gaussian_splat_world");
		config->set_value("remap", "path", output);
		config->set_value("remap", "metadata", md);
		IMPORT_NEED(config->save(dir.input + ".import") == OK);
		const Ref<GaussianSplatWorld> world = load_world(output);
		IMPORT_NEED(world.is_valid());
		world->set_path_cache(dir.input); // as the project loads it
		const String text = world_node_warnings(world);
		CHECK_MESSAGE((text.contains(refusal) && text.contains(dir.input) && text.contains("16 MiB") && text.contains("It is not drawn")), text);
	}
	SUBCASE("kept in the old format by an earlier version") {
		const String output = dir.dir.path_join("out.gsplatworld");
		IMPORT_NEED((write_plain(splats, dir.input, false, regions_only()) && write_old_import(dir.input, output) == OK));
		Dictionary md;
		md["paged_v4_refusal"] = "a_reason";
		Ref<ConfigFile> config;
		config.instantiate();
		config->set_value("remap", "importer", "gaussian_splat_world");
		config->set_value("remap", "path", output);
		config->set_value("remap", "metadata", md);
		IMPORT_NEED(config->save(dir.input + ".import") == OK);
		const Ref<GaussianSplatWorld> world = load_world(output);
		IMPORT_NEED(world.is_valid());
		world->set_path_cache(dir.input);
		const String text = world_node_warnings(world);
		CHECK_MESSAGE((text.contains("a_reason") && text.contains("Reimport") && text.contains("It is not drawn")), text);
	}
	SUBCASE("a file that nobody imported") {
		IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
		const Ref<GaussianSplatWorld> world = load_world(dir.input);
		IMPORT_NEED(world.is_valid());
		world->set_path_cache(dir.input);
		const String text = world_node_warnings(world);
		CHECK_MESSAGE(!text.contains("Reimport"), text);
		// The advice, followed: a script turns this world into a package that the route takes.
		CHECK_MESSAGE((text.contains("bake_hlod()") && text.contains("save_hlod_paged()") && text.contains("loads all splats")), text);
		const String package = dir.dir.path_join("package.gsplatworld");
		{
			ImportErrors expected; // save_hlod_paged() alone is not enough.
			CHECK(world->save_hlod_paged(package) != OK);
		}
		IMPORT_NEED(world->bake_hlod() == OK);
		IMPORT_NEED(world->save_hlod_paged(package) == OK);
		CHECK(route_takes(load_world(package)));
	}
	SUBCASE("streamed without a tree") {
		bool gsq = false;
		SUBCASE("uncompressed") {}
		SUBCASE("GSQ") { gsq = true; }
		IMPORT_NEED(write_plain(splats, dir.input, gsq, regions_only()));
		const Ref<GaussianSplatWorld> world = load_world(dir.input);
		IMPORT_NEED(world.is_valid());
		const String text = world_node_warnings(world);
		CHECK_MESSAGE((text.contains("has no HLOD tree") && text.contains("It is not drawn") && text.contains("Put the .gsplatworld into the project")), text);
		CHECK_MESSAGE(text.contains("GaussianSplatHlodAutoTree.build()"), text);
	}
	SUBCASE("animation state machine") {
		const Ref<GaussianSplatWorld> world = resident();
		Ref<GaussianSplatting::GaussianAnimationStateMachine> animation;
		animation.instantiate();
		world->get_gaussian_data()->set_animation_state_machine(animation);
		const String text = world_node_warnings(world);
		CHECK_MESSAGE((text.contains("animation state machine") && text.contains(disappears)), text);
	}
	SUBCASE("in memory without a tree") {
		const Ref<GaussianSplatWorld> world = resident();
		CHECK(world_node_warnings(world).is_empty()); // small enough for the automatic tree
		gs_hlod_resident_auto_tree::Budget budget;
		budget.max_splats = 2999;
		gs_hlod_resident_auto_tree::set_budget_override_for_test(&budget);
		const String text = world_node_warnings(world);
		gs_hlod_resident_auto_tree::set_budget_override_for_test(nullptr);
		CHECK_MESSAGE((text.contains("more than 2999 splats") && text.contains(disappears) && text.contains("import it")), text);
		world->get_gaussian_data()->set_meta("gs_ply_semantics", Dictionary());
		const String semantic = world_node_warnings(world);
		CHECK_MESSAGE((semantic.contains("PLY semantics") && semantic.contains("bake_hlod()")), semantic);
	}
}

// Plan 2.3. That the editor runs this on an export is not visible here; tests/runtime/run_export_smoke.py checks it.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] the export preflight names every world an exported game cannot draw") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const Splats splats = make_splats(3000, true);
	const String output = dir.dir.path_join("out.gsplatworld");
	const auto check = [](const String &p_path, bool p_encrypt = false, const String &p_include = String(), const String &p_exclude = String()) {
		return GaussianWorldExportPlugin::check_world(p_path, p_encrypt, p_include, p_exclude);
	};
	IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
	SUBCASE("old streamable import") {
		IMPORT_NEED(write_old_import(dir.input, output) == OK);
		const String finding = check(output);
		CHECK_MESSAGE((finding.contains(output) && finding.contains("old streamable format") && finding.contains("Put the .gsplatworld into the project") && finding.contains("export again")), finding);
		Ref<ConfigFile> config;
		config.instantiate();
		config->set_value("remap", "importer", "gaussian_splat_world");
		config->set_value("remap", "path", output);
		IMPORT_NEED(config->save(dir.input + ".import") == OK);
		const String imported = check(dir.input);
		CHECK_MESSAGE((imported.contains(dir.input) && imported.contains("Reimport") && imported.contains("export again")), imported);
	}
	SUBCASE("the import failed") {
		Dictionary noted = regions_only(), md;
		noted = too_much_metadata();
		IMPORT_NEED((write_plain(splats, dir.input, true, noted) && import_paged(dir.input, output, &md) == OK));
		Ref<ConfigFile> config;
		config.instantiate();
		config->set_value("remap", "importer", "gaussian_splat_world");
		config->set_value("remap", "path", output);
		config->set_value("remap", "metadata", md);
		IMPORT_NEED(config->save(dir.input + ".import") == OK);
		const String finding = check(dir.input);
		CHECK_MESSAGE((finding.contains(dir.input) && finding.contains("v4_metadata_not_representable") && finding.contains("export again")), finding);
	}
	SUBCASE("streamed without a tree") {
		const String finding = check(dir.input);
		CHECK_MESSAGE((finding.contains("no HLOD tree") && finding.contains("export again")), finding);
	}
	SUBCASE("unreadable") {
		IMPORT_NEED(TestHlodD2AutoTree::write_bytes(output, { 1, 2, 3 }));
		ERR_PRINT_OFF;
		const String finding = check(output);
		ERR_PRINT_ON;
		CHECK_MESSAGE(finding.contains("does not load"), finding);
	}
	SUBCASE("the imported file decides, not the source") {
		IMPORT_NEED(import_paged(dir.input, output) == OK);
		Ref<ConfigFile> config;
		config.instantiate();
		config->set_value("remap", "importer", "gaussian_splat_world");
		config->set_value("remap", "path", output);
		IMPORT_NEED(config->save(dir.input + ".import") == OK);
		CHECK_MESSAGE(check(dir.input).is_empty(), check(dir.input)); // the source alone is refused above
		config->erase_section_key("remap", "path"); // what a failed import leaves
		config->set_value("remap", "valid", false);
		IMPORT_NEED(config->save(dir.input + ".import") == OK);
		CHECK_MESSAGE(check(dir.input).contains("no valid import"), check(dir.input));
	}
	SUBCASE("paged package and PCK encryption") {
		IMPORT_NEED(import_paged(dir.input, output) == OK);
		CHECK_MESSAGE(check(output).is_empty(), check(output));
		CHECK(check(output, false, "*").is_empty()); // filters without encryption mean nothing
		const String finding = check(output, true, "*.txt, *");
		CHECK_MESSAGE((finding.contains("would be stored encrypted in the PCK") && finding.contains("encryption exclude filters")), finding);
		CHECK(check(output, true, "*", "*.png, *.gsplatworld").is_empty());
		CHECK(check(output, true, "*.txt").is_empty());
		CHECK(check(output, true, "").is_empty());
	}
}

// The editor imports a batch as one group task of the worker pool. Both tasks enter the importer before either goes on:
// each waits for the other, and a wait that runs out fails the case.
struct ParallelImport {
	String source[2], output[2];
	Error error[2] = { FAILED, FAILED };
	std::atomic<int> entered{ 0 };
	bool overlapped[2] = {};
	void run(uint32_t p_index, void *) {
		entered.fetch_add(1);
		const uint64_t until = OS::get_singleton()->get_ticks_usec() + 60000000;
		while (entered.load() < 2 && OS::get_singleton()->get_ticks_usec() < until) {
			OS::get_singleton()->delay_usec(100);
		}
		overlapped[p_index] = entered.load() == 2;
		error[p_index] = import_paged(source[p_index], output[p_index]);
	}
};

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] two paged V4 imports in parallel do not disturb each other") {
	const OutOfCoreOnly out_of_core;
	Dir dir;
	IMPORT_NEED(dir.make());
	ParallelImport job;
	String expected[2];
	for (int i = 0; i < 2; ++i) {
		job.source[i] = dir.dir.path_join(vformat("source_%d.gsplatworld", i));
		job.output[i] = dir.dir.path_join(vformat("out_%d.gsplatworld", i));
		IMPORT_NEED(write_plain(make_splats(30000 + 5000 * i, true), job.source[i], i == 1, regions_only()));
		IMPORT_NEED(import_paged(job.source[i], job.output[i]) == OK);
		expected[i] = FileAccess::get_sha256(job.output[i]);
		DirAccess::remove_absolute(job.output[i]);
	}
	CHECK(ResourceImporterGSplatWorld::paged_staging_dir_for_test(job.output[0]) != ResourceImporterGSplatWorld::paged_staging_dir_for_test(job.output[1]));
	// High priority. The pool runs low priority tasks on at most 0.3 of its threads, which is one on a machine with four cores:
	// the second import then starts only after the first has ended, however long the first one waits for it.
	const WorkerThreadPool::GroupID group = WorkerThreadPool::get_singleton()->add_template_group_task(&job, &ParallelImport::run, (void *)nullptr, 2, 2, true);
	WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group);
	CHECK_MESSAGE((job.overlapped[0] && job.overlapped[1]), "the imports did not run in parallel");
	for (int i = 0; i < 2; ++i) {
		CHECK(job.error[i] == OK);
		CHECK(FileAccess::get_sha256(job.output[i]) == expected[i]);
	}
	CHECK(names(dir.dir) == PackedStringArray({ "out_0.gsplatworld", "out_1.gsplatworld", "scratch", "source_0.gsplatworld", "source_1.gsplatworld" }));
}

// Each of these imports holds a multiple of its source in memory, and the editor runs several imports at once.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] large imports that hold their source in memory run one at a time") {
	if (OS::get_singleton()->get_static_memory_usage() == 0) {
		FAIL("this build does not track heap use, so the case can prove nothing");
		return;
	}
	Dir dir;
	IMPORT_NEED(dir.make());
	ParallelImport job;
	{
		IMPORT_NEED(write_plain(make_splats(200000, true), dir.input, false, regions_only()));
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = FAILED;
		Ref<GaussianSplatWorld> world = loader.load_resident(dir.input, &error);
		IMPORT_NEED(world.is_valid());
		for (int i = 0; i < 2; ++i) {
			job.source[i] = dir.dir.path_join(vformat("source_%d.gsplatworld", i));
			job.output[i] = dir.dir.path_join(vformat("out_%d.gsplatworld", i));
			Saver saver;
			IMPORT_NEED(saver.save_with_payload_mode(world, job.source[i], Saver::SAVE_PAYLOAD_RESIDENT_COMPRESSED) == OK);
		}
	}
	int64_t one = 0, two = 0;
	{
		HeapPeak heap;
		CHECK(import_paged(job.source[0], job.output[0]) == OK);
		one = int64_t(heap.finish());
	}
	ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(1);
	{
		HeapPeak heap;
		const WorkerThreadPool::GroupID group = WorkerThreadPool::get_singleton()->add_template_group_task(&job, &ParallelImport::run, (void *)nullptr, 2, 2, true);
		WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group);
		two = int64_t(heap.finish());
	}
	ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(-1);
	CHECK_MESSAGE((job.overlapped[0] && job.overlapped[1]), "the imports did not run in parallel");
	CHECK(job.error[0] == OK);
	CHECK(job.error[1] == OK);
	MESSAGE("heap peak: one import ", one, ", two at once ", two);
	CHECK(one > 0);
	CHECK(two < one + one / 2);
}

#undef IMPORT_NEED

} // namespace TestWorldImportOutOfCore

#endif // TOOLS_ENABLED
