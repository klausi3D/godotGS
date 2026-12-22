#pragma once

// 2.2b: the world importer's paged V4 output, built out of core from plain v3 worlds, uncompressed and GSQ. Host only,
// synthetic worlds. The option itself and the in-memory path are covered in test_hlod_paged_package.cpp, the builder in
// test_hlod_d2_auto_tree.h and test_hlod_raw_v3_auto_tree.h, whose fixtures are used here.
// [WorldIO] alone selects the CPU lane; [Importer] would run these cases, a minute and a half, in a second lane too.
#ifdef TOOLS_ENABLED

#include "test_hlod_raw_v3_auto_tree.h"
#include "test_macros.h"

#include "../core/gs_vector_alloc.h"
#include "../io/gs_world_writer.h"
#include "../io/resource_importer_gsplatworld.h"
#include "core/object/worker_thread_pool.h"

#include <atomic>
#include <cstring>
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

inline Dictionary regions_only() {
	Dictionary metadata;
	metadata["regions"] = TestHlodRawV3AutoTree::region_metadata()["regions"];
	return metadata;
}

// Writes the splats in file order in chunks of 4096, uncompressed or as GSQ v2 pages, without a resident world.
inline bool write_plain(const Splats &p_splats, const String &p_path, bool p_gsq, const Dictionary &p_metadata, bool p_2d = false) {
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
	Error error = writer.begin_plain(p_path, spec, p_gsq ? gs_world_writer::gsq_v2_codec_params() : gs_world_writer::CodecParams(),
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

inline Error import_paged(const String &p_source, const String &p_output, Dictionary *r_metadata = nullptr) {
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	HashMap<StringName, Variant> options;
	options[StringName(ResourceImporterGSplatWorld::OPTION_OUTPUT_FORMAT)] = int(ResourceImporterGSplatWorld::OUTPUT_FORMAT_PAGED_V4);
	Variant metadata;
	const Error error = importer->import(ResourceUID::INVALID_ID, p_source, p_output.get_basename(), options, nullptr, nullptr, &metadata);
	if (r_metadata && metadata.get_type() == Variant::DICTIONARY) {
		*r_metadata = metadata;
	}
	return error;
}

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

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] paged V4 import out of core keeps every field of uncompressed and GSQ sources") {
	bool gsq = false, mode_2d = false;
	uint32_t high = 12;
	SUBCASE("uncompressed") {}
	SUBCASE("uncompressed, 2D") { mode_2d = true; }
	SUBCASE("uncompressed, no spherical harmonics") { high = 0; }
	SUBCASE("GSQ") { gsq = true; }
	Dir dir;
	IMPORT_NEED(dir.make());
	const Splats splats = make_splats(70000, false, high);
	IMPORT_NEED(write_plain(splats, dir.input, gsq, regions_only(), mode_2d));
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

// One path for all sizes: the in-memory builder writes the same bytes, so nothing about a small world changed.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] paged V4 import out of core writes the package the in-memory bake writes") {
	uint32_t count = 1;
	SUBCASE("one splat") {}
	SUBCASE("one leaf") { count = 5000; }
	SUBCASE("several levels") { count = 90000; }
	Dir dir;
	IMPORT_NEED(dir.make());
	Splats splats = make_splats(count, false);
	IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
	const String output = dir.dir.path_join("out.gsplatworld"), reference = dir.dir.path_join("reference.gsplatworld");
	Dictionary md;
	CHECK(import_paged(dir.input, output, &md) == OK);
	CHECK(String(md.get("paged_v4_builder", "")) == "out_of_core");
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error error = FAILED;
	Ref<GaussianSplatWorld> world = loader.load_resident(dir.input, &error);
	IMPORT_NEED(error == OK && world.is_valid());
	IMPORT_NEED(world->bake_hlod() == OK);
	IMPORT_NEED(world->save_hlod_paged(reference) == OK);
	CHECK(FileAccess::get_sha256(output) == FileAccess::get_sha256(reference));
}

