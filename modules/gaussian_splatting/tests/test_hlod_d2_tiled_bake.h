#pragma once

// D2-2 phase 1: runtime-red tests against TiledAutoTree's ERR_UNAVAILABLE stub.
// Registered exactly like test_hlod_d2_bake.h: modules/SCsub globs tests/*.h.
// [WorldIO] selects the existing host-only lane. No fixture files or new guard.
// Identity includes every node-record field and every Gaussian/SH payload byte;
// timings and allocator state are deliberately excluded. No cross-toolchain claim.

#include "test_macros.h"

#include "../core/gaussian_semantic.h"
#include "../core/gaussian_splat_hlod_tiled_bake.h"
#include "../core/gaussian_splat_hlod_tiled_internal.h"
#include "core/os/os.h"

#include <algorithm>
#include <cstring>
#include <vector>
#include "hlod_leaf_snap_oracle.h"

namespace TestHlodD2TiledBake {

using namespace gs_hlod;

// REQUIRE alone does not stop execution in Godot's no-exceptions test build.
#define D2_TILED_NEED(condition) \
	do { \
		if (!(condition)) { \
			FAIL("D2 tiled precondition failed: ", #condition); \
			return; \
		} \
	} while (0)

inline uint32_t next_random(uint32_t &r_state) {
	r_state ^= r_state << 13;
	r_state ^= r_state >> 17;
	r_state ^= r_state << 5;
	return r_state;
}

struct Input {
	LocalVector<Gaussian> gaussians;
	LocalVector<Vector3> sh;
	uint32_t high_count = 0;

	BakeInput view() const {
		return { gaussians.ptr(), sh.ptr(), gaussians.size(), high_count, high_count ? 3u : 0u };
	}
};

inline Input make_input(uint32_t p_count, uint32_t p_clusters, uint32_t p_high = 0, float p_shift = 0.0f) {
	Input input;
	input.high_count = p_high;
	input.gaussians.resize(p_count);
	input.sh.resize(p_count * p_high);
	uint32_t random = 0xd202babeu;
	for (uint32_t i = 0; i < p_count; ++i) {
		const uint32_t cluster = i % p_clusters;
		Gaussian &g = input.gaussians[i];
		// Eight clusters: two e=7 parents, each with four e=6 frontier
		// cells of 20,480 splats. Both parents exceed B_max=65,536, so
		// root AND parent levels must be stitched above the eight tiles.
		const float x = float((cluster & 1u) * 128u + ((cluster >> 1u) & 1u) * 64u);
		const float y = float(((cluster >> 2u) & 1u) * 64u);
		const float dx = 1.0f + float(next_random(random) & 1023u) / 256.0f;
		const float dy = 1.0f + float(next_random(random) & 1023u) / 256.0f;
		const float dz = 1.0f + float(next_random(random) & 1023u) / 256.0f;
		g.position = Vector3(x + dx + p_shift, y + dy + p_shift, dz + p_shift);
		// Exact equal importance forces source-index ties. Distinct colours and
		// SH make input reordering observable in actual payload, not just IDs.
		g.scale = Vector3(0.03125f, 0.015625f, 0.0078125f);
		g.rotation = Quaternion(0, 0, 0, 1);
		g.opacity = 0.5f;
		const float red = float(next_random(random) & 65535u) / 65536.0f;
		const float green = float(next_random(random) & 65535u) / 65536.0f;
		g.sh_dc = Color(red, green, float(i % 251u) / 256.0f, 1.0f);
		g.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
		for (uint32_t c = 0; c < (p_high ? 3u : 0u); ++c) {
			g.sh_1[c] = Vector3(float(next_random(random) & 255u) / 4096.0f, -0.03125f, 0.0625f);
		}
		for (uint32_t c = 0; c < p_high; ++c) {
			input.sh[i * p_high + c] = Vector3(float(next_random(random) & 255u) / 4096.0f, float(c) / 256.0f, -0.015625f);
		}
	}
	return input;
}

class Source : public TiledBakeSource {
	const Input &input;
	std::vector<uint32_t> order;
	static constexpr uint32_t CHUNK_SIZE = 4093; // crosses cluster/leaf boundaries

public:
	mutable std::atomic<uint32_t> reads{ 0 };

	Source(const Input &p_input, bool p_shuffle) : input(p_input) {
		const uint32_t count = (input.gaussians.size() + CHUNK_SIZE - 1u) / CHUNK_SIZE;
		for (uint32_t i = 0; i < count; ++i) {
			order.push_back(i);
		}
		if (p_shuffle) {
			uint32_t random = 0x9e3779b9u;
			for (uint32_t i = count; i > 1u; --i) {
				std::swap(order[i - 1u], order[next_random(random) % i]);
			}
		}
	}

	bool is_shuffled() const { return !std::is_sorted(order.begin(), order.end()); }

	TiledBakeSourceInfo get_info() const override {
		return { input.gaussians.size(), uint32_t(order.size()), input.high_count, input.high_count ? 3u : 0u };
	}

	Error get_chunk_info(uint32_t p_chunk, TiledBakeChunkInfo &r_info, String *r_error) const override {
		if (p_chunk >= order.size()) {
			if (r_error) {
				*r_error = "Synthetic chunk index out of range.";
			}
			return ERR_INVALID_PARAMETER;
		}
		r_info.first_splat = order[p_chunk] * CHUNK_SIZE;
		r_info.splat_count = MIN(CHUNK_SIZE, input.gaussians.size() - r_info.first_splat);
		r_info.centre_bounds = AABB(input.gaussians[r_info.first_splat].position, Vector3());
		for (uint32_t i = 1; i < r_info.splat_count; ++i) {
			r_info.centre_bounds.expand_to(input.gaussians[r_info.first_splat + i].position);
		}
		return OK;
	}

	Error read_chunk(uint32_t p_chunk, TiledBakeChunk &r_chunk, String *r_error) const override {
		TiledBakeChunkInfo info;
		const Error code = get_chunk_info(p_chunk, info, r_error);
		if (code != OK) {
			return code;
		}
		r_chunk.gaussians.resize(info.splat_count);
		r_chunk.sh_high_order.resize(info.splat_count * input.high_count);
		for (uint32_t i = 0; i < info.splat_count; ++i) {
			r_chunk.gaussians[i] = input.gaussians[info.first_splat + i];
			for (uint32_t c = 0; c < input.high_count; ++c) {
				r_chunk.sh_high_order[i * input.high_count + c] = input.sh[(info.first_splat + i) * input.high_count + c];
			}
		}
		reads.fetch_add(1);
		return OK;
	}
};

inline TiledBakeParams params(uint32_t p_workers = 1) {
	TiledBakeParams p;
	p.max_tile_splats = 65536;
	p.worker_count = p_workers;
	p.limits.max_ram_bytes = uint64_t(2) << 30;
	p.limits.deadline_usec = OS::get_singleton()->get_ticks_usec() + 5400ull * 1000000ull;
	return p;
}

inline bool complete(const BakeResult &p_result, const Input &p_input) {
	String error;
	const auto &t = p_result.tree;
	if (!gs_hlod_validate_tree(t, &error) || t.nodes.is_empty() || !t.interior_resident ||
			t.leaf_splat_count != p_input.gaussians.size() || t.sh_high_order_count != p_input.high_count ||
			p_result.leaf_gaussians.size() != t.leaf_splat_count || p_result.leaf_source_index.size() != t.leaf_splat_count ||
			p_result.leaf_sh_high_order.size() != uint64_t(t.leaf_splat_count) * t.sh_high_order_count ||
			t.interior_gaussians.size() != t.interior_splat_count ||
			t.interior_sh_high_order.size() != uint64_t(t.interior_splat_count) * t.sh_high_order_count) {
		FAIL("Incomplete/invalid tiled bake: ", error.utf8().get_data());
		return false;
	}
	CHECK(t.bake_rule_version == gs_hlod::kBakeRuleVersion); // #1741: 5, the energy merge and count parent rule
	CHECK(t.top_level_nodes.is_empty());
	CHECK(t.instances.is_empty());
	uint32_t next_child = 1;
	uint64_t interior_cursor = t.leaf_splat_count;
	for (const auto &n : t.nodes) {
		if (!n.is_leaf()) {
			CHECK(n.first_child == next_child);
			CHECK(n.payload_first == interior_cursor);
			next_child += n.child_count;
			interior_cursor += n.payload_count;
		}
	}
	CHECK(next_child == t.nodes.size());
	CHECK(interior_cursor == uint64_t(t.leaf_splat_count) + t.interior_splat_count);
	std::vector<bool> seen(t.leaf_splat_count, false);
	// #1582: the leaves are the input up to the bake's leaf centre snap (independent oracle, hlod_leaf_snap_oracle.h).
	LocalVector<double> centers;
	if (!gs_test_leaf_snap::leaf_centers(t, centers)) {
		FAIL("the leaves do not tile the leaf section");
		return false;
	}
	for (uint32_t i = 0; i < t.leaf_splat_count; ++i) {
		const uint32_t src = p_result.leaf_source_index[i];
		if (src >= seen.size() || seen[src]) {
			FAIL("Missing/duplicated global leaf source index");
			return false;
		}
		seen[src] = true;
		CHECK(gs_test_leaf_snap::leaf_matches_input(p_result.leaf_gaussians[i], p_input.gaussians[src], centers.ptr() + uint64_t(i) * 3u));
		for (uint32_t c = 0; c < t.sh_high_order_count; ++c) {
			CHECK(std::memcmp(&p_result.leaf_sh_high_order[i * t.sh_high_order_count + c],
					&p_input.sh[src * t.sh_high_order_count + c], sizeof(Vector3)) == 0);
		}
	}
	return true;
}

inline bool in_core(const Input &p_input, BakeResult &r_result) {
	String error;
	Error code = OK; // bake_world writes r_code only on failure
	if (!bake_world(p_input.view(), BakeParams(), r_result, &error, &code) || code != OK) {
		FAIL("In-core identity oracle failed: ", int(code), " ", error.utf8().get_data());
		return false;
	}
	return complete(r_result, p_input);
}

template <class T>
inline void append(std::vector<uint8_t> &r_bytes, const T &p_value) {
	const auto *begin = reinterpret_cast<const uint8_t *>(&p_value);
	r_bytes.insert(r_bytes.end(), begin, begin + sizeof(T));
}

// Test-only byte stream, not a file format. Do NOT rebase IDs/offsets or sort
// records: doing so would hide BFS/assembly defects. Node fields are explicit
// to avoid C++ padding; Gaussian is the existing pinned 144-byte payload ABI.
// Source indices are checked separately so R9 cannot pass on an ID-only change.
inline std::vector<uint8_t> content_bytes(const BakeResult &p_result) {
	const auto &t = p_result.tree;
	std::vector<uint8_t> bytes;
	append(bytes, t.origin);
	append(bytes, t.bake_rule_version);
	append(bytes, t.leaf_splat_count);
	append(bytes, t.interior_splat_count);
	append(bytes, t.sh_high_order_count);
	append(bytes, t.nodes.size());
	for (const auto &n : t.nodes) {
		append(bytes, n.cell.e);
		append(bytes, n.cell.ix);
		append(bytes, n.cell.iy);
		append(bytes, n.cell.iz);
		append(bytes, n.aabb_min);
		append(bytes, n.aabb_max);
		append(bytes, n.radius);
		append(bytes, n.geometric_error);
		append(bytes, n.error_chosen);
		append(bytes, n.error_rejected);
		append(bytes, n.parent);
		append(bytes, n.first_child);
		append(bytes, n.child_count);
		append(bytes, n.height);
		append(bytes, n.payload_first);
		append(bytes, n.payload_count);
		append(bytes, n.flags);
		append(bytes, n.overlap_footprint);
	}
	for (const auto &g : p_result.leaf_gaussians) {
		append(bytes, g);
	}
	for (const auto &sh : p_result.leaf_sh_high_order) {
		append(bytes, sh);
	}
	for (const auto &g : t.interior_gaussians) {
		append(bytes, g);
	}
	for (const auto &sh : t.interior_sh_high_order) {
		append(bytes, sh);
	}
	return bytes;
}

inline void same_content(const BakeResult &p_expected, const BakeResult &p_actual) {
	CHECK(content_bytes(p_actual) == content_bytes(p_expected));
	D2_TILED_NEED(p_actual.leaf_source_index.size() == p_expected.leaf_source_index.size());
	for (uint32_t i = 0; i < p_expected.leaf_source_index.size(); ++i) {
		CHECK(p_actual.leaf_source_index[i] == p_expected.leaf_source_index[i]);
	}
}

inline bool tiled(const Source &p_source, const Input &p_input, const TiledBakeParams &p_params,
		BakeResult &r_result, TiledBakeReport &r_report) {
	String error;
	const Error code = TiledAutoTree::build(p_source, p_params, r_result, r_report, &error);
	if (code != OK) {
		FAIL("Tiled build must succeed: ", int(code), " ", error.utf8().get_data());
		return false;
	}
	CHECK(r_report.peak_reserved_bytes > 0u);
	CHECK(r_report.peak_reserved_bytes <= p_params.limits.max_ram_bytes);
	CHECK(r_report.largest_tile_splats <= p_params.max_tile_splats);
	return complete(r_result, p_input);
}

inline void no_output(const BakeResult &p_result) {
	CHECK(p_result.tree.nodes.is_empty());
	CHECK(p_result.tree.top_level_nodes.is_empty());
	CHECK(p_result.tree.instances.is_empty());
	CHECK(p_result.tree.interior_gaussians.is_empty());
	CHECK(p_result.tree.interior_sh_high_order.is_empty());
	CHECK(p_result.tree.leaf_splat_count == 0u);
	CHECK(p_result.tree.interior_splat_count == 0u);
	CHECK_FALSE(p_result.tree.interior_resident);
	CHECK(p_result.tree.interior_file_path.is_empty());
	CHECK(p_result.tree.interior_gaussian_offset == 0u);
	CHECK(p_result.tree.interior_sh_offset == 0u);
	CHECK(p_result.leaf_gaussians.is_empty());
	CHECK(p_result.leaf_sh_high_order.is_empty());
	CHECK(p_result.leaf_source_index.is_empty());
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] tiled bytes equal in-core across leaf and multi-level worlds") {
	// Fails on any changed node field, payload byte, SH coefficient, global index,
	// missing tile, single-level-only stitch, or non-BFS assembled interior offset.
	uint32_t count = 257, clusters = 1, high = 0;
	float shift = 0.0f;
	SUBCASE("single SH0 leaf") {
		count = 257;
	}
	SUBCASE("single SH3 tile") {
		count = 40960;
		high = 12;
	}
	SUBCASE("eight SH3 tiles and two stitch levels") {
		count = 163840;
		clusters = 8;
		high = 12;
	}
	SUBCASE("origin-centred root with SH0 tiles") {
		count = 163840;
		clusters = 8;
		shift = -32.0f;
	}
	const Input input = make_input(count, clusters, high, shift);
	Source source(input, true);
	BakeResult expected, actual;
	D2_TILED_NEED(in_core(input, expected));
	if (clusters == 8 && shift == 0.0f) {
		// Independently confirm the fixture forces two levels ABOVE the frontier,
		// rather than mistaking a deep tile subtree for multi-level stitching.
		std::vector<uint32_t> descendants(expected.tree.nodes.size(), 0u);
		for (uint32_t i = expected.tree.nodes.size(); i > 0; --i) {
			const auto &n = expected.tree.nodes[i - 1u];
			if (n.is_leaf()) {
				descendants[i - 1u] = n.payload_count;
			}
			if (n.parent != kNoParent) {
				descendants[n.parent] += descendants[i - 1u];
			}
		}
		uint32_t frontier_at_depth_two = 0;
		for (uint32_t i = 0; i < expected.tree.nodes.size(); ++i) {
			const auto &n = expected.tree.nodes[i];
			if (n.parent == 0u && descendants[i] > 65536u) {
				for (uint32_t c = 0; c < n.child_count; ++c) {
					const uint32_t leaves = descendants[n.first_child + c];
					if (leaves > kMaxNodeSplats && leaves <= 65536u) {
						++frontier_at_depth_two;
					}
				}
			}
		}
		CHECK(frontier_at_depth_two == 8u);
	}
	TiledBakeReport report;
	D2_TILED_NEED(tiled(source, input, params(), actual, report));
	same_content(expected, actual);
	if (clusters == 8 && shift == 0.0f) {
		CHECK(report.tiles_baked >= 8u);
		CHECK(report.stitch_levels >= 2u);
		CHECK(report.largest_tile_splats > kMaxNodeSplats);
		CHECK(source.reads.load() > source.get_info().chunk_count); // actually re-iterated
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] tiled bytes are identical with 1 2 and 8 workers") {
	// Fails if scheduling changes record/payload order, IDs, merge math or offsets.
	const Input input = make_input(163840, 8, 12);
	BakeResult expected;
	D2_TILED_NEED(in_core(input, expected));
	std::vector<uint8_t> serial_bytes;
	for (uint32_t workers : { 1u, 2u, 8u }) {
		CAPTURE(workers);
		Source source(input, true);
		D2_TILED_NEED(source.is_shuffled());
		BakeResult actual;
		TiledBakeReport report;
		D2_TILED_NEED(tiled(source, input, params(workers), actual, report));
		CHECK(report.tiles_baked >= 8u);
		CHECK(report.stitch_levels >= 2u);
		same_content(expected, actual);
		if (workers == 1u) {
			serial_bytes = content_bytes(actual);
		}
		CHECK(content_bytes(actual) == serial_bytes);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] shuffled tile input without ordering changes payload bytes") {
	// Fails if the R9 hook is unwired, the fixture has no observable ties, or
	// the byte comparator ignores order. Both builds MUST succeed; errors or
	// empty results cannot satisfy the inequality. Only input ordering changes.
	const Input input = make_input(163840, 8, 12);
	Source ordered_source(input, false), shuffled_source(input, true);
	D2_TILED_NEED(shuffled_source.is_shuffled());
	BakeResult expected, ordered, repaired, broken;
	D2_TILED_NEED(in_core(input, expected));
	TiledBakeReport report;
	TiledBakeParams p = params(2);
	D2_TILED_NEED(tiled(ordered_source, input, p, ordered, report));
	D2_TILED_NEED(tiled(shuffled_source, input, p, repaired, report));
	same_content(expected, ordered);
	same_content(expected, repaired);
	TiledBakeTestHooks hooks;
	hooks.bypass_input_ordering = true;
	p.test_hooks = &hooks;
	D2_TILED_NEED(tiled(shuffled_source, input, p, broken, report));
	CHECK(content_bytes(broken) != content_bytes(expected));
	D2_TILED_NEED(broken.leaf_gaussians.size() == expected.leaf_gaussians.size());
	CHECK(std::memcmp(broken.leaf_gaussians.ptr(), expected.leaf_gaussians.ptr(),
			size_t(expected.leaf_gaussians.size()) * sizeof(Gaussian)) != 0);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] tiled RAM admission fails closed and can retry") {
	// Fails if a one-byte aggregate budget is ignored, loses its distinct status,
	// leaves stale/partial output, or leaks reservations that prevent a legal retry.
	const Input input = make_input(40960, 1, 12);
	Source source(input, true);
	BakeResult expected, result;
	D2_TILED_NEED(in_core(input, expected));
	result = expected; // cleanup must clear existing output, not just fresh vectors
	TiledBakeParams p = params(8);
	p.limits.max_ram_bytes = 1;
	TiledBakeReport report;
	String error;
	CHECK(TiledAutoTree::build(source, p, result, report, &error) == ERR_OUT_OF_MEMORY);
	CHECK_FALSE(error.is_empty());
	no_output(result);
	D2_TILED_NEED(tiled(source, input, params(8), result, report));
	same_content(expected, result);
}

