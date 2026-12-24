#pragma once

// The order pass of the tiled HLOD bake: an input whose splats are not in spatial order is
// written once into per-tile sections of a scratch file instead of being read once per tile.
// It must never change the tree.

#include "test_hlod_raw_v3_auto_tree.h"

namespace TestHlodOrderPass {

using TestHlodD2AutoTree::directory_empty;
using TestHlodD2AutoTree::directory_names;
using TestHlodRawV3AutoTree::Dir;
using TestHlodRawV3AutoTree::make_splats;
using TestHlodRawV3AutoTree::save_world;
using TestHlodRawV3AutoTree::Splats;
using TestHlodRawV3AutoTree::text;

#define ORDER_NEED(condition) \
	do { \
		if (!(condition)) { \
			FAIL("order pass precondition failed: ", #condition); \
			return; \
		} \
	} while (0)

inline Dictionary build(const String &p_input, const String &p_output, const Dictionary &p_options, const gs_hlod::TiledBakeTestHooks &p_hooks) {
	GaussianSplatHlodAutoTree::TestHooks hooks;
	hooks.tiled = &p_hooks;
	return GaussianSplatHlodAutoTree::build_streamed_for_test(p_input, p_output, p_options, hooks);
}

inline gs_hlod::TiledBakeTestHooks pass_off() {
	gs_hlod::TiledBakeTestHooks hooks;
	hooks.order_pass_min = UINT32_MAX;
	return hooks;
}

// Gives 16 tiles of kTile, which is the smallest tile the bake allows. The pass is taken when the tiles read the source 8 times.
constexpr uint32_t kSplats = 80000;
constexpr uint32_t kTile = 16385;

// Random order, with ties: more than two leaves of splats on one point, so the bake splits them by original index, and in the
// rest every 16th splat on its predecessor's position.
inline Splats tied_splats() {
	Splats splats = make_splats(kSplats, false);
	const Vector3 point(11.0f, 1.0f, 3.0f);
	uint32_t on_point = 0;
	for (uint32_t i = 1; i < kSplats; ++i) {
		if (i % 2u == 0u && on_point < 2u * gs_hlod::kMaxNodeSplats + 232u) {
			splats.gaussians[i].position = point;
			++on_point;
		} else if (i % 16u == 1u) {
			splats.gaussians[i].position = splats.gaussians[i - 1u].position;
		}
	}
	return splats;
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2][OrderPass] Order pass gives the same V4 bytes on both sides of its threshold, ties included") {
	Dir dir;
	ORDER_NEED(dir.make());
	ORDER_NEED(save_world(tied_splats(), dir.input));
	const String expected = dir.dir.path_join("off.gsplatworld"), output = dir.dir.path_join("on.gsplatworld");
	// The bake decides on the pass before it starts a worker, and it does not know the codec: TiledAutoTree hands finished
	// nodes to the writer. So the threshold is asked once, and the pass itself with one and four workers and with both codecs.
	struct Way {
		const char *codec;
		int workers;
		bool threshold;
	};
	for (const Way &way : { Way{ "none", 1, true }, Way{ "none", 4, false }, Way{ "gsq", 4, false } }) {
		Dictionary options = dir.options(way.workers);
		options["codec"] = way.codec;
		options["max_tile_splats"] = kTile;
		const Dictionary off = build(dir.input, expected, options, pass_off());
		CHECK_MESSAGE(int(off.get("error", FAILED)) == OK, text(off));
		ORDER_NEED(int(off.get("error", FAILED)) == OK);
		CHECK_FALSE(off.has("order_pass_groups"));
		const int64_t payload = off.get("source_payload_bytes", 0);
		const int64_t off_passes = int64_t(off.get("source_bytes_read", 0)) / payload;
		ORDER_NEED(off_passes > int64_t(gs_hlod::kOrderPassMinPasses));
		const String sha = FileAccess::get_sha256(expected);
		// Production threshold; then exactly at and just above this world's tile passes.
		// What the bake reads beside the tiles is the same with and without the pass.
		gs_hlod::TiledBakeTestHooks hooks;
		const Dictionary on = build(dir.input, output, options, hooks);
		CHECK_MESSAGE(int(on.get("error", FAILED)) == OK, text(on));
		ORDER_NEED(int(on.get("error", FAILED)) == OK);
		CHECK(int64_t(on.get("order_pass_groups", 0)) == 1);
		CHECK(int64_t(on.get("order_pass_bytes", 0)) == payload + int64_t(kSplats) * 4);
		CHECK_MESSAGE(FileAccess::get_sha256(output) == sha, way.codec, " ", way.workers);
		CHECK(String(on.get("tree_sha", "")) == String(off.get("tree_sha", "-")));
		const int64_t tile_passes = off_passes - int64_t(on.get("source_bytes_read", 0)) / payload + 1;
		MESSAGE("tiles ", int(off.get("tiles_planned", 0)), " tile passes ", tile_passes);
		for (int64_t above = 0; way.threshold && above < 2; ++above) {
			hooks.order_pass_min = uint32_t(tile_passes + above);
			const Dictionary edge = build(dir.input, output, options, hooks);
			CHECK_MESSAGE(int(edge.get("error", FAILED)) == OK, text(edge));
			CHECK(edge.has("order_pass_groups") == (above == 0));
			CHECK(FileAccess::get_sha256(output) == sha);
		}
		CHECK(directory_empty(dir.scratch));
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2][OrderPass] Order pass is not taken for a file in spatial order") {
	Dir dir;
	ORDER_NEED(dir.make());
	ORDER_NEED(save_world(make_splats(150000, true), dir.input));
	Dictionary options = dir.options(1);
	options["max_tile_splats"] = kTile;
	const String a = dir.dir.path_join("a.gsplatworld"), b = dir.dir.path_join("b.gsplatworld");
	const Dictionary off = build(dir.input, a, options, pass_off());
	const Dictionary on = build(dir.input, b, options, gs_hlod::TiledBakeTestHooks());
	CHECK_MESSAGE(int(on.get("error", FAILED)) == OK, text(on));
	CHECK(int64_t(on.get("tiles_planned", 0)) >= int64_t(gs_hlod::kOrderPassMinPasses)); // a random file would take it
	CHECK_FALSE(on.has("order_pass_groups"));
	CHECK_FALSE(on.has("order_pass_skipped"));
	CHECK(int64_t(on.get("source_bytes_read", 0)) == int64_t(off.get("source_bytes_read", -1)));
	CHECK(int64_t(on.get("peak_reserved_bytes", 0)) == int64_t(off.get("peak_reserved_bytes", -1)));
	CHECK(int64_t(on.get("scratch_bytes_total", 0)) == int64_t(off.get("scratch_bytes_total", -1)));
	CHECK(FileAccess::get_sha256(a) == FileAccess::get_sha256(b));
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2][OrderPass] Order pass works in groups when its buffers do not fit and stays inside the RAM limit") {
	Dir dir;
	ORDER_NEED(dir.make());
	ORDER_NEED(save_world(tied_splats(), dir.input));
	Dictionary options = dir.options(1);
	options["max_tile_splats"] = kTile;
	const String expected = dir.dir.path_join("off.gsplatworld"), output = dir.dir.path_join("on.gsplatworld");
	const Dictionary off = build(dir.input, expected, options, pass_off());
	ORDER_NEED(int(off.get("error", FAILED)) == OK);
	const int64_t tiles = off.get("tiles_planned", 0);
	gs_hlod::TiledBakeTestHooks hooks;
	// Room for a third of the tiles at the 16 KiB minimum each: three or four reads of the source.
	hooks.order_buffer_bytes = uint64_t((tiles + 2) / 3) * 16384u;
	const Dictionary on = build(dir.input, output, options, hooks);
	CHECK_MESSAGE(int(on.get("error", FAILED)) == OK, text(on));
	CHECK(int64_t(on.get("order_pass_groups", 0)) == 3);
	CHECK(FileAccess::get_sha256(output) == FileAccess::get_sha256(expected));
	// No room for a single buffer: the old way, nothing refused.
	hooks.order_buffer_bytes = 16383u;
	const Dictionary none = build(dir.input, output, options, hooks);
	CHECK_MESSAGE(int(none.get("error", FAILED)) == OK, text(none));
	CHECK_FALSE(none.has("order_pass_groups"));
	CHECK(int64_t(none.get("order_pass_skipped", 0)) == 1);
	CHECK(FileAccess::get_sha256(output) == FileAccess::get_sha256(expected));
	// The smallest limit that bakes without the pass still bakes with it, inside that limit.
	const int64_t limit = off.get("peak_reserved_bytes", 0);
	Dictionary limits = options["limits"];
	limits["max_ram_bytes"] = limit;
	options["limits"] = limits;
	const Dictionary tight_off = build(dir.input, expected, options, pass_off());
	ORDER_NEED(int(tight_off.get("error", FAILED)) == OK);
	const Dictionary tight = build(dir.input, output, options, gs_hlod::TiledBakeTestHooks());
	CHECK_MESSAGE(int(tight.get("error", FAILED)) == OK, text(tight));
	CHECK(int64_t(tight.get("peak_reserved_bytes", INT64_MAX)) <= limit);
	CHECK(FileAccess::get_sha256(output) == FileAccess::get_sha256(expected));
	CHECK(directory_empty(dir.scratch));
}