// A world the in-memory builder refuses imports. The control is the same splats with one metadata key that only the
// in-memory builder can keep. The import holds no copy of the world: its heap peak is the builder's own.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD] paged V4 import takes a world over the in-memory limit with bounded memory") {
	if (OS::get_singleton()->get_static_memory_usage() == 0) {
		FAIL("this build does not track heap use, so the case can prove nothing");
		return;
	}
	constexpr uint32_t COUNT = 1000000;
	Dir dir;
	IMPORT_NEED(dir.make());
	const String control = dir.dir.path_join("control.gsplatworld");
	const String output = dir.dir.path_join("out.gsplatworld");
	{
		const Splats splats = make_splats(COUNT, true, 0);
		Dictionary extra = regions_only();
		extra["note"] = "x";
		IMPORT_NEED(write_plain(splats, control, false, extra));
		IMPORT_NEED(write_plain(splats, dir.input, false, regions_only()));
	}
	int64_t in_memory_peak = 0, out_of_core_peak = 0;
	{
		ImportErrors errors;
		HeapPeak heap;
		const Error refused = import_paged(control, output);
		in_memory_peak = int64_t(heap.finish());
		CHECK(refused == ERR_OUT_OF_MEMORY);
		CHECK_MESSAGE((errors.all.contains("hlod_cpu_admission_limit") && errors.all.contains("(note)")), errors.all);
	}
	DirAccess::remove_absolute(control);
	CHECK_FALSE(FileAccess::exists(output));
	Dictionary md;
	{
		HeapPeak heap;
		CHECK(import_paged(dir.input, output, &md) == OK);
		out_of_core_peak = int64_t(heap.finish());
	}
	CHECK(String(md.get("paged_v4_builder", "")) == "out_of_core");
	CHECK(int64_t(md.get("splat_count", 0)) == COUNT);
	MESSAGE("heap peak: in memory ", in_memory_peak, " (refused), out of core ", out_of_core_peak, ", payload ", int64_t(COUNT) * int64_t(sizeof(Gaussian)));
	DirAccess::remove_absolute(output);
	// The builder alone, with what the importer gives it. A loaded world would add the payload, 144 MB.
	Dictionary options = dir.options(CLAMP(OS::get_singleton()->get_processor_count() - 1, 1, 4));
	options["max_tile_splats"] = 65536;
	options["limits"] = md.get("paged_v4_limits", Dictionary());
	HeapPeak heap;
	const Dictionary report = GaussianSplatHlodAutoTree::build(dir.input, output, options);
	const int64_t builder_peak = int64_t(heap.finish());
	CHECK(int(report.get("error", FAILED)) == OK);
	MESSAGE("heap peak of the builder alone ", builder_peak);
	CHECK(out_of_core_peak > 0);
	CHECK(out_of_core_peak < builder_peak + int64_t(COUNT) * int64_t(sizeof(Gaussian)) / 2);
	CHECK(out_of_core_peak < in_memory_peak);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] a failed out-of-core import keeps the old import, leaves nothing behind and names the cause") {
	Dir dir;
	IMPORT_NEED(dir.make());
	const String output = dir.dir.path_join("out.gsplatworld");
	const Splats splats = make_splats(40000, true);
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
		ImportErrors errors;
		gs_vector_alloc_force_failure_at(site.site);
		const Error error = import_paged(dir.input, output);
		const bool fired = !gs_vector_alloc_forced_failure_is_armed();
		gs_vector_alloc_clear_forced_failure();
		CHECK_MESSAGE(fired, "the forced failure never fired");
		CHECK(error == ERR_OUT_OF_MEMORY);
		CHECK_MESSAGE((errors.all.contains(site.reason) && errors.all.contains("previous import is unchanged") && errors.all.contains("larger limits")), errors.all);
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
		CHECK(import_paged(cut, output) == ERR_FILE_CORRUPT);
		CHECK(FileAccess::get_sha256(output) == good);
		CHECK(names(dir.dir) == clean);
	}
	{
		// The finished package cannot replace the destination.
		const String blocked = dir.dir.path_join("blocked.gsplatworld");
		IMPORT_NEED(DirAccess::make_dir_absolute(blocked) == OK);
		IMPORT_NEED(TestHlodD2AutoTree::write_bytes(blocked.path_join("keep"), { 1 }));
		ImportErrors errors;
		CHECK(import_paged(dir.input, blocked) != OK);
		CHECK_MESSAGE(errors.all.contains("paged_v4_replace_failed"), errors.all);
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
	const auto refused = [&](Error p_error, const char *p_reason) {
		ImportErrors errors;
		CHECK(import_paged(dir.input, output) == p_error);
		CHECK_MESSAGE((errors.all.contains(p_reason) && errors.all.contains("previous import is unchanged")), errors.all);
		CHECK_FALSE(FileAccess::exists(output));
	};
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
	SUBCASE("uncompressed with metadata the builder does not forward: kept") {
		IMPORT_NEED(write_plain(splats, dir.input, false, noted));
		in_memory("source_metadata: note");
		std::vector<Record> unused;
		GaussianSplatHlodPagedSource::Info info;
		Dictionary metadata;
		IMPORT_NEED(package_records(output, unused, info, metadata));
		CHECK(String(metadata.get("note", "")) == "kept");
	}
	SUBCASE("GSQ with metadata the builder does not forward: refused") {
		IMPORT_NEED(write_plain(splats, dir.input, true, noted));
		refused(ERR_UNAVAILABLE, "paged_v4_metadata_not_carried: note");
	}
	SUBCASE("islands: refused") {
		PackedInt32Array ids;
		ids.resize_initialized(3000);
		ids.set(7, 1);
		Dictionary side, metadata;
		side["fields"] = 4;
		side["island_ids"] = ids;
		metadata["gs_ply_semantics"] = side;
		bool gsq = false;
		SUBCASE("uncompressed") {}
		SUBCASE("GSQ") { gsq = true; }
		IMPORT_NEED(write_plain(splats, dir.input, gsq, metadata));
		refused(ERR_UNAVAILABLE, "paged_v4_islands_unsupported");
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

// The editor imports a batch as one group task of the worker pool. Both tasks enter the importer before either goes on.
struct ParallelImport {
	String source[2], output[2];
	Error error[2] = { FAILED, FAILED };
	std::atomic<int> entered{ 0 };
	bool overlapped[2] = {};
	void run(uint32_t p_index, void *) {
		entered.fetch_add(1);
		const uint64_t until = OS::get_singleton()->get_ticks_usec() + 20000000;
		while (entered.load() < 2 && OS::get_singleton()->get_ticks_usec() < until) {
			OS::get_singleton()->delay_usec(100);
		}
		overlapped[p_index] = entered.load() == 2;
		error[p_index] = import_paged(source[p_index], output[p_index]);
	}
};

TEST_CASE("[GaussianSplatting][WorldIO][HLOD] two paged V4 imports in parallel do not disturb each other") {
	Dir dir;
	IMPORT_NEED(dir.make());
	ParallelImport job;
	String expected[2];
	for (int i = 0; i < 2; ++i) {
		job.source[i] = dir.dir.path_join(vformat("source_%d.gsplatworld", i));
		job.output[i] = dir.dir.path_join(vformat("out_%d.gsplatworld", i));
		IMPORT_NEED(write_plain(make_splats(60000 + 5000 * i, true), job.source[i], i == 1, regions_only()));
		IMPORT_NEED(import_paged(job.source[i], job.output[i]) == OK);
		expected[i] = FileAccess::get_sha256(job.output[i]);
		DirAccess::remove_absolute(job.output[i]);
	}
	CHECK(ResourceImporterGSplatWorld::paged_staging_dir_for_test(job.output[0]) != ResourceImporterGSplatWorld::paged_staging_dir_for_test(job.output[1]));
	const WorkerThreadPool::GroupID group = WorkerThreadPool::get_singleton()->add_template_group_task(&job, &ParallelImport::run, (void *)nullptr, 2, 2);
	WorkerThreadPool::get_singleton()->wait_for_group_task_completion(group);
	CHECK_MESSAGE((job.overlapped[0] && job.overlapped[1]), "the imports did not run in parallel");
	for (int i = 0; i < 2; ++i) {
		CHECK(job.error[i] == OK);
		CHECK(FileAccess::get_sha256(job.output[i]) == expected[i]);
	}
	CHECK(names(dir.dir) == PackedStringArray({ "out_0.gsplatworld", "out_1.gsplatworld", "scratch", "source_0.gsplatworld", "source_1.gsplatworld" }));
}

#undef IMPORT_NEED

} // namespace TestWorldImportOutOfCore

#endif // TOOLS_ENABLED