struct StopControl {
	std::atomic<uint64_t> now{ 0 };
	std::atomic<bool> cancelled{ false };
	std::atomic<uint32_t> completed{ 0 };
	uint64_t deadline = 0; // immutable while workers run, in the real OS tick domain
	bool expire = false; // configured before build; immutable while workers run

	static uint64_t clock(void *p_data) { return static_cast<StopControl *>(p_data)->now.load(); }
	static void after_tile(void *p_data) {
		auto &s = *static_cast<StopControl *>(p_data);
		s.completed.fetch_add(1);
		if (s.expire) {
			s.now.store(s.deadline);
		} else {
			s.cancelled.store(true);
		}
	}
};

inline void stop_test(bool p_expire) {
	const Input input = make_input(163840, 8);
	BakeResult expected;
	D2_TILED_NEED(in_core(input, expected));
	for (bool during_work : { false, true }) {
		CAPTURE(during_work);
		Source source(input, true);
		StopControl stop;
		stop.expire = p_expire;
		stop.now.store(OS::get_singleton()->get_ticks_usec());
		stop.deadline = stop.now.load() + 5400ull * 1000000ull;
		TiledBakeTestHooks hooks;
		hooks.userdata = &stop;
		hooks.clock_usec = StopControl::clock;
		hooks.tile_completed = during_work ? StopControl::after_tile : nullptr;
		TiledBakeParams p = params(2);
		p.test_hooks = &hooks;
		p.limits.deadline_usec = stop.deadline;
		p.limits.cancel = &stop.cancelled;
		if (!during_work) {
			if (p_expire) {
				stop.now.store(stop.deadline);
			} else {
				stop.cancelled.store(true);
			}
		}
		BakeResult result = expected;
		TiledBakeReport report;
		String error;
		CHECK(TiledAutoTree::build(source, p, result, report, &error) == (p_expire ? ERR_TIMEOUT : ERR_SKIP));
		CHECK_FALSE(error.is_empty());
		no_output(result);
		if (during_work) {
			CHECK(stop.completed.load() > 0u);
		} else {
			CHECK(stop.completed.load() == 0u);
		}
		// Remove the forcing condition: proves the legal route still works and
		// that stopped workers/reservations do not poison the next tiled job.
		D2_TILED_NEED(tiled(source, input, params(2), result, report));
		same_content(expected, result);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] tiled deadline fails closed before and during work") {
	// Fails if deadline equality is accepted, checks only run at entry, status
	// collapses into generic failure, partial output escapes, or retry stays blocked.
	stop_test(true);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] tiled cancellation fails closed before and during work") {
	// Fails if cancellation is ignored after a tile, differs across workers,
	// returns the deadline/RAM status, publishes partial output, or prevents retry.
	stop_test(false);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] bounded histogram coarsening preserves in-core bytes") {
	const Input input = make_input(40960, 8, 12);
	Source source(input, true);
	BakeResult expected, actual;
	if (!in_core(input, expected)) {
		FAIL("D2-6 histogram reference bake failed");
		return;
	}
	TiledBakeTestHooks hooks;
	hooks.histogram_max_bins = 4;
	TiledBakeParams options = params(2);
	options.max_tile_splats = 16385;
	options.test_hooks = &hooks;
	TiledBakeReport report;
	if (!tiled(source, input, options, actual, report)) {
		FAIL("D2-6 coarsened histogram build failed");
		return;
	}
	// This checks the forcing hook's wiring as well as output identity: removing
	// the cap or silently retaining the fine histogram cannot make this green.
	CHECK(report.histogram_passes > 1u);
	CHECK(report.tiles_baked > 1u);
	CHECK(source.reads.load() > source.get_info().chunk_count);
	same_content(expected, actual);
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] bounded Morton rank cuts preserve coincident and finest-cell bytes") {
	uint32_t count = 9u * kMaxNodeSplats + 17u;
	bool coincident = true;
	SUBCASE("coincident multilevel index groups") {
		coincident = true;
	}
	SUBCASE("finest cell with nonidentical Morton keys and global-index ties") {
		count = 2u * kMaxNodeSplats + 3u;
		coincident = false;
	}
	Input input = make_input(count, 1);
	for (uint32_t i = 0; i < input.gaussians.size(); ++i) {
		input.gaussians[i].position = coincident ? Vector3(2, 2, 2) :
				Vector3(0.000001f + float(i % 13u) * 0.0000005f,
						0.000001f + float((i / 13u) % 11u) * 0.0000005f, 0.000001f);
	}
	BakeResult expected;
	if (!in_core(input, expected)) {
		FAIL("D2-6 index-cut reference bake failed");
		return;
	}
	for (uint32_t workers : { 1u, 4u }) {
		Source source(input, true);
		TiledBakeParams options = params(workers);
		options.max_tile_splats = 16385;
		BakeResult actual;
		TiledBakeReport report;
		if (!tiled(source, input, options, actual, report)) {
			FAIL("D2-6 bounded index-cut build failed");
			return;
		}
		CHECK(report.tiles_baked == (count + kMaxNodeSplats - 1u) / kMaxNodeSplats);
		bool indexed = false;
		for (const GaussianSplatHlodNode &node : actual.tree.nodes) {
			indexed = indexed || (node.flags & kNodeFlagSplitByIndex) != 0u;
		}
		CHECK(indexed);
		same_content(expected, actual);
	}
}