struct Damage {
	bool truncate = false;
	bool done = false;
	static void run(void *p_user, const String &p_path) {
		Damage *self = static_cast<Damage *>(p_user);
		PackedByteArray bytes = FileAccess::get_file_as_bytes(p_path);
		if (bytes.is_empty()) {
			return;
		}
		if (self->truncate) {
			bytes.resize(bytes.size() - 1);
		} else {
			// One bit of an opacity in the middle: a valid splat, only a different one.
			const int64_t record = int64_t(sizeof(uint32_t) + sizeof(Gaussian) + 12 * sizeof(Vector3));
			bytes.ptrw()[bytes.size() / 2 / record * record + int64_t(sizeof(uint32_t)) + int64_t(offsetof(Gaussian, opacity))] ^= 1u;
		}
		self->done = TestHlodD2AutoTree::write_bytes(p_path, bytes);
	}
};

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2][OrderPass] Order pass refuses a section that does not read back as written") {
	Dir dir;
	ORDER_NEED(dir.make());
	ORDER_NEED(save_world(tied_splats(), dir.input));
	Dictionary options = dir.options(2);
	options["max_tile_splats"] = kTile;
	const String output = dir.dir.path_join("tree.gsplatworld");
	PackedStringArray before, after;
	ORDER_NEED(directory_names(dir.dir, before));
	for (bool truncate : { false, true }) {
		Damage damage;
		damage.truncate = truncate;
		gs_hlod::TiledBakeTestHooks hooks;
		hooks.order_file_ready = Damage::run;
		hooks.userdata = &damage;
		const Dictionary report = build(dir.input, output, options, hooks);
		CHECK(damage.done);
		CHECK_MESSAGE(int(report.get("error", OK)) == ERR_FILE_CORRUPT, text(report));
		CHECK_MESSAGE(String(report.get("reason", "")) == "order_scratch_corrupt", text(report));
		ORDER_NEED(directory_names(dir.dir, after));
		CHECK(after == before);
		CHECK(directory_empty(dir.scratch));
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2][OrderPass] Order pass without disk refuses a raw input before writing and leaves a GSQ input on its old way") {
	Dir dir;
	ORDER_NEED(dir.make());
	ORDER_NEED(save_world(tied_splats(), dir.input));
	Dictionary options = dir.options(1);
	options["max_tile_splats"] = kTile;
	Dictionary limits = options["limits"];
	const int64_t need = int64_t(kSplats) * int64_t(sizeof(uint32_t) + sizeof(Gaussian) + 12 * sizeof(Vector3));
	const String output = dir.dir.path_join("tree.gsplatworld");
	limits["max_scratch_bytes"] = need - 1;
	options["limits"] = limits;
	const Dictionary refused = build(dir.input, output, options, gs_hlod::TiledBakeTestHooks());
	CHECK(int(refused.get("error", OK)) == ERR_PARAMETER_RANGE_ERROR);
	CHECK_MESSAGE(String(refused.get("reason", "")).begins_with("order_limit_scratch"), text(refused));
	CHECK_MESSAGE(String(refused.get("reason", "")).contains(itos(need)), text(refused));
	CHECK_MESSAGE(String(refused.get("reason", "")).contains(itos(need - 1)), text(refused));
	CHECK_FALSE(refused.has("scratch_bytes_total")); // nothing was written
	CHECK_FALSE(FileAccess::exists(output));
	CHECK(directory_empty(dir.scratch));

	// GSQ input, wanted by a lowered threshold because the generator writes spatial order.
	TestHlodD2AutoTree::Fixture gsq;
	ORDER_NEED(gsq.create(65536));
	Dictionary gsq_options = gsq.options(1);
	gsq_options["max_tile_splats"] = kTile;
	const String expected = gsq.dir.path_join("off.gsplatworld"), actual = gsq.dir.path_join("on.gsplatworld");
	const Dictionary off = build(gsq.input, expected, gsq_options, pass_off());
	ORDER_NEED(int(off.get("error", FAILED)) == OK);
	gs_hlod::TiledBakeTestHooks wanted;
	wanted.order_pass_min = 1;
	const Dictionary taken = build(gsq.input, actual, gsq_options, wanted);
	CHECK_MESSAGE(int(taken.get("error", FAILED)) == OK, text(taken));
	CHECK(int64_t(taken.get("order_pass_groups", 0)) == 1);
	CHECK(FileAccess::get_sha256(actual) == FileAccess::get_sha256(expected));
	// The rest of the build stays below the bound the decision uses; both are reported.
	MESSAGE("rest bound ", int64_t(taken.get("order_pass_rest_bound_bytes", 0)), " used ", int64_t(taken.get("order_pass_rest_used_bytes", 0)));
	CHECK(int64_t(taken.get("order_pass_rest_used_bytes", 0)) > 0);
	CHECK(int64_t(taken.get("order_pass_rest_used_bytes", 0)) <= int64_t(taken.get("order_pass_rest_bound_bytes", 0)));
	// The scratch limit this input needs without the pass is enough with it.
	Dictionary gsq_limits = gsq_options["limits"];
	gsq_limits["max_scratch_bytes"] = int64_t(off.get("scratch_combined_bytes_peak", 0)) + 65536;
	gsq_options["limits"] = gsq_limits;
	const Dictionary tight_off = build(gsq.input, expected, gsq_options, pass_off());
	CHECK_MESSAGE(int(tight_off.get("error", FAILED)) == OK, text(tight_off));
	TestHlodRawV3AutoTree::WarningProbe warnings;
	const Dictionary skipped = build(gsq.input, actual, gsq_options, wanted);
	CHECK_MESSAGE(int(skipped.get("error", FAILED)) == OK, text(skipped));
	CHECK(int64_t(skipped.get("order_pass_skipped", 0)) == 1);
	CHECK(warnings.slow_source == 1);
	CHECK_FALSE(skipped.has("order_pass_groups"));
	CHECK(FileAccess::get_sha256(actual) == FileAccess::get_sha256(expected));
	CHECK(directory_empty(gsq.scratch));
}

#undef ORDER_NEED

} // namespace TestHlodOrderPass
