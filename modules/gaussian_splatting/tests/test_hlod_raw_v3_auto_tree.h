#pragma once

// 2.2a: the D2 builder's out-of-core source for uncompressed plain v3 worlds
// (RawV3AutoTreeSource). Host only, synthetic worlds, no external fixtures.
// [WorldIO] selects the existing CPU lane. Fixture directories, build options and
// the bound-API call are shared with test_hlod_d2_auto_tree.h.
#include "hlod_leaf_snap_oracle.h"
#include "test_hlod_d2_auto_tree.h"
#include "test_hlod_d2_tiled_bake.h"
#include "test_macros.h"

#include "../core/gaussian_splat_hlod_auto_tree.h"
#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_splat_world_format.h"
#include "../io/gaussian_splat_world_io.h"
#include "../io/gs_auto_tree_source.h"
#include "core/os/os.h"

#include <atomic>
#include <cstddef>
#include <cstring>
#include <thread>
#include <vector>

namespace TestHlodRawV3AutoTree {

using Saver = ResourceFormatSaverGaussianSplatWorld;
using TestHlodD2AutoTree::bound_build;
using TestHlodD2AutoTree::directory_empty;
using TestHlodD2AutoTree::directory_names;
using TestHlodD2AutoTree::json_file;
using TestHlodD2AutoTree::write_bytes;

#define RAW_V3_NEED(condition) \
	do { \
		if (!(condition)) { \
			FAIL("raw v3 precondition failed: ", #condition); \
			return; \
		} \
	} while (0)

struct WarningProbe {
	ErrorHandlerList handler;
	int slow_source = 0;
	static void record(void *p_user, const char *, const char *, int, const char *p_error, const char *p_message, bool, ErrorHandlerType p_type) {
		const String seen = String::utf8(p_error) + String::utf8(p_message);
		if (p_type == ERR_HANDLER_WARNING && seen.contains("not in spatial order")) {
			++static_cast<WarningProbe *>(p_user)->slow_source;
		}
	}
	WarningProbe() {
		handler.errfunc = record;
		handler.userdata = this;
		add_error_handler(&handler);
	}
	~WarningProbe() { remove_error_handler(&handler); }
};

inline String text(const Dictionary &p_report) {
	return vformat("error %d, reason '%s'", int(p_report.get("error", -1)), String(p_report.get("reason", "missing")));
}

// Temporary directory with the options of the D2 fixture, filled by each case.
struct Dir : TestHlodD2AutoTree::Fixture {
	bool make() {
		static uint32_t sequence = 0;
		dir = OS::get_singleton()->get_temp_path().path_join("gs_raw_v3_" + itos(OS::get_singleton()->get_ticks_usec()) + "_" + itos(sequence++));
		scratch = dir.path_join("scratch");
		input = dir.path_join("input.gsplatworld");
		return DirAccess::make_dir_recursive_absolute(scratch) == OK;
	}
};

struct Splats {
	LocalVector<Gaussian> gaussians;
	LocalVector<Vector3> sh;
	uint32_t high = 12; // degree 3
	gs_hlod::BakeInput view() const { return { gaussians.ptr(), sh.ptr(), gaussians.size(), high, 3u }; }
};

// A 256 m ground strip of arbitrary float positions (unlike GSQ's 0.25 mm lattice), with
// every field the bake must carry: opacity, SH, region ids and wind weights.
// p_ordered writes the file along the strip; otherwise the order is random, which is what
// a PLY import or a container export leaves behind.
inline Splats make_splats(uint32_t p_count, bool p_ordered, uint32_t p_high = 12) {
	Splats out;
	out.high = p_high;
	out.gaussians.resize(p_count);
	out.sh.resize(p_count * p_high);
	uint32_t random = 0x2a2a11eeu;
	const auto unit = [&random]() { return float(TestHlodD2TiledBake::next_random(random) >> 8u) / float(1u << 24u); };
	const auto signed_vector = [&unit](float p_half) {
		const float x = unit(), y = unit(), z = unit();
		return Vector3(x - 0.5f, y - 0.5f, z - 0.5f) * (2.0f * p_half);
	};
	for (uint32_t i = 0; i < p_count; ++i) {
		Gaussian g;
		const float along = p_ordered ? (float(i) + unit()) / float(p_count) : unit();
		g.position = signed_vector(1.0f) * Vector3(0.0f, 1.5f, 24.0f) + Vector3(along * 256.0f - 128.0f, 1.5f, 0.0f);
		g.scale = signed_vector(0.01f) + Vector3(0.02f, 0.02f, 0.015f);
		const Vector3 axis = signed_vector(0.5f);
		g.rotation = Quaternion(axis.x, axis.y, axis.z, 0.75f).normalized();
		g.opacity = 0.05f + 0.94f * unit();
		g.area = 0.001f;
		g.normal = Vector3(0, 1, 0);
		const Vector3 colour = signed_vector(0.4f) + Vector3(0.5f, 0.5f, 0.5f);
		g.sh_dc = Color(colour.x, colour.y, colour.z, 1.0f);
		for (int c = 0; c < 3; ++c) {
			g.sh_1[c] = signed_vector(0.1f);
		}
		g.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
		// Two regions, divided in space so region-pure interiors can meet the reduction target.
		g.semantic = gaussian_pack_semantic(g.position.x < 0.0f ? 1 : 2, uint8_t(i % 256u));
		out.gaussians[i] = g;
		for (uint32_t c = 0; c < p_high; ++c) {
			out.sh[i * p_high + c] = signed_vector(0.05f);
		}
	}
	return out;
}

inline Dictionary region_metadata() {
	Array regions;
	for (int id = 1; id <= 2; ++id) {
		Dictionary region;
		region["id"] = id;
		region["name"] = id == 1 ? "west" : "east";
		regions.push_back(region);
	}
	Dictionary metadata;
	metadata["regions"] = regions;
	metadata["not_forwarded"] = 7;
	return metadata;
}

// Writes the splats with the in-core saver, i.e. as the exports and the importer do, with
// two interleaved chunks whose index lists the source must skip.
inline bool save_world(const Splats &p_splats, const String &p_path, Saver::PayloadSaveMode p_mode = Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED) {
	Ref<GaussianData> data;
	data.instantiate();
	data->set_gaussian_payload(p_splats.gaussians, p_splats.sh, 3, p_splats.high, false, false);
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(data);
	world->set_bounds(data->get_aabb());
	world->set_metadata(region_metadata());
	Vector<StaticChunk> chunks;
	for (uint32_t c = 0; c < 2; ++c) {
		StaticChunk chunk;
		chunk.bounds = data->get_aabb();
		chunk.center = chunk.bounds.get_center();
		chunk.radius = chunk.bounds.size.length() * 0.5f;
		for (uint32_t i = c; i < p_splats.gaussians.size(); i += 2) {
			chunk.indices.push_back(i);
		}
		chunks.push_back(chunk);
	}
	world->set_static_chunks(chunks);
	Saver saver;
	return saver.save_with_payload_mode(world, p_path, p_mode) == OK;
}

template <typename T>
inline T peek(const PackedByteArray &p_bytes, uint64_t p_offset) {
	T value;
	std::memcpy(&value, p_bytes.ptr() + p_offset, sizeof(value));
	return value;
}

template <typename T>
inline void poke(PackedByteArray &r_bytes, uint64_t p_offset, T p_value) {
	std::memcpy(r_bytes.ptrw() + p_offset, &p_value, sizeof(p_value));
}

// Every payload byte is the resident load's, at the same global index, and the runs tile
// the world. Positions are compared as bytes: nothing is quantised or re-ordered.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] Raw v3 source returns the resident payload byte for byte with tight run bounds") {
	Dir dir;
	RAW_V3_NEED(dir.make());
	const Splats splats = make_splats(3 * RawV3AutoTreeSource::kRunSplats + 17, false);
	Saver::PayloadSaveMode mode = Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED;
	SUBCASE("streamable file") {}
	SUBCASE("file marked resident") { mode = Saver::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED; }
	RAW_V3_NEED(save_world(splats, dir.input, mode));
	RawV3AutoTreeSource source;
	String reason;
	const Error opened = source.open(dir.input, &reason);
	CHECK_MESSAGE(opened == OK, reason);
	RAW_V3_NEED(opened == OK);
	const auto info = source.get_info();
	CHECK(info.splat_count == splats.gaussians.size());
	CHECK(info.chunk_count == 4);
	CHECK(info.sh_high_order_count == splats.high);
	CHECK(info.sh_first_order_count == 3);
	CHECK(source.get_sh_degree() == 3);
	CHECK_FALSE(source.is_2d());
	// Regions are forwarded, unrelated metadata is not (the GSQ source's rule).
	CHECK(Array(source.get_metadata().get("regions", Array())).size() == 2);
	CHECK_FALSE(source.get_metadata().has("not_forwarded"));
	uint64_t cursor = 0;
	for (uint32_t c = 0; c < info.chunk_count; ++c) {
		gs_hlod::TiledBakeChunkInfo desc;
		gs_hlod::TiledBakeChunk chunk;
		RAW_V3_NEED(source.get_chunk_info(c, desc, &reason) == OK);
		RAW_V3_NEED(source.read_chunk(c, chunk, &reason) == OK);
		CHECK(desc.first_splat == cursor);
		RAW_V3_NEED(uint64_t(desc.first_splat) + desc.splat_count <= splats.gaussians.size());
		RAW_V3_NEED(desc.splat_count > 0 && chunk.gaussians.size() == desc.splat_count);
		RAW_V3_NEED(chunk.sh_high_order.size() == desc.splat_count * splats.high);
		CHECK(std::memcmp(chunk.gaussians.ptr(), splats.gaussians.ptr() + cursor, desc.splat_count * sizeof(Gaussian)) == 0);
		CHECK(std::memcmp(chunk.sh_high_order.ptr(), splats.sh.ptr() + cursor * splats.high, uint64_t(desc.splat_count) * splats.high * sizeof(Vector3)) == 0);
		AABB expected(chunk.gaussians[0].position, Vector3());
		uint32_t outside = 0;
		const Vector3 end = desc.centre_bounds.get_end();
		for (const Gaussian &g : chunk.gaussians) {
			expected.expand_to(g.position);
			for (int a = 0; a < 3; ++a) {
				outside += (g.position[a] < desc.centre_bounds.position[a] || g.position[a] > end[a]) ? 1 : 0;
			}
		}
		CHECK(outside == 0);
		CHECK(desc.centre_bounds.is_equal_approx(expected)); // tight, so a tile skips foreign runs
		cursor += desc.splat_count;
	}
	CHECK(cursor == info.splat_count);
	CHECK(source.get_stats().pages_decoded_digest_checked == info.chunk_count);
	CHECK(source.get_stats().failures == 0);
	// The pass in open() plus one read of each run, and nothing else.
	CHECK(source.get_bytes_read() == 2 * source.get_payload_bytes());

	// Concurrent reads own their data.
	gs_hlod::TiledBakeChunk a, b;
	Error ea = FAILED, eb = FAILED;
	std::thread first([&]() { ea = source.read_chunk(1, a); });
	std::thread second([&]() { eb = source.read_chunk(1, b); });
	first.join();
	second.join();
	RAW_V3_NEED(ea == OK && eb == OK && !a.gaussians.is_empty() && a.gaussians.size() == b.gaussians.size());
	CHECK(a.gaussians.ptr() != b.gaussians.ptr());
	CHECK(std::memcmp(a.gaussians.ptr(), b.gaussians.ptr(), a.gaussians.size() * sizeof(Gaussian)) == 0);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] Raw v3 tiled bake equals the in-core bake of the resident splats") {
	Dir dir;
	RAW_V3_NEED(dir.make());
	bool ordered = true;
	SUBCASE("file in spatial order") {}
	SUBCASE("file in random order") { ordered = false; }
	const Splats splats = make_splats(150000, ordered);
	RAW_V3_NEED(save_world(splats, dir.input));
	gs_hlod::BakeResult expected, actual;
	String reason;
	Error code = OK;
	RAW_V3_NEED(gs_hlod::bake_world(splats.view(), gs_hlod::BakeParams(), expected, &reason, &code));
	RawV3AutoTreeSource source;
	RAW_V3_NEED(source.open(dir.input, &reason) == OK);
	gs_hlod::TiledBakeParams params;
	params.max_tile_splats = 32768;
	params.worker_count = 3;
	params.source_decoder_bytes = source.get_decode_scratch_bytes();
	params.limits.max_ram_bytes = uint64_t(2) << 30;
	params.limits.deadline_usec = UINT64_MAX;
	// A small world never reaches the production threshold, so the hook lowers it.
	gs_hlod::TiledBakeTestHooks hooks;
	hooks.slow_source_passes = 4;
	params.test_hooks = &hooks;
	gs_hlod::TiledBakeReport report;
	WarningProbe warnings;
	const Error built = gs_hlod::TiledAutoTree::build(source, params, actual, report, &reason);
	CHECK_MESSAGE(built == OK, "error ", int(built), " ", source.get_stats().last_reason);
	RAW_V3_NEED(built == OK);
	CHECK(report.tiles_baked > 4);
	MESSAGE("tiles ", report.tiles_planned, " tile passes ", double(report.tile_read_splats) / splats.gaussians.size());
	if (ordered) {
		CHECK(report.tile_read_splats < uint64_t(4) * splats.gaussians.size());
		CHECK(warnings.slow_source == 0);
	} else {
		// Every run touches every tile, so every tile reads the whole file.
		CHECK(report.tile_read_splats == uint64_t(report.tiles_planned) * splats.gaussians.size());
		CHECK(warnings.slow_source == 1);
	}
	// The count is the reading the bake really did: one scan at open, the planning passes,
	// then the tiles.
	const uint64_t splat_bytes = sizeof(Gaussian) + splats.high * sizeof(Vector3);
	const uint64_t other = source.get_bytes_read() - report.tile_read_splats * splat_bytes;
	CHECK(other % source.get_payload_bytes() == 0);
	CHECK(other / source.get_payload_bytes() <= 4u);
	CHECK(expected.tree.interior_splat_count > 0);
	// #1741 parent rule in the tiled tree too: no leaf beside a subtree holds more than a quarter leaf.
	uint32_t dense_beside = 0u;
	for (const GaussianSplatHlodNode &n : actual.tree.nodes) {
		bool subtree = false;
		for (uint32_t c = n.first_child; c < n.first_child + n.child_count; ++c) {
			subtree = subtree || !actual.tree.nodes[c].is_leaf();
		}
		for (uint32_t c = n.first_child; subtree && c < n.first_child + n.child_count; ++c) {
			dense_beside += actual.tree.nodes[c].is_leaf() && actual.tree.nodes[c].payload_count > gs_hlod::kMaxNodeSplats / 4u ? 1u : 0u;
		}
	}
	CHECK(dense_beside == 0u);
	// Node records, positions, opacity, SH, semantic words and source indices.
	TestHlodD2TiledBake::same_content(expected, actual);
	// And against the input itself, independently of both bakes.
	LocalVector<double> centres;
	RAW_V3_NEED(gs_test_leaf_snap::leaf_centers(actual.tree, centres));
	RAW_V3_NEED(actual.leaf_source_index.size() == splats.gaussians.size() && actual.leaf_gaussians.size() == splats.gaussians.size());
	uint32_t wrong = 0;
	for (uint32_t i = 0; i < actual.leaf_gaussians.size(); ++i) {
		const uint32_t src = actual.leaf_source_index[i];
		RAW_V3_NEED(src < splats.gaussians.size());
		wrong += gs_test_leaf_snap::leaf_matches_input(actual.leaf_gaussians[i], splats.gaussians[src], centres.ptr() + uint64_t(i) * 3u) ? 0 : 1;
		wrong += std::memcmp(actual.leaf_sh_high_order.ptr() + uint64_t(i) * splats.high, splats.sh.ptr() + uint64_t(src) * splats.high, splats.high * sizeof(Vector3)) == 0 ? 0 : 1;
	}
	CHECK(wrong == 0);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] Slow source warning starts at its threshold and names the cost") {
	gs_hlod::TiledBakeReport report;
	report.tiles_planned = 306;
	report.tile_read_splats = uint64_t(gs_hlod::kSlowSourcePasses) * 8000000u;
	CHECK_FALSE(gs_hlod::slow_source_warning(report, 8000000u, 288u, 4u, 65536u).is_empty());
	report.tile_read_splats -= 1u;
	CHECK(gs_hlod::slow_source_warning(report, 8000000u, 288u, 4u, 65536u).is_empty());
	CHECK(gs_hlod::slow_source_warning(report, 0u, 288u, 4u, 65536u).is_empty());
	// The measured case: 306 passes over 2.304 GB by four workers took 20 minutes more.
	report.tile_read_splats = uint64_t(306) * 8000000u;
	const String warning = gs_hlod::slow_source_warning(report, 8000000u, 288u, 4u, 65536u);
	CHECK_MESSAGE(warning.contains("306 times (705.0 GB)"), warning);
	CHECK_MESSAGE(warning.contains("about 20.1 minutes"), warning);
	CHECK_MESSAGE(warning.contains("max_tile_splats (now 65536)"), warning);
}