// #1741 lower limit, at the real leaf size. The region/DC refusal allows one distinct semantic region / DC encoding
// group per four splats of a node. The parent rule makes a node beside an overfull octant as small as a quarter leaf
// plus one splat: 4,097 at leaf 16,384, so 1,025 groups bake and 1,026 are refused, by both bakers, with a message
// that names the counts.
inline TiledBakeParams small_tiles() {
	TiledBakeParams p = params();
	p.max_tile_splats = kMaxNodeSplats + 1u; // the planner, not a tile's in-core bake, splits the beside cells
	return p;
}

inline Input region_limit_input(uint32_t p_groups) {
	Input input;
	uint32_t random = 0x17410001u;
	auto unit = [&]() { return float(next_random(random) & 0xffffu) / 65536.0f; };
	auto add = [&](float p_x0, uint32_t p_count, uint32_t p_groups_here) {
		for (uint32_t i = 0; i < p_count; ++i) {
			Gaussian g;
			// Inside the 16 m lattice cell [0, 16)^3: x in [p_x0 + 0.5, p_x0 + 7.5], y and z in [0.5, 7.5].
			const float x = unit(); // named: the order of evaluation of arguments is unspecified
			const float y = unit();
			const float z = unit();
			g.position = Vector3(p_x0 + 0.5f + 7.0f * x, 0.5f + 7.0f * y, 0.5f + 7.0f * z);
			g.scale = Vector3(0.03125f, 0.03125f, 0.03125f);
			g.rotation = Quaternion();
			g.opacity = 0.5f;
			g.sh_dc = Color(0.25f, 0.5f, 0.75f, 1.0f);
			g.semantic = gaussian_pack_semantic(uint16_t(p_groups_here > 1u ? 1u + i % p_groups_here : 0u), 0u);
			input.gaussians.push_back(g);
		}
	};
	add(0.0f, kMaxNodeSplats + 1u, 1u); // overfull octant [0, 8): one region
	add(8.0f, kMaxNodeSplats / 4u + 1u, p_groups); // the octant beside it [8, 16): a quarter leaf plus one
	return input;
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] the region/DC limit of a node beside an overfull octant (#1741)") {
	const uint32_t beside = kMaxNodeSplats / 4u + 1u; // 4,097
	const uint32_t target = (beside + 3u) / 4u; // 1,025: ceil(4,097 / 4)
	{
		const Input fits = region_limit_input(target);
		BakeResult baked;
		D2_TILED_NEED(in_core(fits, baked));
		// The fixture reaches the limit: an interior node over exactly the beside octant's splats, merged to its target
		// with one splat per group.
		bool found = false;
		for (const GaussianSplatHlodNode &node : baked.tree.nodes) {
			if (node.child_count == 0u) {
				continue;
			}
			uint64_t children = 0u;
			for (uint32_t c = 0; c < node.child_count; ++c) {
				const GaussianSplatHlodNode &child = baked.tree.nodes[node.first_child + c];
				children += child.child_count == 0u ? child.payload_count : 0u;
			}
			if (children == beside) {
				found = true;
				CHECK(node.payload_count == target);
			}
		}
		CHECK(found);
		for (const TiledBakeParams &tile_params : { params(), small_tiles() }) {
			CAPTURE(tile_params.max_tile_splats);
			const Source source(fits, false);
			BakeResult tiled_result;
			TiledBakeReport report;
			D2_TILED_NEED(tiled(source, fits, tile_params, tiled_result, report));
			same_content(baked, tiled_result);
		}
	}
	const Input over = region_limit_input(target + 1u);
	const String expected = vformat("hlod_region_encoding_merge_target_exceeded: the node's %d splats hold %d distinct "
			"semantic region / DC encoding groups, but its frozen reduction target allows at most %d.", beside, target + 1u, target);
	String error;
	Error code = OK;
	BakeResult refused;
	CHECK_FALSE(bake_world(over.view(), BakeParams(), refused, &error, &code));
	CHECK(code == ERR_INVALID_DATA);
	CAPTURE(error);
	CHECK(error.begins_with("HLOD node "));
	CHECK(error.contains(expected));
	CHECK(error.contains("at most one group per 4 splats"));
	for (const TiledBakeParams &tile_params : { params(), small_tiles() }) {
		CAPTURE(tile_params.max_tile_splats); // small tiles: the refusal comes from stitch_node, not a tile's bake
		const Source source(over, false);
		BakeResult tiled_refused;
		TiledBakeReport report;
		String tiled_error;
		CHECK(TiledAutoTree::build(source, tile_params, tiled_refused, report, &tiled_error) == ERR_INVALID_DATA);
		CAPTURE(tiled_error);
		CHECK(tiled_error.contains(expected));
	}
}

