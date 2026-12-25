#pragma once

// Planning the tiles of the out-of-core HLOD bake: where more than max_tile_splats splats
// share an 8 m cell, the planner has to count inside it. One read of the source counts every
// cell of one level; it is not read again per cell.

#include "test_hlod_order_pass.h"

#include <map>
#include <tuple>

namespace TestHlodPlanReads {

using TestHlodOrderPass::build;
using TestHlodRawV3AutoTree::Dir;
using TestHlodRawV3AutoTree::make_splats;
using TestHlodRawV3AutoTree::save_world;
using TestHlodRawV3AutoTree::Splats;
using TestHlodRawV3AutoTree::text;

#define PLAN_NEED(condition) \
	do { \
		if (!(condition)) { \
			FAIL("plan reads precondition failed: ", #condition); \
			return; \
		} \
	} while (0)

constexpr uint32_t kTile = 16385;

// Two dense slabs, 6 m and 3 m wide, each inside one 8 m cell, and a thin rest of the 256 m strip. Random order, or slab by
// slab along x. Just dense enough for the smallest tile: the wide slab overfills its four 4 m cells, the narrow one its 4 m
// cell and the fullest of its 2 m cells. That is three levels, and five cells on the widest of them.
inline Splats dense_splats(bool p_ordered) {
	constexpr uint32_t kWide = 70000, kNarrow = 40000, kRest = 5000;
	Splats splats = make_splats(kWide + kNarrow + kRest, true);
	for (uint32_t i = 0; i < kWide + kNarrow; ++i) {
		const uint32_t block = i < kWide ? 0u : 1u;
		Vector3 &p = splats.gaussians[i].position;
		// make_splats spreads y over 3 m and z over 48 m; along x it is ordered.
		const float width = block == 1u ? 3.0f : 6.0f;
		p.x = float(block) * 64.0f - 63.0f + width * (block == 0u ? float(i) / float(kWide) : float(i - kWide) / float(kNarrow));
		p.y = 2.2f + p.y * 0.2f;
		p.z = 1.0f + (p.z + 24.0f) * width / 48.0f;
	}
	if (!p_ordered) {
		uint32_t random = 0x51a7e5u;
		for (uint32_t i = splats.gaussians.size() - 1u; i > 0u; --i) {
			const uint32_t j = TestHlodD2TiledBake::next_random(random) % (i + 1u);
			SWAP(splats.gaussians[i], splats.gaussians[j]);
			for (uint32_t c = 0; c < splats.high; ++c) {
				SWAP(splats.sh[i * splats.high + c], splats.sh[j * splats.high + c]);
			}
		}
	}
	return splats;
}

// Independent of the planner: the cells of each level from 8 m down that the planner divides in space, from the rule
// itself. A cell over the tile size divides. Where one child of a divided cell holds more than a leaf (16,384), every
// child over a quarter leaf (4,096) is counted too (#1741 parent rule); a child up to a leaf is then beside one, which
// divides once, into leaves (if its splats lie in two octants or more), so its children are never counted. Walked from the 256 m lattice cells, whose parent
// (the root) has the overfull slab cells below it.
inline LocalVector<uint32_t> overfull_cells(const Splats &p_splats) {
	using Key = std::tuple<int64_t, int64_t, int64_t>;
	constexpr uint32_t kLeaf = 16384, kQuarter = 4096;
	auto key = [](const Vector3 &p_p, double p_edge) {
		return Key{ int64_t(std::floor(double(p_p.x) / p_edge)), int64_t(std::floor(double(p_p.y) / p_edge)), int64_t(std::floor(double(p_p.z) / p_edge)) };
	};
	// Cells to divide at the current edge, with their beside flag.
	std::map<Key, bool> divide;
	double edge = 256.0;
	std::map<Key, uint32_t> counts;
	for (const Gaussian &g : p_splats.gaussians) {
		++counts[key(g.position, edge)];
	}
	bool spread_root = false;
	for (const auto &cell : counts) {
		spread_root = spread_root || cell.second > kLeaf;
	}
	for (const auto &cell : counts) {
		const bool beside = spread_root && cell.second <= kLeaf;
		if (beside ? cell.second > kQuarter : cell.second > kTile) {
			divide[cell.first] = beside;
		}
	}
	LocalVector<uint32_t> levels;
	while (!divide.empty() && edge > std::ldexp(1.0, gs_hlod::kMinCellExponent)) {
		const double child_edge = edge * 0.5;
		std::map<Key, uint32_t> child_counts;
		for (const Gaussian &g : p_splats.gaussians) {
			const Key parent = key(g.position, edge);
			if (divide.count(parent)) {
				++child_counts[key(g.position, child_edge)];
			}
		}
		auto parent_of = [](const Key &p_child) {
			return Key{ std::get<0>(p_child) >> 1, std::get<1>(p_child) >> 1, std::get<2>(p_child) >> 1 };
		};
		// Every such cell is counted, a beside one too: its counts say whether it splits (two octants or more).
		if (edge <= 8.0) {
			levels.push_back(uint32_t(divide.size()));
		}
		// Only an ordinary divided cell spreads to its children; a beside cell's children are leaves.
		std::map<Key, bool> spread;
		for (const auto &child : child_counts) {
			const auto parent = divide.find(parent_of(child.first));
			if (parent != divide.end() && !parent->second) {
				spread[parent->first] = spread[parent->first] || child.second > kLeaf;
			}
		}
		std::map<Key, bool> next;
		for (const auto &child : child_counts) {
			const Key parent = parent_of(child.first);
			const auto divided = divide.find(parent);
			if (divided == divide.end() || divided->second) {
				continue;
			}
			const bool beside = spread[parent] && child.second <= kLeaf;
			if (beside ? child.second > kQuarter : child.second > kTile) {
				next[child.first] = beside;
			}
		}
		divide.swap(next);
		edge = child_edge;
	}
	return levels;
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2][PlanReads] Plan reads of a dense unordered file grow with the levels, not with the cells") {
	Dir dir;
	PLAN_NEED(dir.make());
	const Splats splats = dense_splats(false);
	const LocalVector<uint32_t> levels = overfull_cells(splats);
	uint32_t cells = 0;
	for (uint32_t count : levels) {
		cells += count;
	}
	MESSAGE("levels ", levels.size(), " overfull cells ", cells);
	PLAN_NEED(levels.size() >= 3u);
	PLAN_NEED(cells >= levels.size() + 4u);
	PLAN_NEED(save_world(splats, dir.input));
	Dictionary options = dir.options(1);
	options["max_tile_splats"] = kTile;
	const Dictionary report = build(dir.input, dir.dir.path_join("tree.gsplatworld"), options, gs_hlod::TiledBakeTestHooks());
	CHECK_MESSAGE(int(report.get("error", FAILED)) == OK, text(report));
	PLAN_NEED(int(report.get("error", FAILED)) == OK);
	CHECK(int64_t(report.get("order_pass_groups", 0)) == 1);
	// Once each: digests on opening, the coarse count, every level, the order pass.
	const int64_t payload = report.get("source_payload_bytes", 1);
	CHECK(int64_t(report.get("source_bytes_read", 0)) % payload == 0);
	CHECK(int64_t(report.get("source_bytes_read", 0)) / payload == 3 + int64_t(levels.size()));
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2][PlanReads] Plan reads are split when the counters do not fit and never change the tree") {
	// What the planner books per cell in a read: eight counters of 44 bytes, twice.
	const uint64_t cell_bytes = 704;
	for (bool ordered : { false, true }) {
		Dir dir;
		PLAN_NEED(dir.make());
		const Splats splats = dense_splats(ordered);
		const LocalVector<uint32_t> levels = overfull_cells(splats);
		uint32_t cells = 0, widest = 0, pairs = 0;
		for (uint32_t count : levels) {
			cells += count;
			widest = MAX(widest, count);
			pairs += (count + 1u) / 2u;
		}
		PLAN_NEED(levels.size() >= 3u);
		PLAN_NEED(widest >= 5u);
		PLAN_NEED(save_world(splats, dir.input));
		const String expected = dir.dir.path_join("off.gsplatworld"), output = dir.dir.path_join("on.gsplatworld");
		// The planner knows no codec: one comparison shows that a GSQ package stays the same as well, on the unordered file.
		for (const char *codec : { "none", "gsq" }) {
			const bool gsq = String(codec) == "gsq";
			if (gsq && ordered) {
				continue;
			}
			Dictionary options = dir.options(4);
			options["codec"] = codec;
			options["max_tile_splats"] = kTile;
			// The old way: one read for every overfull cell, nothing counted ahead.
			gs_hlod::TiledBakeTestHooks hooks;
			hooks.plan_count_bytes = 0;
			const Dictionary off = build(dir.input, expected, options, hooks);
			CHECK_MESSAGE(int(off.get("error", FAILED)) == OK, text(off));
			PLAN_NEED(int(off.get("error", FAILED)) == OK);
			CHECK(int64_t(off.get("plan_count_passes", -1)) == 0);
			CHECK(int64_t(off.get("plan_cell_reads", -1)) == int64_t(cells));
			const String sha = FileAccess::get_sha256(expected);

			const Dictionary on = build(dir.input, output, options, gs_hlod::TiledBakeTestHooks());
			CHECK_MESSAGE(int(on.get("error", FAILED)) == OK, text(on));
			CHECK(int64_t(on.get("plan_count_passes", -1)) == int64_t(levels.size()));
			CHECK(int64_t(on.get("plan_cell_reads", -1)) == 0);
			CHECK_MESSAGE(FileAccess::get_sha256(output) == sha, codec, " ordered ", ordered);
			CHECK(String(on.get("tree_sha", "")) == String(off.get("tree_sha", "-")));
			CHECK(int64_t(on.get("source_bytes_read", INT64_MAX)) <= int64_t(off.get("source_bytes_read", 0)));
			CHECK(int64_t(on.get("plan_count_bytes", 0)) >= int64_t(widest * cell_bytes));

			if (gsq) {
				continue;
			}
			// Room for two cells: every level takes several reads and books less.
			hooks.plan_count_bytes = 3u * cell_bytes - 1u;
			const Dictionary split = build(dir.input, output, options, hooks);
			CHECK_MESSAGE(int(split.get("error", FAILED)) == OK, text(split));
			CHECK(int64_t(split.get("plan_count_passes", -1)) == int64_t(pairs));
			CHECK(int64_t(split.get("plan_cell_reads", -1)) == 0);
			CHECK(int64_t(on.get("plan_count_bytes", 0)) - int64_t(split.get("plan_count_bytes", 0)) >= int64_t((widest - 2u) * cell_bytes) - int64_t(cells * 256u));
			CHECK(FileAccess::get_sha256(output) == sha);

			if (ordered) {
				continue; // where the room ends does not depend on the order of the file
			}
			// No room for one cell: the old way again.
			hooks.plan_count_bytes = cell_bytes - 1u;
			const Dictionary none = build(dir.input, output, options, hooks);
			CHECK(int64_t(none.get("plan_count_passes", -1)) == 0);
			CHECK(int64_t(none.get("plan_cell_reads", -1)) == int64_t(cells));
			CHECK(FileAccess::get_sha256(output) == sha);
		}
		CHECK(TestHlodD2AutoTree::directory_empty(dir.scratch));
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2][PlanReads] Plan reads stay inside the RAM limit that was enough without them") {
	Dir dir;
	PLAN_NEED(dir.make());
	PLAN_NEED(save_world(dense_splats(false), dir.input));
	Dictionary options = dir.options(1);
	options["max_tile_splats"] = kTile;
	Dictionary limits = options["limits"];
	// One worker without the order pass is the slowest bake of this file.
	limits["deadline_sec"] = 180;
	options["limits"] = limits;
	const String expected = dir.dir.path_join("off.gsplatworld"), output = dir.dir.path_join("on.gsplatworld");
	gs_hlod::TiledBakeTestHooks hooks;
	hooks.plan_count_bytes = 0;
	hooks.order_pass_min = UINT32_MAX;
	const Dictionary off = build(dir.input, expected, options, hooks);
	CHECK_MESSAGE(int(off.get("error", FAILED)) == OK, text(off));
	PLAN_NEED(int(off.get("error", FAILED)) == OK);
	const int64_t limit = off.get("peak_reserved_bytes", 0);
	limits["max_ram_bytes"] = limit;
	options["limits"] = limits;
	hooks.plan_count_bytes = UINT64_MAX;
	const Dictionary on = build(dir.input, output, options, hooks);
	CHECK_MESSAGE(int(on.get("error", FAILED)) == OK, text(on));
	CHECK(int64_t(on.get("plan_count_passes", 0)) > 0);
	CHECK(int64_t(on.get("peak_reserved_bytes", INT64_MAX)) <= limit);
	CHECK(FileAccess::get_sha256(output) == FileAccess::get_sha256(expected));
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2][PlanReads] Plan reads by level give the in-core bake of the same dense splats") {
	for (bool ordered : { false, true }) {
		Dir dir;
		PLAN_NEED(dir.make());
		const Splats splats = dense_splats(ordered);
		const LocalVector<uint32_t> levels = overfull_cells(splats);
		PLAN_NEED(save_world(splats, dir.input));
		gs_hlod::BakeResult expected, actual;
		String reason;
		Error code = OK;
		PLAN_NEED(gs_hlod::bake_world(splats.view(), gs_hlod::BakeParams(), expected, &reason, &code));
		RawV3AutoTreeSource source;
		PLAN_NEED(source.open(dir.input, &reason) == OK);
		gs_hlod::TiledBakeParams params;
		params.max_tile_splats = kTile;
		params.worker_count = 3;
		params.source_decoder_bytes = source.get_decode_scratch_bytes();
		params.limits.max_ram_bytes = uint64_t(2) << 30;
		params.limits.deadline_usec = UINT64_MAX;
		gs_hlod::TiledBakeReport report;
		const Error built = gs_hlod::TiledAutoTree::build(source, params, actual, report, &reason);
		CHECK_MESSAGE(built == OK, "error ", int(built));
		PLAN_NEED(built == OK);
		CHECK(report.plan_count_passes == levels.size());
		CHECK(report.plan_cell_reads == 0u);
		TestHlodD2TiledBake::same_content(expected, actual);
	}
}

#undef PLAN_NEED

} // namespace TestHlodPlanReads