// The same splats as a paged GSQ file and as an uncompressed file: the GSQ decode is the
// resident payload of both, so the published V4 files must not differ in one byte.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] Raw v3 and GSQ worlds of the same splats publish the same V4 bytes for both codecs") {
	TestHlodD2AutoTree::Fixture gsq;
	RAW_V3_NEED(gsq.create(65536));
	TestHlodD2AutoTree::Resident resident;
	RAW_V3_NEED(resident.load(gsq));
	RAW_V3_NEED(resident.high == 12);
	const String raw = gsq.dir.path_join("raw.gsplatworld");
	{
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = FAILED;
		Ref<GaussianSplatWorld> world = loader.load_resident(gsq.input, &error);
		RAW_V3_NEED(world.is_valid());
		Saver saver;
		RAW_V3_NEED(saver.save_with_payload_mode(world, raw, Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED) == OK);
	}
	for (const char *codec : { "none", "gsq" }) {
		for (int workers : { 1, 4 }) {
			if (workers == 1 && String(codec) == "gsq") {
				continue; // the source is read before the codec comes in, so each worker count needs one codec only
			}
			Dictionary options = gsq.options(workers);
			options["codec"] = codec;
			options["max_tile_splats"] = 16385;
			const String suffix = String(codec) + "_" + itos(workers) + ".gsplatworld";
			const String from_gsq = gsq.dir.path_join("gsq_" + suffix);
			const String from_raw = gsq.dir.path_join("raw_" + suffix);
			const Dictionary a = bound_build(gsq.input, from_gsq, options);
			const Dictionary b = bound_build(raw, from_raw, options);
			CHECK_MESSAGE(int(a.get("error", FAILED)) == OK, text(a));
			CHECK_MESSAGE(int(b.get("error", FAILED)) == OK, text(b));
			RAW_V3_NEED(int(a.get("error", FAILED)) == OK && int(b.get("error", FAILED)) == OK);
			CHECK(int64_t(b.get("tiles_baked", 0)) > 1);
			CHECK_MESSAGE(FileAccess::get_sha256(from_gsq) == FileAccess::get_sha256(from_raw), suffix);
			// Only the raw source reports its read amplification; GSQ reports are unchanged.
			CHECK(String(b.get("source_format", "")) == "plain_v3_uncompressed");
			CHECK(int64_t(b.get("source_bytes_read", 0)) >= 2 * int64_t(b.get("source_payload_bytes", 0)));
			CHECK_FALSE(a.has("source_format"));
			const Dictionary manifest = json_file(gs_world_generator::manifest_path_for(from_raw));
			CHECK(String(manifest.get("tree_sha", "")) == String(b.get("tree_sha", "-")));
			CHECK(String(manifest.get("input_file_sha256", "")) == FileAccess::get_sha256(raw));
		}
	}
	// The frozen retained writer route agrees as well.
	Dictionary options = gsq.options(1);
	options["max_tile_splats"] = 16385;
	const String retained = gsq.dir.path_join("retained.gsplatworld");
	const Dictionary r = GaussianSplatHlodAutoTree::build_retained_for_test(raw, retained, options);
	CHECK_MESSAGE(int(r.get("error", FAILED)) == OK, text(r));
	CHECK(FileAccess::get_sha256(retained) == FileAccess::get_sha256(gsq.dir.path_join("raw_none_1.gsplatworld")));
	CHECK(directory_empty(gsq.scratch));
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] Auto-tree refuses every input it cannot read with its own key and keeps the old output") {
	Dir dir;
	RAW_V3_NEED(dir.make());
	const Splats splats = make_splats(6000, true);
	RAW_V3_NEED(save_world(splats, dir.input));
	const PackedByteArray good = FileAccess::get_file_as_bytes(dir.input);
	RAW_V3_NEED(good.size() > 112);
	// Plain v3 header offsets (io/gaussian_splat_world_io.cpp, _write_world_save_header).
	constexpr uint64_t kVersionAt = 4, kFlagsAt = 8, kCountAt = 12, kDegreeAt = 16, kLayoutAt = 104;
	RAW_V3_NEED(peek<uint32_t>(good, kCountAt) == splats.gaussians.size());
	const uint64_t gaussians = peek<uint64_t>(good, 56), sh = peek<uint64_t>(good, 64), table = peek<uint64_t>(good, 72),
				   indices = peek<uint64_t>(good, 80), metadata = peek<uint64_t>(good, 88), metadata_bytes = peek<uint64_t>(good, 96);
	// The saver writes the sections in this order, so each cut below hits one section.
	RAW_V3_NEED(gaussians < sh && sh < table && table < indices && indices < metadata && metadata + metadata_bytes == uint64_t(good.size()));

	struct Case {
		String name;
		Error error;
		String reason;
		PackedByteArray bytes;
	};
	std::vector<Case> cases;
	const auto cut = [&](const char *p_name, uint64_t p_size, const char *p_reason) {
		PackedByteArray bytes = good;
		bytes.resize(int64_t(p_size));
		cases.push_back({ p_name, ERR_FILE_CORRUPT, p_reason, bytes });
	};
	const auto edit = [&](const char *p_name, Error p_error, const char *p_reason, auto p_edit) {
		PackedByteArray bytes = good;
		p_edit(bytes);
		cases.push_back({ p_name, p_error, p_reason, bytes });
	};
	cut("cut in the first words", 8, "input_truncated_header");
	cut("cut in the header", 60, "v3_truncated: header");
	cut("cut in the splats", sh - 1, "v3_truncated: gaussians");
	cut("cut in the SH", table - 1, "v3_truncated: sh");
	cut("cut in the metadata", uint64_t(good.size()) - 1, "v3_truncated: metadata");
	// Without metadata the chunk sections are the last ones, so a cut reaches them.
	const auto drop_metadata = [&](PackedByteArray &b, uint64_t p_size) {
		poke<uint32_t>(b, kFlagsAt, peek<uint32_t>(good, kFlagsAt) & ~gs_world_format::kFlagHasMetadata);
		b.resize(int64_t(p_size));
	};
	edit("cut in the index lists", ERR_FILE_CORRUPT, "v3_truncated: chunk_indices", [&](PackedByteArray &b) { drop_metadata(b, metadata - 1); });
	edit("cut in the chunk table", ERR_FILE_CORRUPT, "v3_truncated: chunk_table", [&](PackedByteArray &b) { drop_metadata(b, indices - 1); });
	edit("not a world", ERR_FILE_UNRECOGNIZED, "input_not_gsplatworld", [&](PackedByteArray &b) { poke<uint32_t>(b, 0, 0x12345678u); });
	edit("v1", ERR_UNAVAILABLE, "input_v1_unsupported", [&](PackedByteArray &b) { poke<uint32_t>(b, kVersionAt, 1u); });
	edit("v2 prototype", ERR_UNAVAILABLE, "input_v2_prototype_unsupported", [&](PackedByteArray &b) { poke<uint32_t>(b, kVersionAt, 2u); });
	edit("unknown version", ERR_UNAVAILABLE, "input_version_unsupported", [&](PackedByteArray &b) { poke<uint32_t>(b, kVersionAt, 9u); });
	edit("unknown flag", ERR_UNAVAILABLE, "input_flags_unsupported", [&](PackedByteArray &b) { poke<uint32_t>(b, kFlagsAt, peek<uint32_t>(good, kFlagsAt) | (1u << 20u)); });
	edit("other Gaussian layout", ERR_FILE_UNRECOGNIZED, "v3_gaussian_layout_unsupported", [&](PackedByteArray &b) { poke<uint32_t>(b, kLayoutAt, 77u); });
	edit("SH degree", ERR_FILE_CORRUPT, "v3_header_invalid", [&](PackedByteArray &b) { poke<uint32_t>(b, kDegreeAt, 5u); });
	edit("no splats", ERR_INVALID_DATA, "v3_input_empty", [&](PackedByteArray &b) { poke<uint32_t>(b, kCountAt, 0u); });
	edit("index range overflow", ERR_FILE_CORRUPT, "v3_chunk_table_invalid", [&](PackedByteArray &b) { poke<uint64_t>(b, table + 40, UINT64_MAX); });
	edit("metadata is not JSON", ERR_FILE_CORRUPT, "v3_metadata_invalid", [&](PackedByteArray &b) { poke<uint8_t>(b, metadata, uint8_t('x')); });
	edit("NaN position", ERR_FILE_CORRUPT, "v3_position_not_finite", [&](PackedByteArray &b) { poke<uint32_t>(b, gaussians + 5000 * sizeof(Gaussian) + 4, 0x7fc00000u); });
	edit("position span", ERR_FILE_CORRUPT, "v3_position_range", [&](PackedByteArray &b) {
		poke<float>(b, gaussians, -3e38f);
		poke<float>(b, gaussians + sizeof(Gaussian), 3e38f);
	});
	edit("reserved semantic bits", ERR_FILE_CORRUPT, "v3_payload_invalid: semantic_reserved_bits",
			[&](PackedByteArray &b) { poke<uint32_t>(b, gaussians + offsetof(Gaussian, semantic), 0xffffffffu); });
	// Written by the real producers rather than by editing the version word.
	const String other = dir.dir.path_join("other.gsplatworld");
	RAW_V3_NEED(save_world(splats, other, Saver::SAVE_PAYLOAD_RESIDENT_COMPRESSED));
	cases.push_back({ "gzip", ERR_UNAVAILABLE, "input_compressed_unsupported", FileAccess::get_file_as_bytes(other) });
	{
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = FAILED;
		Ref<GaussianSplatWorld> world = loader.load_resident(dir.input, &error);
		RAW_V3_NEED(world.is_valid() && world->bake_hlod() == OK);
		Saver saver;
		RAW_V3_NEED(saver.save_with_payload_mode(world, other, Saver::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED) == OK);
		cases.push_back({ "v3 with a tree", ERR_UNAVAILABLE, "input_already_has_tree", FileAccess::get_file_as_bytes(other) });
		RAW_V3_NEED(world->save_hlod_paged(other) == OK);
		cases.push_back({ "V4", ERR_UNAVAILABLE, "input_already_has_tree", FileAccess::get_file_as_bytes(other) });
	}
	DirAccess::remove_absolute(other);

	const String broken = dir.dir.path_join("broken.gsplatworld");
	const String output = dir.dir.path_join("tree.gsplatworld");
	const String manifest = gs_world_generator::manifest_path_for(output);
	const PackedByteArray old_bytes = String("old output: preserve every byte\n").to_utf8_buffer();
	RAW_V3_NEED(write_bytes(output, old_bytes) && write_bytes(manifest, old_bytes) && write_bytes(broken, old_bytes));
	PackedStringArray before, after;
	RAW_V3_NEED(directory_names(dir.dir, before));
	for (const Case &c : cases) {
		RAW_V3_NEED(write_bytes(broken, c.bytes));
		const Dictionary report = bound_build(broken, output, dir.options());
		CHECK_MESSAGE(int(report.get("error", OK)) == int(c.error), c.name, ": ", text(report));
		CHECK_MESSAGE(String(report.get("reason", "")) == c.reason, c.name, ": ", text(report));
		CHECK_MESSAGE(FileAccess::get_file_as_bytes(output) == old_bytes, c.name);
		CHECK_MESSAGE(FileAccess::get_file_as_bytes(manifest) == old_bytes, c.name);
		CHECK_MESSAGE(directory_empty(dir.scratch), c.name);
		RAW_V3_NEED(directory_names(dir.dir, after));
		CHECK_MESSAGE(after == before, c.name);
	}
	// The GSQ source, opened directly, still refuses what is not a GSQ world.
	GsqAutoTreeSource gsq;
	String reason;
	CHECK(gsq.open(dir.input, &reason) == ERR_UNAVAILABLE);
	CHECK(reason == "input_requires_plain_v3_gsq");
	// And the unbroken file builds over the same destinations.
	const Dictionary report = bound_build(dir.input, output, dir.options());
	CHECK_MESSAGE(int(report.get("error", FAILED)) == OK, text(report));
	CHECK(FileAccess::get_file_as_bytes(output) != old_bytes);
}