// #1741 structure of beside cells, which node_bound's derivation assumes (the bound itself is proven by that
// derivation, not by this test): every split has one overfull octant (octant 0, recursing) and seven octants beside
// it of a quarter leaf plus one splat each, spread over their octant so each becomes a beside interior. Three such
// levels sit above a last overfull cube. The old bound's premise, at most floor(N / (leaf_max + 1)) interiors per
// depth, fails here. Checked: beside interiors have only leaf children (so they are disjoint across all depths, at
// most floor(N / (leaf_max / 4 + 1))), and both bakers stay within node_bound on this input, also with tiles of
// leaf_max + 1 splats, so the planner splits the beside cells itself.
inline Input beside_structure_input() {
	Input input;
	uint32_t random = 0x17410002u;
	auto unit = [&]() { return float(next_random(random) & 0xffffu) / 65536.0f; };
	auto cube = [&](const Vector3 &p_min, float p_edge, uint32_t p_count) {
		for (uint32_t i = 0; i < p_count; ++i) {
			Gaussian g;
			const float x = unit();
			const float y = unit();
			const float z = unit();
			g.position = p_min + Vector3(x, y, z) * p_edge;
			g.scale = Vector3(0.001953125f, 0.001953125f, 0.001953125f);
			g.rotation = Quaternion();
			g.opacity = 0.5f;
			g.sh_dc = Color(0.25f, 0.5f, 0.75f, 1.0f);
			input.gaussians.push_back(g);
		}
	};
	float edge = 64.0f; // the lattice cell [0, 64)^3, then [0, 32)^3, [0, 16)^3; the last overfull cube is [0, 8)^3
	for (int level = 0; level < 3; ++level) {
		const float half = 0.5f * edge;
		for (uint32_t o = 1; o < 8u; ++o) {
			const Vector3 octant(o & 1u ? half : 0.0f, o & 2u ? half : 0.0f, o & 4u ? half : 0.0f);
			cube(octant + Vector3(0.03125f, 0.03125f, 0.03125f) * half, 0.9375f * half, kMaxNodeSplats / 4u + 1u);
		}
		edge = half;
	}
	cube(Vector3(0.25f, 0.25f, 0.25f), 7.5f, kMaxNodeSplats + 1u);
	return input;
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] beside cells over a quarter leaf hold only leaves, as the node bound assumes, in both bakers (#1741)") {
	const Input input = beside_structure_input();
	const uint32_t n = input.gaussians.size(); // 3 x 7 x 4,097 + 16,385 = 102,422
	BakeResult baked;
	D2_TILED_NEED(in_core(input, baked));
	const GaussianSplatHlodTree &tree = baked.tree;
	// Splats below each node (children follow their parent) and interiors per depth.
	LocalVector<uint64_t> below;
	LocalVector<uint32_t> depth;
	below.resize(tree.nodes.size());
	depth.resize(tree.nodes.size());
	depth[0] = 0u;
	for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
		for (uint32_t c = 0; c < tree.nodes[i].child_count; ++c) {
			depth[tree.nodes[i].first_child + c] = depth[i] + 1u;
		}
	}
	for (uint32_t i = tree.nodes.size(); i-- > 0u;) {
		const GaussianSplatHlodNode &node = tree.nodes[i];
		below[i] = node.child_count == 0u ? node.payload_count : 0u;
		for (uint32_t c = 0; c < node.child_count; ++c) {
			below[i] += below[node.first_child + c];
		}
	}
	CHECK(below[0] == n);
	LocalVector<uint32_t> per_depth;
	uint32_t beside_interiors = 0u;
	for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
		const GaussianSplatHlodNode &node = tree.nodes[i];
		if (node.child_count == 0u) {
			continue;
		}
		if (depth[i] >= per_depth.size()) {
			per_depth.resize(depth[i] + 1u);
		}
		++per_depth[depth[i]];
		if (below[i] <= kMaxNodeSplats) {
			++beside_interiors;
			CHECK(below[i] > kMaxNodeSplats / 4u);
			for (uint32_t c = 0; c < node.child_count; ++c) {
				CHECK(tree.nodes[node.first_child + c].child_count == 0u); // one level: only leaf children
			}
		}
	}
	uint32_t widest = 0u;
	for (uint32_t count : per_depth) {
		widest = MAX(widest, count);
	}
	CAPTURE(tree.nodes.size());
	CAPTURE(widest);
	CAPTURE(beside_interiors);
	CHECK(beside_interiors == 21u); // the case exists: every beside octant got its merged level
	CHECK(widest > n / (kMaxNodeSplats + 1u)); // the old premise fails at one depth
	CHECK(beside_interiors <= n / (kMaxNodeSplats / 4u + 1u)); // the new term holds
	CHECK(tree.nodes.size() <= tiled_bake::node_bound(n));
	MESSAGE("#1741 beside structure: ", n, " splats, ", tree.nodes.size(), " nodes, widest depth ", widest,
			" interiors, node_bound ", tiled_bake::node_bound(n));
	for (const TiledBakeParams &tile_params : { params(), small_tiles() }) {
		CAPTURE(tile_params.max_tile_splats);
		const Source source(input, false);
		BakeResult tiled_result;
		TiledBakeReport report;
		D2_TILED_NEED(tiled(source, input, tile_params, tiled_result, report));
		same_content(baked, tiled_result);
		CHECK(tiled_result.tree.nodes.size() <= tiled_bake::node_bound(n));
	}
}