// Changes the file before a given read, as an editor saving over it would.
class ChangingSource : public gs_hlod::TiledBakeSource {
public:
	const RawV3AutoTreeSource &source;
	String path;
	uint64_t offset = 0;
	uint32_t change_at = 0;
	mutable std::atomic<uint32_t> reads{ 0 };
	explicit ChangingSource(const RawV3AutoTreeSource &p_source) : source(p_source) {}
	gs_hlod::TiledBakeSourceInfo get_info() const override { return source.get_info(); }
	Error get_chunk_info(uint32_t p_chunk, gs_hlod::TiledBakeChunkInfo &r_info, String *r_error) const override { return source.get_chunk_info(p_chunk, r_info, r_error); }
	Error read_chunk(uint32_t p_chunk, gs_hlod::TiledBakeChunk &r_chunk, String *r_error) const override {
		if (reads.fetch_add(1) == change_at) {
			Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ_WRITE);
			if (file.is_valid()) {
				file->seek(offset);
				file->store_float(0.125f);
				file->flush();
			}
		}
		return source.read_chunk(p_chunk, r_chunk, r_error);
	}
};

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] Raw v3 input changed while the bake reads it fails closed") {
	Dir dir;
	RAW_V3_NEED(dir.make());
	const Splats splats = make_splats(60000, true);
	RAW_V3_NEED(save_world(splats, dir.input));
	gs_hlod::TiledBakeParams params;
	params.max_tile_splats = 16385;
	params.limits.max_ram_bytes = uint64_t(2) << 30;
	params.limits.deadline_usec = UINT64_MAX;
	String reason;
	{
		RawV3AutoTreeSource source;
		RAW_V3_NEED(source.open(dir.input, &reason) == OK);
		// One opacity in the last run: still a valid splat, so only the digest can see it.
		ChangingSource changing(source);
		changing.path = dir.input;
		changing.offset = gs_world_format::kPrefixBytes + uint64_t(splats.gaussians.size() - 1) * sizeof(Gaussian) + offsetof(Gaussian, opacity);
		changing.change_at = source.get_info().chunk_count + 2; // after the histogram pass, while tiles are read
		gs_hlod::BakeResult result;
		gs_hlod::TiledBakeReport report;
		const Error built = gs_hlod::TiledAutoTree::build(changing, params, result, report, &reason);
		CHECK(changing.reads.load() > changing.change_at);
		CHECK(built == ERR_INVALID_DATA);
		CHECK(result.tree.nodes.is_empty());
		CHECK_MESSAGE(source.get_stats().last_reason == "v3_input_changed: content", source.get_stats().last_reason);
	}
	// A file cut after open() is named as changed, not as a plain read error.
	RawV3AutoTreeSource shrinking;
	RAW_V3_NEED(shrinking.open(dir.input, &reason) == OK);
	PackedByteArray head = FileAccess::get_file_as_bytes(dir.input);
	head.resize(4096);
	RAW_V3_NEED(write_bytes(dir.input, head));
	gs_hlod::TiledBakeChunk chunk;
	CHECK(shrinking.read_chunk(shrinking.get_info().chunk_count - 1, chunk, &reason) != OK);
	CHECK_MESSAGE(reason == "v3_input_changed: size", reason);
	CHECK(chunk.gaussians.is_empty());
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] Interrupted raw v3 bake leaves the old output and no partial file") {
	Dir dir;
	RAW_V3_NEED(dir.make());
	RAW_V3_NEED(save_world(make_splats(60000, true), dir.input));
	const String output = dir.dir.path_join("tree.gsplatworld");
	const String manifest = gs_world_generator::manifest_path_for(output);
	Dictionary options = dir.options();
	options["max_tile_splats"] = 16385;
	const Dictionary first = bound_build(dir.input, output, options);
	CHECK_MESSAGE(int(first.get("error", FAILED)) == OK, text(first));
	RAW_V3_NEED(int(first.get("error", FAILED)) == OK);
	const String old_sha = FileAccess::get_sha256(output), old_manifest = FileAccess::get_sha256(manifest);
	const int64_t output_bytes = FileAccess::get_size(output);
	PackedStringArray before, after;
	RAW_V3_NEED(directory_names(dir.dir, before));

	// The byte caps stand in for a full disk: the writer checks them, like the free space,
	// before it writes, and takes the same failure path.
	const char *stops[] = { "test_after_frontier", "deadline", "limit_scratch", "limit_output", "limit_ram" };
	for (const char *stop : stops) {
		const String expected = stop;
		Dictionary run = options.duplicate(true);
		Dictionary limits = run["limits"];
		Dictionary report;
		if (expected == "test_after_frontier") {
			GaussianSplatHlodAutoTree::TestHooks hooks;
			hooks.fail_after_frontier = true;
			report = GaussianSplatHlodAutoTree::build_streamed_for_test(dir.input, output, run, hooks);
			CHECK(int64_t(report.get("tiles_baked", 0)) == 1); // stopped in the middle, not before
		} else {
			if (expected == "deadline") {
				limits["deadline_sec"] = 0.02;
			} else if (expected == "limit_scratch") {
				limits["max_scratch_bytes"] = output_bytes / 3;
			} else if (expected == "limit_output") {
				limits["max_output_bytes"] = output_bytes / 2;
			} else {
				// Above the fixed base, below the run directory plus one tile.
				limits["max_ram_bytes"] = int64_t(132) << 20;
			}
			run["limits"] = limits;
			report = bound_build(dir.input, output, run);
		}
		CHECK_MESSAGE(int(report.get("error", OK)) != OK, expected);
		CHECK_MESSAGE(String(report.get("reason", "")).begins_with(expected), expected, ": ", text(report));
		CHECK_MESSAGE(FileAccess::get_sha256(output) == old_sha, expected);
		CHECK_MESSAGE(FileAccess::get_sha256(manifest) == old_manifest, expected);
		CHECK_MESSAGE(directory_empty(dir.scratch), expected);
		RAW_V3_NEED(directory_names(dir.dir, after));
		CHECK_MESSAGE(after == before, expected);
	}
}