// #1741 review: a compact prop beside dense ground. Its octant holds more than a quarter leaf, all in one sub-octant.
// A chain of beside nodes with one child each would shrink the 4:1 target per link (4,097 -> 1,025 -> 257 -> ... -> 1)
// until its two semantic regions were refused, and the whole world with them; before #1741 the prop was one leaf. The
// rule keeps it one leaf, in both bakers with the same bytes.
TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] a compact prop of 2 or 20 regions beside dense ground stays one leaf in both bakers (#1741)") {
	for (uint32_t regions : { 2u, 20u }) {
		CAPTURE(regions);
		Input input;
		uint32_t random = 0x17410003u;
		auto unit = [&]() { return float(next_random(random) & 0xffffu) / 65536.0f; };
		auto add = [&](const Vector3 &p_min, const Vector3 &p_size, uint32_t p_count, uint32_t p_regions) {
			for (uint32_t i = 0; i < p_count; ++i) {
				Gaussian g;
				const float x = unit();
				const float y = unit();
				const float z = unit();
				g.position = p_min + Vector3(x, y, z) * p_size;
				g.scale = Vector3(0.0078125f, 0.0078125f, 0.0078125f);
				g.rotation = Quaternion();
				g.opacity = 0.5f;
				g.sh_dc = Color(0.25f, 0.5f, 0.75f, 1.0f);
				g.semantic = gaussian_pack_semantic(uint16_t(p_regions > 1u ? 1u + i % p_regions : 0u), 0u);
				input.gaussians.push_back(g);
			}
		};
		// The lattice cell [0, 128)^3: dense ground in the octant [0, 64)^3, a 0.5 m prop of 6,000 splats with 2 or 20
		// regions in the octant beside it, [64, 128) x [0, 64) x [0, 64). No chain, so no target refuses either.
		add(Vector3(0.5f, 0.0f, 0.5f), Vector3(63.0f, 0.25f, 63.0f), 3u * kMaxNodeSplats, 1u);
		add(Vector3(80.3f, 0.5f, 20.3f), Vector3(0.5f, 0.5f, 0.5f), 6000u, regions);
		BakeResult baked;
		D2_TILED_NEED(in_core(input, baked));
		bool prop_leaf = false;
		for (const GaussianSplatHlodNode &node : baked.tree.nodes) {
			prop_leaf = prop_leaf || (node.child_count == 0u && node.payload_count == 6000u);
		}
		CHECK(prop_leaf);
		for (const TiledBakeParams &tile_params : { params(), small_tiles() }) {
			CAPTURE(tile_params.max_tile_splats);
			const Source source(input, false);
			BakeResult tiled_result;
			TiledBakeReport report;
			D2_TILED_NEED(tiled(source, input, tile_params, tiled_result, report));
			same_content(baked, tiled_result);
		}
	}
}