// Highest engine heap use above the starting point until finish(), sampled from a second
// thread. Independent of every reservation the builder reports.
class HeapPeak {
	std::atomic<bool> stop{ false };
	std::atomic<uint64_t> peak{ 0 };
	uint64_t base = OS::get_singleton()->get_static_memory_usage();
	std::thread sampler;

public:
	HeapPeak() {
		sampler = std::thread([this]() {
			while (!stop.load()) {
				peak.store(MAX(peak.load(), uint64_t(OS::get_singleton()->get_static_memory_usage())));
				std::this_thread::yield();
			}
		});
	}
	uint64_t finish() {
		stop.store(true);
		if (sampler.joinable()) {
			sampler.join();
		}
		return peak.load() > base ? peak.load() - base : 0;
	}
	~HeapPeak() { finish(); }
};

// The bake gives tiles to threads of their own only when it admits more than one at a time; a single one runs on the caller's.
struct OffThread {
	const Thread::ID caller = Thread::get_caller_id();
	std::atomic<uint32_t> tiles{ 0 };
	static void tile(void *p_self) {
		OffThread *self = static_cast<OffThread *>(p_self);
		if (Thread::get_caller_id() != self->caller) {
			++self->tiles;
		}
	}
};

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] Raw v3 bake memory stays inside its budget and does not follow the world size") {
	if (OS::get_singleton()->get_static_memory_usage() == 0) {
		FAIL("this build does not track heap use, so the case can prove nothing");
		return;
	}
	// The generator streams these to disk chunk by chunk, in its Morton order.
	// Selected splats: about 37k, 147k and 590k of 288 bytes. Each is four times the one
	// before: the D2-6 scaling case explains why the fullest tile then stays the same.
	constexpr int SIZES = 3, RUNS = SIZES + 1;
	const uint32_t planned[RUNS] = { 65536, 262144, 1048576, 1048576 };
	const int workers[RUNS] = { 1, 1, 1, 4 };
	constexpr int64_t kLimit = int64_t(384) << 20;
	constexpr int64_t kFourWorkers = int64_t(2) << 30; // under kLimit only one of the four is admitted (D2-6)
	constexpr int64_t kTile = 16385;
	constexpr int64_t kSplat = sizeof(Gaussian) + 12 * sizeof(Vector3);
	// What may grow with the world at one worker, from the code:
	// - a node: 96 KiB, the sum the D2-6 scaling case derives (writer and sink tables, manifest);
	// - a run: two copies of its directory record (RawV3AutoTreeSource::open) and the 256 bytes
	//   the tiled bake charges per chunk, with bookkeeping below 4 KiB;
	// - the tile working set does not grow with the world. One tile more or less full changes its
	//   two owners, the gathered input (bake_tile) and the reordered leaves (bake_world);
	// - merging a node holds the payloads of its children twice: stitch() reserves exactly
	//   stitch_bytes() below. Children hold at most 16384 splats each, so this stops at eight
	//   full ones, which a small world does not have. It decides the peak of the largest one.
	constexpr int64_t kNode = 96 * 1024, kRun = 4 * 1024, kTileOwners = 2 * kTile * kSplat;
	auto stitch_bytes = [](int64_t p_children) {
		const int64_t candidate = MIN((p_children + 3) / 4, int64_t(gs_hlod::kMaxNodeSplats));
		return (2 * p_children + 3 * candidate) * kSplat + p_children * 128 + candidate * 64 + (int64_t(1) << 20);
	};
	int64_t payload[RUNS] = {}, measured[RUNS] = {}, nodes[RUNS] = {}, runs[RUNS] = {}, merged[RUNS] = {};
	OffThread batch;
	for (int i = 0; i < RUNS; ++i) {
		TestHlodD2AutoTree::Fixture fixture;
		RAW_V3_NEED(fixture.create(planned[i], gs_world_writer::kCodecNone));
		Dictionary options = fixture.options(workers[i]);
		options["max_tile_splats"] = kTile;
		Dictionary limits = options["limits"];
		const int64_t limit = workers[i] == 1 ? kLimit : kFourWorkers;
		limits["max_ram_bytes"] = limit;
		limits["deadline_sec"] = 180;
		options["limits"] = limits;
		HeapPeak heap;
		gs_hlod::TiledBakeTestHooks tiled;
		tiled.tile_completed = &OffThread::tile;
		tiled.userdata = &batch;
		GaussianSplatHlodAutoTree::TestHooks hooks;
		hooks.tiled = &tiled;
		batch.tiles = 0;
		const Dictionary report = GaussianSplatHlodAutoTree::build_streamed_for_test(fixture.input, fixture.dir.path_join("tree.gsplatworld"), options, hooks);
		measured[i] = int64_t(heap.finish());
		CHECK((batch.tiles.load() > 0) == (workers[i] > 1));
		CHECK_MESSAGE(int(report.get("error", FAILED)) == OK, text(report));
		RAW_V3_NEED(int(report.get("error", FAILED)) == OK);
		const int64_t reserved = report.get("peak_reserved_bytes", 0);
		payload[i] = report.get("source_payload_bytes", 0);
		nodes[i] = report.get("node_count", 0);
		runs[i] = int64_t(fixture.generated.splat_count) / RawV3AutoTreeSource::kRunSplats + 1;
		{
			Ref<GaussianSplatHlodPagedSource> paged;
			paged.instantiate();
			GaussianSplatHlodTree tree;
			Dictionary metadata;
			String reason;
			RAW_V3_NEED(paged->open(fixture.dir.path_join("tree.gsplatworld"), tree, metadata, reason) == OK);
			for (const GaussianSplatHlodNode &node : tree.nodes) {
				int64_t children = 0;
				for (uint32_t c = 0; c < node.child_count; ++c) {
					children += tree.nodes[node.first_child + c].payload_count;
				}
				merged[i] = MAX(merged[i], children);
			}
		}
		MESSAGE("largest merge: ", merged[i], " splats, ", stitch_bytes(merged[i]), " bytes");
		MESSAGE("raw v3 memory: workers ", workers[i], " payload ", payload[i], " heap peak ", measured[i], " reserved ", reserved,
				" limit ", limit, " nodes ", nodes[i], " bytes read ", int64_t(report.get("source_bytes_read", 0)));
		CHECK(payload[i] == int64_t(fixture.generated.splat_count) * kSplat);
		CHECK(measured[i] > 0);
		CHECK(reserved <= limit);
		CHECK(measured[i] <= reserved); // the reservation is honest
	}
	for (int i = 1; i < SIZES; ++i) {
		const int64_t working_set = MAX(stitch_bytes(merged[i]), measured[0] + kTileOwners) - measured[0];
		const int64_t allowed = (nodes[i] - nodes[0]) * kNode + (runs[i] - runs[0]) * kRun + working_set;
		const int64_t grown = payload[i] - payload[0];
		MESSAGE("raw v3 growth: payload +", grown, " heap +", measured[i] - measured[0], " allowed +", allowed);
		CHECK(measured[i] - measured[0] <= allowed);
		if (i == SIZES - 1) {
			CHECK(grown > 2 * allowed); // holding the world would break the bound by far
		}
	}
	// Four workers hold four tiles, still not the world.
	CHECK(measured[RUNS - 1] < payload[RUNS - 1]);
	// The sampler sees a world held in memory, so a source that loads it cannot pass above.
	HeapPeak heap;
	{
		LocalVector<uint8_t> world;
		world.resize(uint32_t(payload[SIZES - 1]));
		std::memset(world.ptr(), 1, world.size());
		const uint64_t until = OS::get_singleton()->get_ticks_usec() + 50000;
		while (OS::get_singleton()->get_ticks_usec() < until) {
			std::this_thread::yield();
		}
	}
	CHECK(int64_t(heap.finish()) >= payload[SIZES - 1]);
}

#undef RAW_V3_NEED

} // namespace TestHlodRawV3AutoTree