TEST_CASE("[GaussianSplatting][WorldIO][HLOD][D2] a fine sibling gets one proxy across tile boundaries (#1883)") {
	const CoverageScale interval{ 1.0, 1.0 };
	CHECK_FALSE(interval.fine(1023, 16.0));
	CHECK(interval.fine(1024, 16.0));
	CHECK(interval.fine(4096, 16.0));
	CHECK_FALSE(interval.fine(4097, 16.0));
	CHECK_FALSE(interval.fine(3969, 15.99));

	for (float unit : { 1.0f, 0.0625f }) {
		Input input;
		for (int side : { 63, 136 }) {
			const bool fine = side == 63;
			const float s = (fine ? 0.05f : 0.25f) * unit;
			for (int i = 0; i < side; ++i) {
				for (int j = 0; j < side; ++j) {
					Gaussian g;
					g.position = (fine ? Vector3(8.25f + i * 0.25f, 8.25f + j * 0.25f, 8.0f) :
							Vector3(33.0f + i * 30.0f / side, 1.0f + j * 30.0f / side, 8.0f)) * unit;
					g.scale = Vector3(s, s, s);
					g.rotation = Quaternion();
					g.opacity = 0.9f;
					input.gaussians.push_back(g);
				}
			}
		}
		BakeResult expected, baseline;
		BakeParams opt;
		String error;
		D2_TILED_NEED(bake_world(input.view(), opt, baseline, &error));
		D2_TILED_NEED(baseline.tree.nodes.size() > 1u);
		CHECK(baseline.tree.nodes[1].is_leaf());
		opt.interior.coverage_candidate = true;
		D2_TILED_NEED(bake_world(input.view(), opt, expected, &error));
		D2_TILED_NEED(expected.tree.nodes.size() > 1u);
		const auto &a = expected.tree.nodes[1];
		CHECK(a.height == 1u);
		CHECK(a.child_count == 4u);
		CHECK(a.payload_count <= (63u * 63u + 3u) / 4u);
		CHECK(expected.tree.bake_rule_version == kCoverageCandidateRule);
		Source source(input, true);
		for (int pass = 0; pass < 3; ++pass) {
			TiledBakeParams options = params(2);
			options.coverage_candidate = true;
			if (pass > 0) { options.max_tile_splats = 17000; }
			TiledBakeTestHooks hooks;
			if (pass == 2) {
				hooks.plan_count_bytes = 0;
				options.test_hooks = &hooks;
			}
			TiledBakeReport report;
			BakeResult actual;
			D2_TILED_NEED(TiledAutoTree::build(source, options, actual, report, &error) == OK);
			if (pass > 0) { CHECK(report.tiles_baked > 1u); }
			if (pass == 2 && unit < 1.0f) { CHECK(report.plan_cell_reads > 0u); }
			CHECK(actual.tree.bake_rule_version == kCoverageCandidateRule);
			same_content(expected, actual);
		}
	}
}

#undef D2_TILED_NEED

} // namespace TestHlodD2TiledBake
