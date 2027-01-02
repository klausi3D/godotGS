extern "C" int test_hlod_world_instances_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "gs_test_threaded_rendering_server.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_splat_world.h"
#include "../core/gs_project_settings.h"
#include "../nodes/sphere_effector_3d.h"
#include "../renderer/gpu_sorter.h"
#include "../renderer/gpu_sorting_config.h"
#include "../renderer/sorting_config.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/hlod_world_instances.h"
#include "../renderer/hlod_projection_indices.h"
#include "../renderer/hlod_objects_only.h"
#include "../renderer/hlod_route_exit.h"
#include "../renderer/gs_wind_bounds.h"
#include "../renderer/hlod_budget_classes.h"
#include "../renderer/hlod_pool_resize.h"
#include "core/config/project_settings.h"
#include "core/math/random_pcg.h"
#include "core/templates/hash_set.h"
#include "scene/3d/node_3d.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "scene/resources/3d/world_3d.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <memory>

// PR1b of "world + movable instances in one frame" (docs/architecture/adr-one-route-many-producers.md): the HLOD route
// draws the world (row 0) and the visible GaussianSplatNode3D instances (rows 1..N) in one draw list, one depth sort and
// one byte ledger, under the budget rule of ADR 4.5. CPU only: the director row builder and route predicate through the
// public director API, and the device-free bundle pieces of renderer/hlod_world_instances.h that the publisher runs.
namespace TestHlodWorldInstances {
using namespace gs_hlod_bundle;

#define GS_NEED(cond) \
	do { \
		if (!(cond)) { \
			FAIL("requirement failed: ", #cond); \
			return; \
		} \
	} while (0)

TEST_CASE("[GaussianSplatting][HLOD] automatic object detail charges per copy and restores the original level") {
	InstanceAsset assets[1];
	assets[0].detail_source = { 50000, 10, true };
	gs_object_detail::Budget budget;
	budget.rows = object_share_splats(500000, false);
	budget.atlas = 50000;
	CHECK(gs_object_detail::choose(assets, budget) == 1);
	assets[0].detail_source.copies = 11;
	CHECK(gs_object_detail::choose(assets, budget) == 2);
	assets[0].detail_source.copies = 30;
	CHECK(gs_object_detail::choose(assets, budget) == 4);
	assets[0].detail_source.copies = 10;
	CHECK(gs_object_detail::choose(assets, budget) == 1);
	budget.rows = object_share_splats(500000, true, 1);
	CHECK(gs_object_detail::choose(assets, budget) == 2);
	budget.atlas = 24999;
	CHECK(gs_object_detail::choose(assets, budget) == 4);
	CHECK(gs_object_detail::choose(assets, {}) == 1);
}

TEST_CASE("[GaussianSplatting][HLOD] automatic object detail protects fixed objects and short chunks") {
	InstanceAsset assets[2];
	assets[0].detail_source = { 65537, 2, true };
	assets[1].detail_source = { 100, 1, false };
	gs_object_detail::Budget budget;
	budget.rows = 2 * 32769 + 100;
	CHECK(gs_object_detail::choose(assets, budget) == 2);
	--budget.rows;
	CHECK(gs_object_detail::choose(assets, budget) == 4);
	budget.rows = 104;
	CHECK(gs_object_detail::choose(assets, budget) == 65536);
	budget.rows = 103;
	CHECK(gs_object_detail::choose(assets, budget) == 1); // No complete level fits. Ordinary refusal applies.
	budget.rows = UINT64_MAX;
	budget.atlas = 101;
	CHECK(gs_object_detail::choose(assets, budget) == 1);
	budget.atlas = 102;
	CHECK(gs_object_detail::choose(assets, budget) == 65536);
}

TEST_CASE("[GaussianSplatting][HLOD] automatic object detail preserves both ends, semantics and higher SH") {
	LocalVector<Gaussian> points;
	LocalVector<Vector3> sh;
	for (int i = 0; i < 4; ++i) {
		Gaussian g;
		g.position = Vector3(i < 2 ? -1 : 1, 0, 0);
		g.scale = Vector3(0.01, 0.01, 0.01);
		g.opacity = 0.5f;
		g.semantic = gaussian_pack_semantic(i < 2 ? 1 : 2, 0);
		points.push_back(g);
		sh.push_back(g.position);
	}
	const AABB bounds(Vector3(-2, -1, -1), Vector3(4, 2, 2));
	CHECK(gs_object_detail::reduce(points, sh, 2, bounds, 2) == ERR_INVALID_DATA);
	CHECK(gs_object_detail::reduce(points, sh, 1, bounds, 4) == ERR_INVALID_DATA); // Two labels cannot merge to one.
	GS_NEED(points.size() == 4 && sh.size() == 4);
	GS_NEED(gs_object_detail::reduce(points, sh, 1, bounds, 2) == OK);
	GS_NEED(points.size() == 2 && sh.size() == 2);
	CHECK(points[0].position.x * points[1].position.x < 0);
	for (uint32_t i = 0; i < 2; ++i) {
		CHECK(gaussian_semantic_region(points[i].semantic) == (points[i].position.x < 0 ? 1 : 2));
		CHECK(sh[i].is_equal_approx(points[i].position));
	}
}

// A ball of 1 m with p_far splats on a sphere of p_reach around it, in random order.
static LocalVector<Gaussian> ball_with_strays(uint32_t p_count, uint32_t p_far, float p_reach) {
	RandomPCG random(7);
	LocalVector<Gaussian> points;
	for (uint32_t i = 0; i < p_count; ++i) {
		Vector3 direction;
		do { direction = Vector3(random.randf() * 2 - 1, random.randf() * 2 - 1, random.randf() * 2 - 1); } while (direction.length_squared() > 1 || direction.length_squared() < 0.01);
		Gaussian g;
		g.position = direction.normalized() * (i < p_far ? p_reach : 1.0f);
		g.scale = Vector3(0.006, 0.006, 0.006);
		g.opacity = 0.9f;
		points.push_back(g);
	}
	return points;
}

static AABB bounds_of_points(const LocalVector<Gaussian> &p_points) {
	AABB bounds(p_points[0].position, Vector3());
	for (const Gaussian &g : p_points) { bounds.expand_to(g.position); }
	return bounds;
}

// #2046: one splat far away stretches the box of a chunk. The cells follow the splats, not the box, so the chunk keeps about
// as many as it may have. This checks the number alone. One cell size serves the whole chunk, so where wide surroundings hold
// half of the splats (25,000 at 40 m) they use up the number: the ball in the middle keeps a few
// hundred of its 25,000. That is a known limit.
// Mutation: start the cells at a share of the box and only let them grow. Red: 470 of 25,000 at 50 m.
TEST_CASE("[GaussianSplatting][HLOD] automatic object detail keeps about as many splats as allowed when some lie far away") {
	struct Case { uint32_t count, far; float reach; };
	for (const Case &c : { Case{ 50000, 0, 1 }, Case{ 50000, 5, 10 }, Case{ 50000, 5, 50 }, Case{ 50000, 5, 100 }, Case{ 50000, 1, 10000 }, Case{ 50000, 25000, 40 }, Case{ 65536, 5, 100 } }) {
		for (uint32_t divisor : { 2u, 8u, 64u }) {
			LocalVector<Gaussian> points = ball_with_strays(c.count, c.far, c.reach);
			LocalVector<Vector3> sh;
			const uint32_t goal = gs_object_detail::target(c.count, divisor);
			GS_NEED(gs_object_detail::reduce(points, sh, 0, bounds_of_points(points), divisor) == OK);
			CHECK_MESSAGE(points.size() <= goal, c.count, " splats, ", c.far, " at ", c.reach, " m, divisor ", divisor, ": ", points.size(), " of ", goal);
			CHECK_MESSAGE(points.size() >= goal * 4 / 5, c.count, " splats, ", c.far, " at ", c.reach, " m, divisor ", divisor, ": ", points.size(), " of ", goal);
		}
	}
	// So far away that the finest grid of the merge (2^21 cells along an axis) is coarser than asked for: fewer splats, no refusal.
	LocalVector<Gaussian> points = ball_with_strays(50000, 1, 1.0e7f);
	LocalVector<Vector3> sh;
	GS_NEED(gs_object_detail::reduce(points, sh, 0, bounds_of_points(points), 2) == OK);
	CHECK(points.size() > 1);
	CHECK(points.size() <= 25000);
}

// Mutation: order positions that are not finite too. Red: the order is not the one of the file.
TEST_CASE("[GaussianSplatting][HLOD] automatic object detail splits an object of several chunks by place, but not with a position that is not finite") {
	static constexpr uint32_t COUNT = gs_chunk::CHUNK_SIZE * 2 + 1000;
	Vector<Vector3> positions;
	positions.resize(COUNT);
	for (uint32_t i = 0; i < COUNT; ++i) { positions.write[i] = Vector3(float((uint64_t(i) * 48271) % COUNT), 0, 0); }
	Vector<uint32_t> order;
	GS_NEED(gs_object_detail::order_by_place(positions, order));
	GS_NEED(uint32_t(order.size()) == COUNT);
	LocalVector<uint8_t> seen;
	seen.resize(COUNT);
	for (uint8_t &s : seen) { s = 0; }
	uint32_t misplaced = 0;
	for (uint32_t i = 0; i < COUNT; ++i) {
		++seen[order[i]];
		misplaced += uint32_t(uint32_t(positions[order[i]].x) / gs_chunk::CHUNK_SIZE != i / gs_chunk::CHUNK_SIZE);
	}
	CHECK(misplaced == 0);
	uint32_t once = 0;
	for (uint8_t s : seen) { once += uint32_t(s == 1); }
	CHECK(once == COUNT);
	for (float bad : { float(NAN), float(INFINITY) }) {
		positions.write[70000].x = bad;
		GS_NEED(gs_object_detail::order_by_place(positions, order));
		uint32_t moved = 0;
		for (uint32_t i = 0; i < COUNT; ++i) { moved += uint32_t(order[i] != i); }
		CHECK(moved == 0);
	}
}

TEST_CASE("[GaussianSplatting][HLOD] automatic object detail cannot reuse another level at the same revision") {
	InstanceRegion old;
	InstanceAsset asset;
	asset.asset_id = 11;
	asset.data_id = 42;
	asset.detail_source = { 4, 1, true };
	asset.splat_count = 2;
	old.assets.push_back(asset);
	old.detail_divisor = 2;
	InstanceRegion candidate = old;
	LocalVector<uint64_t> held;
	CHECK(can_reuse_instance_region(old, candidate, held));
	candidate.detail_divisor = 1;
	CHECK_FALSE(can_reuse_instance_region(old, candidate, held));
	candidate.detail_divisor = 2;
	candidate.assets[0].detail_source.eligible = false;
	CHECK_FALSE(can_reuse_instance_region(old, candidate, held));
}

// #2048: the atlas serves other rows only with the same splats at the same level. The ID of an asset alone says nothing.
// Mutations: compare the ID alone; leave out the level; count unused objects as needed. Each is red here.
TEST_CASE("[GaussianSplatting][HLOD] an atlas is kept only for the same content at the same level, and unused objects have a limit") {
	InstanceRegion packed;
	for (uint64_t id : { 11, 12 }) {
		InstanceAsset asset;
		asset.asset_id = id;
		asset.data_id = id + 30;
		asset.data_revision = 5;
		asset.detail_source = { 400, id == 11 ? 1u : 0u, true };
		asset.splat_count = 400;
		packed.assets.push_back(asset);
	}
	packed.unused_assets = 1;
	packed.unused_records = 400;
	InstanceRegion needed;
	needed.assets.push_back(packed.assets[1]);
	CHECK(region_holds(packed, needed));
	needed.assets[0].data_revision = 6; // Edited while hidden.
	CHECK_FALSE(region_holds(packed, needed));
	needed.assets[0].data_revision = 5;
	needed.assets[0].data_id = 99; // Loaded again.
	CHECK_FALSE(region_holds(packed, needed));
	needed.assets[0].data_id = 42;
	needed.assets[0].detail_source.eligible = false;
	CHECK_FALSE(region_holds(packed, needed));
	needed.assets[0].detail_source.eligible = true;
	needed.detail_divisor = 2;
	CHECK_FALSE(region_holds(packed, needed));
	needed.detail_divisor = 1;
	needed.assets[0].asset_id = 13; // Never packed.
	CHECK_FALSE(region_holds(packed, needed));

	CHECK(unused_assets_may_stay(packed, 100, 400 * 100 * UNUSED_ASSETS_SHARE));
	CHECK_FALSE(unused_assets_may_stay(packed, 100, 400 * 100 * UNUSED_ASSETS_SHARE - 8));

	// What of it is the same is taken over, whatever else the rows ask for.
	needed.assets.push_back(packed.assets[1]);
	CHECK(count_held(packed, needed) == 1);
	needed.detail_divisor = 2;
	CHECK(count_held(packed, needed) == 0);

	// A gap between two objects counts as unused, and the next object goes into the first one that holds it.
	InstanceRegion gaps = packed;
	gaps.assets[0].first_record = 100;
	gaps.assets[1].first_record = 700;
	gaps.records = 1100;
	Rows rows;
	rows.asset_ids.push_back(WORLD_ASSET_ID);
	rows.asset_ids.push_back(11);
	CHECK(tally_rows(rows, gaps));
	CHECK(gaps.unused_records == 700);
	CHECK(gaps.unused_assets == 1);
	LocalVector<RegionSpan> taken;
	taken.push_back({ 700, 400 }); // Not in order.
	taken.push_back({ 100, 400 });
	CHECK(find_free_place(taken, 100, 1100) == 0);
	CHECK(find_free_place(taken, 101, 1100) == 500);
	CHECK(find_free_place(taken, 200, 1100) == 500);
	CHECK(find_free_place(taken, 201, 1100) == UINT64_MAX);
	CHECK(find_free_place(taken, 201, 1301) == 1100);
	CHECK(find_free_place(taken, 0, 1100) == 0);

	// A changed object in the rows of now may still reuse the tables beside an unused one, but not in its place.
	InstanceRegion candidate = packed;
	candidate.assets.resize(1);
	LocalVector<uint64_t> held;
	CHECK(can_reuse_instance_region(packed, candidate, held));
	candidate.assets[0] = packed.assets[1];
	CHECK_FALSE(can_reuse_instance_region(packed, candidate, held));

	// An unused object takes no place in the next atlas.
	gs_object_detail::Budget budget;
	budget.rows = 400;
	budget.atlas = 400;
	CHECK(gs_object_detail::choose(packed.assets, budget) == 1);
	packed.assets[1].detail_source.copies = 1;
	CHECK(gs_object_detail::choose(packed.assets, budget) == 2);
}

TEST_CASE("[GaussianSplatting][HLOD] a pool is priced again only for a real step of free room") {
	using gs_hlod_budget::pool_room_grew;
	static constexpr uint64_t G = 1000;
	const uint64_t step = G / 100u * gs_hlod_budget::MARGIN_PERCENT;
	CHECK(pool_room_grew(100 + step, 100, G));
	CHECK_FALSE(pool_room_grew(100 + step - 1, 100, G)); // A small swing.
	CHECK_FALSE(pool_room_grew(100, 100, G)); // The same room, frame after frame.
	CHECK_FALSE(pool_room_grew(0, 100, G)); // Less room.
	CHECK_FALSE(pool_room_grew(G, UINT64_MAX, G)); // Not settled yet.
	CHECK_FALSE(pool_room_grew(0, 0, 0));
}

// The one decision about a drawing pool: limit 1000, a page of the coarsest cut costs its bytes, the drawing pool holds 400.
TEST_CASE("[GaussianSplatting][HLOD] what becomes of the drawing pool: full, coarsest, wait or release first") {
	using gs_hlod_budget::PoolChange;
	using gs_hlod_budget::PoolChoice;
	struct Row {
		const char *name;
		uint64_t beside, later, wanted, coarsest, coarsest_bytes, used, retiring;
		bool lowered;
		PoolChoice expected;
	};
	static const Row rows[] = {
		{ "room for the whole pool", 40, 40, 20, 1, 10, 500, 0, false, PoolChoice::FULL },
		{ "a smaller one that holds what is loaded", 20, 40, 20, 1, 10, 900, 0, false, PoolChoice::FULL },
		{ "one that would lose detail", 10, 40, 20, 1, 10, 900, 0, false, PoolChoice::COARSEST },
		{ "one that loses detail, but nothing larger ever fits", 10, 10, 20, 1, 10, 900, 0, false, PoolChoice::FULL },
		{ "no room for the coarsest, a small one still draws", 2, 40, 20, 2, 200, 900, 0, false, PoolChoice::FULL },
		{ "nothing fits beside: release first", 0, 40, 20, 2, 200, 900, 0, false, PoolChoice::RELEASE_FIRST },
		{ "the same while bytes retire", 0, 40, 20, 2, 200, 900, 100, false, PoolChoice::WAIT },
		{ "nothing fits, not even after a release", 0, 1, 20, 2, 200, 900, 0, false, PoolChoice::WAIT },
		{ "nothing fits at all", 0, 0, 20, 2, 200, 900, 0, false, PoolChoice::WAIT },
		{ "lowered budget, within the margin", 0, 40, 20, 1, 50, 1200, 0, true, PoolChoice::COARSEST },
		{ "over the limit without a lowered budget", 0, 40, 20, 1, 50, 1200, 0, false, PoolChoice::RELEASE_FIRST },
		{ "lowered budget, over the margin", 0, 40, 20, 2, 51, 1200, 0, true, PoolChoice::RELEASE_FIRST },
		{ "lowered budget, one at a time", 0, 40, 20, 1, 50, 1200, 10, true, PoolChoice::WAIT },
		{ "lowered budget that not even the coarsest fits", 0, 0, 20, 1, 50, 1200, 0, true, PoolChoice::WAIT },
		{ "an edited world: the view's few nodes fit", 0, 12, 10, 4, 80, 900, 0, false, PoolChoice::COARSEST },
		{ "zero pages are no pool", 0, 0, 0, 0, 0, 900, 0, false, PoolChoice::WAIT },
	};
	for (const Row &row : rows) {
		PoolChange change;
		change.beside_pages = row.beside;
		change.later_pages = row.later;
		change.wanted_pages = row.wanted;
		change.coarsest_pages = row.coarsest;
		change.coarsest_bytes = row.coarsest_bytes;
		change.drawing_bytes = 400;
		change.used_bytes = row.used;
		change.retiring_bytes = row.retiring;
		change.limit = 1000;
		change.budget_lowered = row.lowered;
		CHECK_MESSAGE(int(gs_hlod_budget::choose_pool(change)) == int(row.expected), row.name);
		// A release is never chosen for a pool that would not fit afterwards, nor while waiting may help.
		if (gs_hlod_budget::choose_pool(change) == PoolChoice::RELEASE_FIRST) {
			CHECK_MESSAGE((change.later_pages >= change.coarsest_pages && change.retiring_bytes == 0), row.name);
		}
	}
	PoolChange already; // The drawing pool is the coarsest one already: another beside it would not shrink anything.
	already.later_pages = 40;
	already.coarsest_pages = 1;
	already.coarsest_bytes = already.drawing_bytes = 40;
	already.used_bytes = 1200;
	already.limit = 1000;
	already.budget_lowered = true;
	CHECK(int(gs_hlod_budget::choose_pool(already)) == int(PoolChoice::RELEASE_FIRST));
}

TEST_CASE("[GaussianSplatting][HLOD] streamed resize requires a complete texture measurement of this target") {
	using namespace gs_hlod_budget;
	ViewTextureCosts costs;
	const ViewTextureLayout key{ 11, Vector2i(640, 360), RD::DATA_FORMAT_R8G8B8A8_UNORM, RD::DATA_FORMAT_R16G16B16A16_SFLOAT };
	const uint64_t grid = 5898240u, scratch = 1966080u;
	costs.record(key, grid, 0);
	costs.record(key, 0, scratch);
	CHECK(costs.outstanding(key, false) == 0u);
	costs.record(key, grid, scratch);
	CHECK(costs.outstanding(key, false) == grid + scratch);
	CHECK(costs.outstanding(key, true) == grid);
	for (int changed = 0; changed < 6; ++changed) {
		ViewTextureLayout other = key;
		switch (changed) {
			case 0: other.device++; break;
			case 1: other.extent = Vector2i(360, 640); break; // Same pixel count.
			case 2: other.output = RD::DATA_FORMAT_R16G16B16A16_SFLOAT; break;
			case 3: other.destination = RD::DATA_FORMAT_R8G8B8A8_UNORM; break;
			case 4: other.resolve = true; break;
			case 5: other.discardable = true; break;
		}
		CHECK(costs.outstanding(other, false) == 0u);
	}
	costs.record(key, grid + 65536u, scratch / 2);
	CHECK(costs.outstanding(key, false) == grid + 65536u + scratch);
	costs.record(key, UINT64_MAX, scratch);
	CHECK(costs.outstanding(key, false) == UINT64_MAX);
}

TEST_CASE("[GaussianSplatting][HLOD] stream claims charge only the shared atlas and preserve an exact whole fit") {
	using namespace gs_hlod_budget;
	ClassInputs in;
	in.g = 128u * MIB;
	in.cpu_view_bytes = 4096u;
	const auto classes = budget_classes(in);
	const uint64_t claims = 8192u;
	REQUIRE(classes.w > claims);
	if (classes.w <= claims) { return; }
	WorldInputs world;
	world.stream_min_world_bytes = classes.w - claims;
	world.whole_world_bytes = claims;
	const auto admit = [&]() { return admit_with_page_claims(classes, world, WorldAdmission::UNKNOWN, claims); };
	CHECK(admit().kind == WorldAdmission::WHOLE);
	CHECK(admit().classes.inputs.cpu_view_bytes == in.cpu_view_bytes);
	++world.whole_world_bytes;
	const auto streamed = admit();
	CHECK(streamed.kind == WorldAdmission::STREAM);
	CHECK(streamed.classes.inputs.cpu_view_bytes == in.cpu_view_bytes + claims);
	CHECK(streamed.classes.w == world.stream_min_world_bytes);
	CHECK(streamed.classes.f == classes.f + claims);
	++world.stream_min_world_bytes;
	CHECK(admit().kind == WorldAdmission::REFUSED);
	CHECK(admit().refusal == WorldRefusal::COARSEST_CUT_EXCEEDS_WORLD_CLASS);
	const auto over = admit_with_page_claims(classes, world, WorldAdmission::UNKNOWN, classes.w + 1u);
	CHECK(over.kind == WorldAdmission::REFUSED);
	CHECK(over.refusal == WorldRefusal::FRAME_EXCEEDS_BUDGET);
	CHECK(stream_claim_bound(1024u * 176u * 6u - 1u, 176u, 1024u) == 5u);
	CHECK(stream_claim_bound(1024u * 88u * 6u, 88u, 1024u) == 6u);
	CHECK(stream_claim_bound(UINT64_MAX, 1u, 1u) == UINT32_MAX);
	CHECK(stream_claim_bound(in.g, 0u, 1024u) == UINT32_MAX);
	CHECK(stream_claim_bound(in.g, 88u, 0u) == UINT32_MAX);
}

TEST_CASE("[GaussianSplatting][HLOD] a funded world refinement advances without growing shared storage") {
	// A world step rejected by the logical limit fits next to the 32 visible
	// objects. Neither the physical allocation nor R_F needs to grow.
	constexpr uint32_t seed = 1u << 20;
	constexpr uint32_t prior = 2378468u;
	constexpr double demand = 1908788.5;
	constexpr double objects = 59841.5;
	const uint32_t world = world_demand_overlap_records(demand, 0.0);
	const uint32_t total = world_demand_overlap_records(demand, objects);
	CHECK(world == 2385987u);
	CHECK(total == 2445829u);
	CHECK(double(prior) * gs_hlod_runtime::kRecordAdmissionFactor < demand);
	auto share = [&](uint32_t physical, uint32_t admitted, uint32_t target) {
		OverlapWorldNeed need{ prior, physical };
		recognize_funded_world_demand(need, demand, objects, physical, admitted, target);
		CHECK(need.storage_records == physical);
		return need.world_records;
	};
	CHECK(share(total, total, 0u) == world);
	CHECK(share(total - 1u, total, 0u) == prior);
	CHECK(share(total, total - 1u, 0u) == prior);
	CHECK(share(total, total, world - 1u) == prior);
	CHECK(share(total, total, world) == world);
	CHECK(share(total, total, world + 1u) == world);
	OverlapWorldNeed need{ prior, total };
	recognize_funded_world_demand(need, demand, objects, total + 1u, total, 0u);
	CHECK(need.world_records == prior); // Stale tracked capacity.
	for (double current : { objects, objects, objects, 0.0, 1000.25, 0.0, objects }) {
		recognize_funded_world_demand(need, demand, current, total, total, 0u);
		CHECK(world_overlap_need(need, total, seed) == world);
		const uint32_t limit = gs_hlod_budget::current_world_share(seed, total, total, need.world_records,
				world_plus_objects_overlap_growth(0u, current));
		CHECK(double(limit) * gs_hlod_runtime::kRecordAdmissionFactor >= demand);
		CHECK(world_plus_objects_overlap_records(need.world_records, current) <= total);
	}
	OverlapWorldNeed huge{ prior, UINT32_MAX };
	recognize_funded_world_demand(huge, double(UINT32_MAX), 0.0, UINT32_MAX, UINT32_MAX, 0u);
	recognize_funded_world_demand(huge, demand, double(UINT32_MAX), UINT32_MAX, UINT32_MAX, 0u);
	CHECK(huge.world_records == prior);
}

TEST_CASE("[GaussianSplatting][HLOD] packed projection indices include repeated object rows") {
	InstanceRegion region;
	CHECK(packed_projection_indices_fit(65535, 262144, region)); // World only.
	CHECK_FALSE(packed_projection_indices_fit(65536, 100, region));
	region.records = 65535;
	region.row_splats = 2u * 65535;
	CHECK_FALSE(packed_projection_indices_fit(65535, 131070, region));
	CHECK(packed_projection_indices_fit(65535, 65535, region)); // Draw cap.
	region.records = 30000;
	region.row_splats = 60000;
	CHECK(packed_projection_indices_fit(35535, 131072, region));
	CHECK_FALSE(packed_projection_indices_fit(35536, 131072, region));
	region.row_splats = UINT64_MAX;
	CHECK_FALSE(packed_projection_indices_fit(35535, 131072, region));
}

TEST_CASE("[GaussianSplatting][HLOD] standalone scratch covers every row without spending the future reserve") {
	const uint32_t capacity = splat_reserve(220000u, 500000u);
	CHECK(capacity == 500000u);
	CHECK(draw_splat_bound(capacity, true, 220000u) == 220000u);
	// Two instances of the same asset can both draw.
	CHECK(draw_splat_bound(capacity, true, 2u * 220000u) == 440000u);
	CHECK(draw_splat_bound(capacity, true, 3u * 220000u) == capacity);
	CHECK(draw_splat_bound(capacity, true, uint64_t(UINT32_MAX) + 1u) == capacity);
	CHECK(draw_splat_bound(capacity, false, 220000u) == capacity);
	CHECK(draw_splat_bound(capacity, true, 0u) == capacity);
	CHECK(draw_splat_bound(0u, true, 1u) == 0u);
}

TEST_CASE("[GaussianSplatting][HLOD] the first sorter of objects without a world does not follow the splat limit (#2045)") {
	CHECK(first_sort_capacity(4000000, 0) == FIRST_OBJECT_SORT_SPLATS);
	CHECK(first_sort_capacity(200000, 0) == 200000u); // Never above the limit.
	CHECK(first_sort_capacity(0, 0) == 0u);
	CHECK(first_sort_capacity(4000000, 1000000) == 4000000u); // A world starts with max_splats.
	// What the bundles of a growing scene ask for: few steps, never above the limit.
	uint32_t held = FIRST_OBJECT_SORT_SPLATS, steps = 0;
	for (uint64_t splats = 50000; splats <= 5000000; splats += 50000) {
		const uint64_t need = MIN(splats, uint64_t(4000000));
		const uint32_t capacity = route_splat_reserve(need, 4000000u, false);
		CHECK(capacity >= need);
		CHECK(capacity <= 4000000u);
		if (capacity > held) {
			held = capacity;
			++steps;
		}
	}
	CHECK(steps == 3);
	// A scene the first sorter holds asks for no other one. Beside a world nothing changes.
	CHECK(route_splat_reserve(220000u, 4000000u, false) == FIRST_OBJECT_SORT_SPLATS);
	CHECK(route_splat_reserve(500000u, 4000000u, false) == FIRST_OBJECT_SORT_SPLATS);
	CHECK(route_splat_reserve(50000u, 4000000u, false) == 65536u);
	CHECK(route_splat_reserve(1200u, 1000u, false) == 1200u);
	CHECK(route_splat_reserve(220000u, 4000000u, true) == splat_reserve(220000u, 4000000u));
}

TEST_CASE("[GaussianSplatting][HLOD] first standalone object overlap uses only funded slack (#1227)") {
	// First view of test_flat_splat_projection.gd: both halves in one asset,
	// bounds expanded by three sigma. EMIT measured 124776 records.
	InstanceAsset asset;
	asset.splat_count = 2u * 156u * 160u;
	asset.footprint = double(asset.splat_count) * 36.0 * 0.01 * 0.01;
	asset.bounds_radius = Vector3(1.456f, 0.650f, 0.000006f).length();
	Projection projection;
	projection.set_perspective(48.0f, 640.0f / 384.0f, 0.1f, 100.0f);
	Plane planes[6];
	for (int i = 0; i < 6; ++i) { planes[i] = projection.get_projection_plane(Projection::Planes(i)); }
	double importance = 0.0, demand = 0.0;
	GS_NEED(object_view_demand(asset, Vector3(0, 0, -3.2f), 1.0f, planes, true, Vector3(),
			double(projection.columns[1][1]) * 192.0, 256.0, importance, demand));
	const uint32_t exact = world_plus_objects_overlap_records(0u, demand);
	const uint32_t padded = world_plus_objects_overlap_growth(0u, demand);
	CHECK(exact == 105727u);
	CHECK(padded == 158590u);
	CHECK(exact < 124776u);

	gs_hlod_objects_only::FirstOverlap first;
	const auto funded = [&](uint32_t p_records) { return p_records <= padded; };
	CHECK(first.offer(exact, padded, funded) == exact);
	first.objects_only = true;
	CHECK(first.offer(exact, padded, funded) == padded);
	CHECK(first.offer(exact, padded, funded) >= 124776u);
	CHECK(first.offer(exact, padded, [&](uint32_t p_records) { return p_records < padded; }) == exact);
	// The billed sorter can fit before grid provisioning while leaving the
	// view permanently short. Price its pixels, grid buffers and the remaining
	// mandatory work first, including a resize from a smaller prebuilt grid.
	const gs_hlod_budget::OverlapSort sort;
	const uint64_t exact_bytes = gs_hlod_budget::overlap_storage_bytes(exact, sort);
	const uint64_t padded_bytes = gs_hlod_budget::overlap_storage_bytes(padded, sort);
	const auto grid_buffers = [](uint32_t p_tiles) { return p_tiles * 16u + (p_tiles / 256u + 1u) * 8u + 64u; };
	const uint64_t full_grid = 1920u * 1080u * gs_hlod_budget::VIEW_BYTES_PER_PIXEL_ESTIMATE + grid_buffers(120u * 68u);
	for (uint64_t old_buffers : { 0u, grid_buffers(80u * 45u) }) {
		const uint64_t mandatory = old_buffers + 1024u * 1024u + 4096u;
		const auto offer = [&](uint64_t p_room) {
			return first.offer(exact, padded, [&](uint32_t p_records) {
				return first.fits(p_room, full_grid, mandatory, gs_hlod_budget::overlap_storage_bytes(p_records, sort));
			});
		};
		const uint64_t tight = full_grid + mandatory + exact_bytes;
		CHECK(padded_bytes < tight);
		CHECK(first.fits(tight, full_grid, mandatory, exact_bytes));
		CHECK(offer(tight) == exact);
		CHECK(offer(full_grid + mandatory + padded_bytes - 1u) == exact);
		CHECK(offer(full_grid + mandatory + padded_bytes) == padded);
		CHECK(offer(0u) == exact);
	}
	for (auto flag : { &first.world_submitted, &first.world_omitted, &first.handoff }) {
		*flag = true;
		CHECK(first.offer(exact, padded, funded) == exact);
		*flag = false;
	}
	first.retiring_bytes = 1;
	CHECK(first.offer(exact, padded, funded) == exact);
}

TEST_CASE("[GaussianSplatting][HLOD] only unused first-object slack returns after two distinct counts from its original view") {
	using Return = gs_hlod_objects_only::FirstOverlapReturn;
	constexpr uint32_t exact = 408673, padded = 613009, measured = 293000;
	Return::Owner owner;
	owner.device = 1;
	owner.keys = 2;
	owner.bundle = 3;
	owner.rows = 4;
	owner.buffers = 5;
	owner.target = 6;
	owner.extent = Vector2i(640, 384);
	owner.tile_size = 16;
	owner.instance = 7;
	owner.splats = 50000;
	owner.splat_cap = 65536;
	CHECK(Return::single_static_object(2, 1, false, false));
	CHECK_FALSE(Return::single_static_object(3, 1, false, false));
	CHECK_FALSE(Return::single_static_object(3, 2, false, false));
	CHECK_FALSE(Return::single_static_object(2, 0, false, false));
	CHECK_FALSE(Return::single_static_object(2, 1, true, false));
	CHECK_FALSE(Return::single_static_object(2, 1, false, true));
	Return first;
	auto partial = owner;
	partial.splat_cap = owner.splats - 1u;
	first.start(partial, exact, padded, padded, 10);
	CHECK(first.exact == 0u);
	first.start(owner, exact, padded, exact, 10); // Allocator took the exact fallback.
	CHECK(first.exact == 0u);
	first.start(owner, exact, padded, padded, 10);
	CHECK_FALSE(first.ready(owner, padded, exact, 11, 10, 0, 0));
	CHECK_FALSE(first.ready(owner, padded, exact, 12, 0, 10, measured));
	CHECK_FALSE(first.ready(owner, padded, exact, 13, 12, 10, measured));
	REQUIRE(first.exact == exact);

	Return second = first;
	CHECK(second.ready(owner, padded, exact, 14, 0, 12, measured));
	CHECK(second.exact == exact);
	const gs_hlod_budget::OverlapSort sort;
	const uint64_t replacement = gs_hlod_budget::overlap_storage_bytes(exact, sort);
	const uint64_t mandatory = 65536u;
	CHECK_FALSE(gs_hlod_objects_only::FirstOverlap::fits(replacement + mandatory - 1u, 0, mandatory, replacement));
	CHECK(gs_hlod_objects_only::FirstOverlap::fits(replacement + mandatory, 0, mandatory, replacement));

	for (uint32_t peak : { 0u, exact, exact + 1u, padded }) {
		Return changed = first;
		CHECK_FALSE(changed.ready(owner, padded, exact, 14, 0, 12, peak));
		CHECK_FALSE(changed.ready(owner, padded, exact, 15, 0, 14, measured));
	}
	Return flat;
	flat.start(owner, 105727u, 158590u, 158590u, 10);
	CHECK_FALSE(flat.ready(owner, 158590u, 105727u, 11, 0, 10, 124776u));
	CHECK(flat.exact == 0u); // A later small sample cannot erase that peak.
	for (auto field : { &Return::Owner::device, &Return::Owner::keys, &Return::Owner::bundle, &Return::Owner::rows,
				 &Return::Owner::buffers, &Return::Owner::target, &Return::Owner::instance, &Return::Owner::splats, &Return::Owner::splat_cap }) {
		Return changed = first;
		auto other = owner;
		++(other.*field);
		CHECK_FALSE(changed.ready(other, padded, exact, 14, 0, 12, measured));
		CHECK(changed.exact == 0u);
	}
	for (uint64_t stale : { 0u, 10u, 13u }) {
		Return changed = first;
		CHECK_FALSE(changed.ready(owner, padded, exact, 14, 0, stale, measured));
		CHECK(changed.exact == 0u);
	}
	second = first;
	CHECK_FALSE(second.ready(partial, padded, exact, 14, 12, 10, measured));
	CHECK_FALSE(second.ready(owner, padded, exact, 15, 0, 12, measured)); // Restoring the cap cannot restore the evidence.
	auto moved = owner;
	moved.placement.origin.x += 1;
	second = first;
	CHECK_FALSE(second.ready(moved, padded, exact, 14, 0, 12, measured));
	moved = owner;
	moved.camera.origin.x += 1;
	second = first;
	CHECK_FALSE(second.ready(moved, padded, exact, 14, 0, 12, measured));
	second = first;
	CHECK_FALSE(second.ready(owner, padded, exact + 1u, 14, 12, 10, measured));
	CHECK(second.exact == 0u);
	second = first;
	CHECK_FALSE(second.ready(owner, padded + 1u, exact, 14, 0, 12, measured));
}

TEST_CASE("[GaussianSplatting][HLOD] only a scratch refusal of the first new object can reclaim retained initial padding") {
	using Return = gs_hlod_objects_only::FirstOverlapReturn;
	constexpr uint32_t exact = 408673, padded = 613009;
	Return::Owner a;
	a.device = a.keys = a.buffers = a.target = 1;
	a.instance = a.bundle = a.build = a.assets = a.asset_id = 2;
	a.splats = 50000;
	a.splat_cap = 65536;
	auto b = a;
	b.bundle = b.build = b.assets = b.asset_id = 3;
	b.splats = 90000;
	b.splat_cap = 131072;
	Return first;
	first.start(a, exact, padded, padded, 10);
	CHECK_FALSE(first.replacement(b, padded, exact));
	CHECK_FALSE(first.ready(a, padded, exact, 12, 0, 10, exact + 1u));
	CHECK_FALSE(first.replacement(b, padded, exact)); // A's samples are unusable, but A is still installed.
	first.forget_samples();
	CHECK(first.replacement(b, padded, exact));
	CHECK_FALSE(first.replacement(a, padded, exact));
	CHECK_FALSE(first.replacement(b, padded, 0));
	CHECK_FALSE(first.replacement(b, padded, exact + 1u));
	CHECK_FALSE(first.replacement(b, padded + 1u, exact));
	CHECK_FALSE(first.ready(b, padded, exact, 13, 0, 12, 100000u));
	for (auto field : { &Return::Owner::device, &Return::Owner::keys, &Return::Owner::buffers, &Return::Owner::target, &Return::Owner::build }) {
		auto other = b;
		++(other.*field);
		CHECK_FALSE(first.replacement(other, padded, exact));
	}
	auto same = b;
	same.assets = a.assets;
	CHECK_FALSE(first.replacement(same, padded, exact));
	same = b;
	same.asset_id = a.asset_id;
	same.splats = a.splats;
	CHECK_FALSE(first.replacement(same, padded, exact));
	same = b;
	same.splat_cap = same.splats - 1u;
	CHECK_FALSE(first.replacement(same, padded, exact));

	// The replacement needs 80 of 100 free bytes, with 20 other mandatory.
	// Its predecessor's 130 bytes will free 50 net, just enough for scratch.
	CHECK(Return::resolves_denial(100, 130, 150, 130, 80));
	CHECK_FALSE(Return::resolves_denial(100, 100, 120, 130, 80)); // No scratch refusal.
	CHECK_FALSE(Return::resolves_denial(100, 130, 150, 129, 80)); // Still short after retirement.
	CHECK_FALSE(Return::resolves_denial(99, 130, 150, 200, 80)); // Both sorters cannot coexist.
	CHECK_FALSE(Return::resolves_denial(100, 130, 150, 0, 80));
	CHECK_FALSE(Return::resolves_denial(100, 130, 150, 130, 0));
	CHECK_FALSE(Return::resolves_denial(100, 130, UINT64_MAX, 130, 80));
	CHECK_FALSE(Return::resolves_denial(100, 130, 129, 130, 80));
}

TEST_CASE("[GaussianSplatting][HLOD] a first joint overlap request can use its own fully funded window") {
	using namespace gs_hlod_budget;
	constexpr uint32_t seed = 1u << 20;
	constexpr uint32_t exact = 1150381u;
	constexpr uint32_t padded = 1201283u;
	constexpr uint32_t window = exact + exact / 10u;
	const auto offer = [](uint32_t p_seed, uint32_t p_held, uint32_t p_rf, uint32_t p_exact, uint32_t p_padded, uint32_t p_room) {
		return first_combined_offer(p_seed, p_held, p_rf, p_exact, p_padded, [&](uint32_t p_records) {
			return p_records <= p_room;
		});
	};
	CHECK(window == 1265419u);
	for (uint32_t held : { 0u, seed }) {
		CHECK(offer(seed, held, window, exact, padded, window) == window);
		CHECK(offer(seed, held, UINT32_MAX, exact, padded, UINT32_MAX) == window);
		CHECK(offer(seed, held, window - 1u, exact, padded, window) == padded);
		CHECK(offer(seed, held, window, exact, padded, window - 1u) == padded);
		// The existing smaller first window does not change.
		const uint32_t small = seed + seed / 10u;
		CHECK(offer(seed, held, window, seed + 3100u, small, window) == small);
		// A larger existing allowance is never reduced.
		CHECK(offer(seed, held, UINT32_MAX, exact, window + 1u, UINT32_MAX) == window + 1u);
	}
	for (uint32_t held : { seed - 1u, seed + 1u, padded, window }) {
		CHECK(offer(seed, held, UINT32_MAX, exact, padded, UINT32_MAX) == padded);
	}
	CHECK(offer(0u, 0u, window, exact, padded, window) == padded);
	CHECK(offer(seed, 0u, window, seed, padded, window) == padded);
	CHECK(offer(seed, seed, UINT32_MAX, UINT32_MAX - 2u, UINT32_MAX - 1u, UINT32_MAX) == UINT32_MAX - 1u);
}

TEST_CASE("[GaussianSplatting][HLOD] a streamed pool prices current objects once across cold admission and resize") {
	using namespace gs_hlod_budget;
	ClassInputs in;
	in.g = 128u * MIB;
	in.sort_bytes = 12u * MIB;
	in.scratch_bytes_per_record = 9u;
	const uint64_t stride = sizeof(PackedGaussian);
	constexpr uint32_t count = 1024u;
	constexpr uint32_t seed = 1u << 20;
	const uint64_t object_bytes = count * (stride + 9u) + 2u * sizeof(InstanceDataGPU);
	const uint64_t grid = 640u * 360u * VIEW_BYTES_PER_PIXEL_ESTIMATE;
	uint64_t cold = 0;
	for (uint32_t previous : { 0u, count }) {
		price_packed_objects(in, previous, stride, previous ? 2u : 0u, sizeof(InstanceDataGPU));
		const auto before = budget_classes(in);
		price_packed_objects(in, count, stride, 2u, sizeof(InstanceDataGPU));
		const auto priced = pool_classes_for_view(in, grid, 640u * 360u, seed);
		CHECK(priced.o == object_bytes);
		CHECK(priced.objects_fit);
		CHECK(priced.frame_fits);
		CHECK(priced.w + priced.o + priced.f + priced.margin == in.g);
		CHECK((priced.o > before.o) == (previous == 0));
		const uint64_t reserve = frame_class_reserve(priced, count * stride, stride, 1024u, 68u, 0u, 1u);
		if (!previous) { cold = reserve; }
		CHECK(reserve == cold);
	}
	const uint32_t window = seed + seed / 10u;
	CHECK(first_object_window(seed, window, seed + 1100, seed + 1650) == window);
	CHECK(first_object_window(seed, window, seed + 3100, seed + 4650) == window);
	CHECK(first_object_window(seed, window - 1, seed + 3100, seed + 4650) == seed + 4650);
	CHECK(first_object_window(seed, window, seed, seed) == seed);
	CHECK(first_common_storage(seed, seed + 1));
	CHECK_FALSE(first_common_storage(seed, seed));
	CHECK_FALSE(first_common_storage(0, 1000));
	// A genuine world refinement fits the current window without
	// charging the same visible object's demand on the next frame.
	const uint32_t world_step = gs_hlod_bundle::world_demand_overlap_records(870000.0, 0.0);
	CHECK(world_step > seed);
	gs_hlod_bundle::OverlapWorldNeed tracked{ seed, window };
	for (double demand : { 0.0, 3000.0, 5000.0, 3000.0, 0.0 }) {
		const uint32_t object_growth = gs_hlod_bundle::world_plus_objects_overlap_growth(0, demand);
		const uint32_t share = current_world_share(seed, window, window, tracked.world_records, object_growth);
		CHECK(share == window - object_growth);
		CHECK(share >= world_step);
		CHECK(gs_hlod_bundle::world_overlap_need(tracked, window, seed) == seed);
		CHECK(share + object_growth <= window);
	}
	CHECK(current_world_share(seed, seed, seed, seed, 0) == seed);
	CHECK(current_world_share(seed, window, window, seed, 0) > current_world_share(seed, window, window, seed, 3000));
	CHECK(current_world_share(seed, window - 1, window, seed, 3000) == seed);
	CHECK(current_world_share(seed, window, window - 1, seed, 3000) == seed);
	CHECK(current_world_share(seed, window, window, seed, window) == seed);
	CHECK(current_world_share(seed, window, window, world_step, window) == world_step);
	in.view_bytes = in.g;
	CHECK(budget_classes(in).objects_fit);
	CHECK_FALSE(budget_classes(in).frame_fits);
	CHECK(budget_classes(in).w == 0);
	price_packed_objects(in, in.g / stride + 1, stride, 2u, sizeof(InstanceDataGPU));
	CHECK_FALSE(budget_classes(in).objects_fit);
	CHECK_FALSE(budget_classes(in).frame_fits);
	CHECK(budget_classes(in).w == 0);
}

TEST_CASE("[GaussianSplatting][HLOD] a streamed pool prices the requested view independently of past grids and peaks") {
	using namespace gs_hlod_budget;
	ClassInputs in;
	in.g = 128u * MIB;
	in.fixed_scratch_bytes = 24u * MIB;
	in.sort_bytes = 14u * MIB;
	in.scratch_bytes_per_record = 9u;
	in.object_region_bytes = 4u * MIB;
	const uint64_t pixels = 960u * 540u;
	const uint64_t grid = pixels * VIEW_BYTES_PER_PIXEL_ESTIMATE;
	const uint32_t seed = world_overlap_seed_records(6000, 524288);
	const uint64_t margin = in.g * MARGIN_PERCENT / 100u;
	const uint64_t w = in.g - margin - in.object_region_bytes - in.sort_bytes - in.fixed_scratch_bytes -
			grid - overlap_storage_bytes(seed, in.overlap_sort);
	const uint32_t grown = world_demand_overlap_growth(seed + 1u);
	const uint64_t first_growth = overlap_storage_bytes(grown, in.overlap_sort) - overlap_storage_bytes(seed, in.overlap_sort);
	const uint64_t pages = (w - first_growth) / (1024u * (176u + 9u) + 68u);
	const uint64_t expected = in.g - pages * 1024u * 176u - in.object_region_bytes;
	for (uint64_t previous : { 640u * 360u, 1920u * 1080u }) {
		in.view_pixels = previous;
		in.view_bytes = previous * VIEW_BYTES_PER_PIXEL_ESTIMATE;
		in.overlap_records = previous * 2u;
		CHECK(budget_classes(in).w != w);
		const auto priced = pool_classes_for_view(in, grid, pixels, seed);
		CHECK(priced.w == w);
		CHECK(pool_growth_target(priced, seed) == 0u);
		const uint64_t growth = pool_growth_target(priced, grown);
		CHECK(growth == first_growth);
		const uint64_t cap = in.g / 100u * OVERLAP_MAX_PERCENT;
		const uint64_t capped = pool_growth_target(priced, UINT32_MAX);
		CHECK(capped > growth);
		CHECK(capped + priced.overlap <= cap);
		CHECK(frame_class_reserve(priced, in.object_region_bytes, 176u, 1024u, 68u, growth, 1u) == expected);
		CHECK(frame_class_reserve(priced, in.object_region_bytes, 176u, 1024u, 68u, UINT64_MAX, 3u) ==
				in.g - in.object_region_bytes - 3u * 1024u * 176u);
		CHECK(pool_classes_for_view(in, grid * 2u, pixels * 2u, seed).w < w);
	}
}

TEST_CASE("[GaussianSplatting][HLOD] a view uses a held grid that is large enough in both directions, and gives it back late or when it is in the way") {
	using namespace gs_hlod_budget;
	const Vector2i grid(1920, 1080), wide(2000, 500), small(1536, 864);
	CHECK((view_extent(small, grid, false).drawn == small && view_extent(small, grid, false).allocated == grid));
	CHECK(view_extent(small, grid, true).allocated == small);
	CHECK(view_extent(grid, grid, false).allocated == grid);
	CHECK(view_extent(wide, grid, false).allocated == wide); // Fewer pixels, but wider: it does not fit.
	CHECK(view_extent(small, Vector2i(), false).allocated == small);
	CHECK(view_extent(Vector2i(), grid, false).allocated == Vector2i()); // A view without a size asks for nothing.
	CHECK(view_extent(small, grid, false).grid_for(small) == grid);
	CHECK(view_extent(small, grid, false).grid_for(wide) == wide); // A frame it was not made for.
	const uint64_t late = GRID_KEEP_USEC + 1;
	CHECK_FALSE(gives_grid_back(true, late, true, true)); // A view of this frame or the last one fills it.
	CHECK(gives_grid_back(false, 0, false, true)); // The world has room only without it.
	CHECK_FALSE(gives_grid_back(false, GRID_KEEP_USEC, true, false));
	CHECK(gives_grid_back(false, late, true, false));
	CHECK_FALSE(gives_grid_back(false, late, false, false)); // Nothing would come of it but a coarser picture.
}

TEST_CASE("[GaussianSplatting][HLOD] the record storage a view needs: its limit beside every loaded object, never below what was measured, spare from a quarter on") {
	using namespace gs_hlod_bundle;
	CHECK(record_storage_target(1000000, 0.0, 0, UINT32_MAX) == world_plus_objects_overlap_growth(1000000, 0.0));
	CHECK(record_storage_target(1000000, 50000.0, 0, UINT32_MAX) >= world_plus_objects_overlap_records(1000000, 50000.0)); // Nothing it is given back for grows it again.
	CHECK(record_storage_target(1000000, 0.0, 2000000, UINT32_MAX) == 2500000);
	CHECK_FALSE(record_storage_is_spare(world_demand_overlap_growth(2000000), record_storage_target(1000000, 0.0, 2000000, UINT32_MAX))); // What a growth takes is not given back.
	CHECK(record_storage_target(1000000, 0.0, UINT32_MAX, UINT32_MAX) == UINT32_MAX);
	CHECK(record_storage_target(1000000, 0.0, 2000000, 1500000) == 1500000); // The budget's cap.
	CHECK_FALSE(record_storage_is_spare(1249999, 1000000));
	CHECK(record_storage_is_spare(1250000, 1000000));
	CHECK_FALSE(record_storage_is_spare(1250000, 0)); // Unknown.
	CHECK(record_storage_is_spare(UINT32_MAX, 3000000000u)); // No overflow.
	uint64_t wait = RECORD_STORAGE_SPARE_USEC;
	for (int i = 0; i < 3; ++i) { wait = record_storage_next_wait(wait, 5000000); }
	CHECK(wait == 8 * RECORD_STORAGE_SPARE_USEC);
	for (int i = 0; i < 70; ++i) { wait = record_storage_next_wait(wait, 5000000); }
	CHECK(wait == RECORD_STORAGE_CALM_USEC);
	CHECK(record_storage_next_wait(wait, RECORD_STORAGE_CALM_USEC) == RECORD_STORAGE_SPARE_USEC); // Calm again.
}

TEST_CASE("[GaussianSplatting][HLOD] a streamed overlap step protects K and charges the bound grid once") {
	using namespace gs_hlod_budget;
	ClassInputs in;
	in.g = 2048u * MIB;
	in.splat_reserve = 4000000;
	in.scratch_bytes_per_record = 9u;
	in.fixed_scratch_bytes = 200u * MIB;
	in.sort_bytes = 112u * MIB;
	const uint64_t pixels = 3840u * 2160u;
	in.view_bytes = pixels * VIEW_BYTES_PER_PIXEL_ESTIMATE;
	const uint32_t first = world_demand_overlap_growth(world_overlap_seed_records(8000000, 4000000) + 1u);
	in.overlap_records = world_demand_overlap_growth(world_demand_overlap_records(first, 0.0));
	const auto grown = budget_classes(in);
	GS_NEED(grown.overlap_records == in.overlap_records);
	const uint64_t extra = grown.overlap - overlap_storage_bytes(first, in.overlap_sort);
	CHECK(pool_holds_splat_reserve(grown, 176u, 1024u, 68u, 16u, 10u));
	CHECK_FALSE(pool_holds_splat_reserve(grown, 176u, 1024u, 68u, 16u, 25u));
	auto boundary = grown;
	boundary.w = (3907u + 16u) * (185u * 1024u + 68u);
	CHECK(pool_holds_splat_reserve(boundary, 176u, 1024u, 68u, 16u, 0u));
	--boundary.w;
	CHECK_FALSE(pool_holds_splat_reserve(boundary, 176u, 1024u, 68u, 16u, 0u));
	const uint64_t textures = pixels * 24u;
	const uint64_t scratch = pixels * 8u;
	CHECK(pool_growth_credit(pixels, 0u, scratch, extra) == 0u);
	CHECK(pool_growth_credit(pixels, textures, 0u, extra) == 0u);
	CHECK(pool_growth_credit(pixels, UINT64_MAX, scratch, extra) == 0u);
	CHECK(pool_growth_credit(pixels, textures, scratch, 100u) == 100u);
	CHECK(pool_growth_credit(pixels, textures, scratch, extra) == pixels * 16u - 2u * TEXTURE_ALIGNMENT_SLACK_BYTES);
}

static Ref<GaussianSplatAsset> blob_asset(uint32_t p_splats) {
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	asset->set_splat_count(p_splats);
	PackedFloat32Array positions, scales, rotations, dc, opacity;
	for (uint32_t i = 0; i < p_splats; ++i) {
		positions.push_back(0.01f * float(i));
		positions.push_back(0.0f);
		positions.push_back(0.0f);
		for (int a = 0; a < 3; ++a) { scales.push_back(0.05f); }
		rotations.push_back(1.0f);
		rotations.push_back(0.0f);
		rotations.push_back(0.0f);
		rotations.push_back(0.0f);
		for (int a = 0; a < 3; ++a) { dc.push_back(1.0f); }
		opacity.push_back(10.0f);
	}
	asset->set_positions(positions);
	asset->set_scales(scales);
	asset->set_rotations(rotations);
	asset->set_sh_dc_coefficients(dc);
	asset->set_opacity_logits(opacity);
	return asset;
}

static Ref<GaussianData> world_data(int p_count) {
	Ref<GaussianData> data;
	data.instantiate();
	data->resize(p_count);
	for (int i = 0; i < p_count; ++i) {
		Gaussian g = {};
		g.position = Vector3(float(i), 0.0f, -10.0f);
		g.scale = Vector3(0.5f, 0.5f, 0.5f);
		g.rotation = Quaternion(0.0f, 0.0f, 0.0f, 1.0f);
		g.opacity = 1.0f;
		g.sh_dc = Color(1.0f, 0.0f, 0.0f, 1.0f);
		data->set_gaussian(i, g);
	}
	return data;
}

TEST_CASE("[GaussianSplatting][HLOD] refusing a new asset cannot hide a payload change under the same asset ID") {
	const Ref<GaussianData> original = world_data(1);
	const Ref<GaussianData> replacement = world_data(1);
	const Ref<GaussianData> newcomer = world_data(1);
	GS_NEED(original.is_valid() && replacement.is_valid() && newcomer.is_valid());
	Gaussian g = original->get_gaussian(0);
	g.opacity = 0.9f;
	original->set_gaussian(0, g);
	g.opacity = 0.1f;
	replacement->set_gaussian(0, g);
	GS_NEED(original->get_content_revision() == replacement->get_content_revision());

	InstanceAsset retained;
	retained.asset_id = 11;
	retained.capture_source(**original);
	InstanceRegion prepared;
	prepared.assets.push_back(retained);
	InstanceRegion candidate;
	candidate.assets.push_back(retained);
	InstanceAsset added;
	added.asset_id = 22;
	added.capture_source(**newcomer);
	candidate.assets.push_back(added);
	LocalVector<uint64_t> refused;
	CHECK_FALSE(can_reuse_instance_region(prepared, candidate, refused));
	refused.push_back(added.asset_id);
	CHECK(can_reuse_instance_region(prepared, candidate, refused));

	// A director refresh replaces GaussianData. Its revision may equal the old one's.
	candidate.assets[0].capture_source(**replacement);
	CHECK_FALSE(can_reuse_instance_region(prepared, candidate, refused));

	// An in-place edit keeps both IDs and changes only the revision.
	original->set_gaussian(0, g);
	candidate.assets[0].capture_source(**original);
	CHECK_FALSE(can_reuse_instance_region(prepared, candidate, refused));
}

// A director scenario with a world submission (owner node) and nodes registered as instances; no RenderingDevice, so no
// renderer is created and only the director's bookkeeping runs (which is what the HLOD rows are built from).
struct DirectorScene {
	SceneTree *tree = nullptr;
	Window *root = nullptr;
	RID scenario;
	GaussianSplatSceneDirector *director = nullptr;
	bool owns_director = false;
	Node *owner = nullptr;
	LocalVector<Node3D *> nodes;

	bool init() {
		tree = SceneTree::get_singleton();
		root = tree ? tree->get_root() : nullptr;
		if (!root || root->get_world_3d().is_null() || !root->get_world_3d()->get_scenario().is_valid()) { return false; }
		scenario = root->get_world_3d()->get_scenario();
		director = GaussianSplatSceneDirector::get_singleton();
		if (!director) {
			director = memnew(GaussianSplatSceneDirector);
			owns_director = true;
		}
		owner = memnew(Node);
		root->add_child(owner);
		tree->process(0.0);
		GaussianSplatSceneDirector::WorldSubmission submission;
		submission.owner_id = owner->get_instance_id();
		submission.scenario = scenario;
		submission.gaussian_data = world_data(16);
		return director->submit_world_submission(submission);
	}
	Node3D *add_node() {
		Node3D *node = memnew(Node3D);
		root->add_child(node);
		nodes.push_back(node);
		return node;
	}
	~DirectorScene() {
		if (director) {
			for (Node3D *node : nodes) { director->unregister_instance(node->get_instance_id()); }
			if (owner) { director->release_world_submission(owner->get_instance_id()); }
		}
		for (Node3D *node : nodes) {
			root->remove_child(node);
			memdelete(node);
		}
		if (owner) {
			root->remove_child(owner);
			memdelete(owner);
		}
		if (tree) { tree->process(0.0); }
		if (owns_director) { memdelete(director); }
	}
	void rows(Rows &r_rows, LocalVector<uint64_t> &r_keys) const {
		director->test_build_hlod_instance_rows_for_scenario(scenario, r_rows.instances, r_rows.grading, r_rows.asset_ids, r_keys);
	}
	uint64_t owner_key() const { return uint64_t(owner->get_instance_id()); }
};

// A region that packs the given assets the way hlod_pack_instance_assets() lays them out (ascending ids, whole chunks of
// `p_chunk_splats`), then tallied against `p_rows`.
static InstanceRegion region_for(const LocalVector<uint64_t> &p_asset_ids, const LocalVector<uint64_t> &p_splats, uint32_t p_chunk_splats,
		const Rows *p_rows = nullptr) {
	InstanceRegion region;
	LocalVector<uint32_t> order;
	for (uint32_t i = 0; i < p_asset_ids.size(); ++i) { order.push_back(i); }
	std::sort(order.ptr(), order.ptr() + order.size(), [&](uint32_t a, uint32_t b) { return p_asset_ids[a] < p_asset_ids[b]; });
	for (uint32_t i : order) {
		InstanceAsset asset;
		asset.asset_id = p_asset_ids[i];
		asset.first_chunk = region.chunk_count;
		asset.first_record = region.records;
		asset.splat_count = p_splats[i];
		asset.chunk_count = uint32_t((p_splats[i] + p_chunk_splats - 1) / p_chunk_splats);
		asset.max_chunk_splats = uint32_t(MIN<uint64_t>(p_splats[i], p_chunk_splats));
		asset.bounds_radius = 0.5f;
		asset.footprint = 36.0 * 0.05 * 0.05 * double(p_splats[i]);
		region.chunk_count += asset.chunk_count;
		region.records += asset.splat_count;
		region.max_chunk_splats = MAX(region.max_chunk_splats, asset.max_chunk_splats);
		region.assets.push_back(asset);
	}
	if (p_rows) { tally_rows(*p_rows, region); }
	return region;
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] A2 registered ObjectID rank survives middle removal and larger chunk registration") {
    DirectorScene scene;
    GS_NEED(scene.init());
    const Ref<GaussianSplatAsset> small = blob_asset(3);
    Node3D *a = scene.add_node(), *b = scene.add_node(), *c = scene.add_node();
    // Register out of ObjectID order, including an invisible middle placement.
    for (Node3D *node : { c, b, a }) {
        scene.director->register_instance(node->get_instance_id(), small, Transform3D(), 1, 0, 0, false,
                1, GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT, Vector3(), 1, node != b);
    }
    auto prefix = [&](uint64_t key) {
        Rows rows; LocalVector<uint64_t> keys; scene.rows(rows, keys);
        if (rows.instances.size() != keys.size()) {
            CHECK_MESSAGE(false, "parallel identity rows missing"); return uint32_t(0);
        }
        for (uint32_t i = 0; i < keys.size(); ++i) {
            if (keys[i] == key) { return rows.instances[i].ids[1] & 0xffffc000u; }
        }
        CHECK_MESSAGE(false, "registered visible placement missing");
        return uint32_t(0);
    };
    const uint64_t ka = uint64_t(a->get_instance_id()), kc = uint64_t(c->get_instance_id());
    const uint32_t pa = prefix(ka), pc = prefix(kc);
    CHECK(pa == 0x80004000u); // R=2, C=0, L=14, rank 1.
    CHECK(pc == 0x8000c000u); // Hidden middle row still owns rank 2.
    CHECK(pa < pc);
    scene.director->unregister_instance(b->get_instance_id());
    CHECK(prefix(ka) < prefix(kc));
    CHECK(prefix(kc) == 0x80008000u);
    Node3D *large = scene.add_node();
    // Real descriptor producer: 65537 splats -> two chunks; local maximum -> L=16.
    scene.director->register_instance(large->get_instance_id(), blob_asset(65537), Transform3D(), 1, 0, 0);
    CHECK(prefix(ka) < prefix(kc));
    CHECK(prefix(ka) == 0x80020000u); // R=2, C=1, L=16.
    CHECK(prefix(kc) == 0x80040000u);
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] a world with 0, 1 and 8 node instances keeps the HLOD route and its row 0; nodes are rows 1..N") {
	DirectorScene scene;
	GS_NEED(scene.init());
	Ref<GaussianSplatAsset> asset_a = blob_asset(3);
	Ref<GaussianSplatAsset> asset_b = blob_asset(5);
	const uint64_t id_a = uint64_t(asset_a->get_instance_id());
	const uint64_t id_b = uint64_t(asset_b->get_instance_id());
	for (uint32_t k : { 0u, 1u, 8u }) {
		while (scene.nodes.size() < k) {
			const uint32_t i = scene.nodes.size();
			Node3D *node = scene.add_node();
			Transform3D t;
			t.origin = Vector3(float(i) - 3.5f, 0.25f * float(i), -6.0f - 2.0f * float(i % 2));
			// Node 5 is hidden: a hidden record must not remove the world (the canonical builder's is_empty() rule did).
			scene.director->register_instance(node->get_instance_id(), (i % 3) == 1 ? asset_b : asset_a, t, 1.0f, 0.0f, 0u, false,
					1.0f, GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT, Vector3(), 1.0f, /*visible=*/i != 5);
		}
		// Routing: the world submission is the HLOD route's world whatever the node count (no exclusivity).
		CHECK_MESSAGE(scene.director->test_has_hlod_world_submission_for_scenario(scene.scenario, scene.owner_key()), "k=", k);
		CHECK_FALSE(scene.director->test_has_hlod_world_submission_for_scenario(scene.scenario, scene.owner_key() + 1));
		Rows rows;
		LocalVector<uint64_t> keys;
		scene.rows(rows, keys);
		const uint32_t visible = k > 5 ? k - 1 : k;
		if (rows.count() != visible + 1 || keys.size() != rows.count() || rows.grading.size() != rows.count() || rows.asset_ids.size() != rows.count()) {
			FAIL("k=", k, ": expected ", visible + 1, " parallel rows, got ", rows.count(), "/", keys.size(), "/", rows.grading.size(), "/", rows.asset_ids.size());
			return;
		}
		// Row 0 is the world identity row, asset 0, key 0.
		CHECK(rows.asset_ids[0] == WORLD_ASSET_ID);
		CHECK(keys[0] == 0u);
		CHECK(rows.instances[0].ids[0] == 0u);
		CHECK((rows.instances[0].ids[1] & (GS_INSTANCE_FLAG_ROTATION_IDENTITY | GS_INSTANCE_FLAG_SCALE_IDENTITY | GS_INSTANCE_FLAG_TRANSLATION_ZERO)) ==
				(GS_INSTANCE_FLAG_ROTATION_IDENTITY | GS_INSTANCE_FLAG_SCALE_IDENTITY | GS_INSTANCE_FLAG_TRANSLATION_ZERO));
		CHECK(rows.instances[0].translation_scale[0] == 0.0f);
		CHECK(rows.instances[0].translation_scale[3] == 1.0f);
		// AUTO preserves the per-splat semantic gate: a legacy world still has W=0 (O4).
		CHECK(rows.instances[0].params[3] == float(GaussianSplatSceneDirector::INSTANCE_WIND_SEMANTIC_INHERIT));
		// Rows 1..N: the visible nodes, in registration order, with their transform, 64-bit asset id and stable key.
		uint32_t row = 1;
		for (uint32_t i = 0; i < k; ++i) {
			if (i == 5) { continue; }
			if (row >= rows.count()) { FAIL("missing row for node ", i); return; }
			CHECK(keys[row] == uint64_t(scene.nodes[i]->get_instance_id()));
			CHECK(rows.asset_ids[row] == ((i % 3) == 1 ? id_b : id_a));
			CHECK(rows.instances[row].translation_scale[0] == doctest::Approx(float(i) - 3.5f));
			CHECK(rows.instances[row].translation_scale[2] == doctest::Approx(-6.0f - 2.0f * float(i % 2)));
			CHECK((rows.instances[row].ids[1] & GS_INSTANCE_FLAG_TRANSLATION_ZERO) == 0u);
			++row;
		}
		// No fallback reason: the rows pack into one bundle with the node assets, row 0 the world.
		LocalVector<uint64_t> assets;
		LocalVector<uint64_t> splats;
		if (k > 0) { assets.push_back(id_a); splats.push_back(3); }
		if (k > 1) { assets.push_back(id_b); splats.push_back(5); }
		const InstanceRegion region = region_for(assets, splats, 4096u, &rows);
		const char *reason = rows_refusal(rows, 31u, region);
		CHECK_MESSAGE(reason == nullptr, "k=", k, " reason=", reason ? reason : "");
		// Without the region (the PR1a world-only bundle) any node row is refused, never drawn with the world's payload.
		if (k > 0) { CHECK(String(rows_refusal(rows, 31u, InstanceRegion())) == "hlod_bundle_row_asset_not_packed"); }
	}
	// The route ends with the world submission, not with the nodes.
	scene.director->release_world_submission(scene.owner->get_instance_id());
	CHECK_FALSE(scene.director->test_has_hlod_world_submission_for_scenario(scene.scenario, scene.owner_key()));
	Rows after;
	LocalVector<uint64_t> after_keys;
	scene.rows(after, after_keys);
	CHECK(after.count() == 0u);
}

// Pre-P2 this case is a compile error: WorldSubmission has no per-world wind/mask fields.
// The existing row-0 assertion above is separately red by assertion on the pre-P2 implementation.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] world wind and effector opt-ins are per row and edits refresh rows without repacking assets") {
	DirectorScene scene;
	GS_NEED(scene.init());
	GaussianSplatSceneDirector::WorldSubmission submission;
	GS_NEED(scene.director->get_world_submission(scene.owner->get_instance_id(), &submission));
	CHECK(submission.wind_mode == GaussianSplatSceneDirector::INSTANCE_WIND_SEMANTIC_INHERIT);
	CHECK_FALSE(submission.scene_effectors_enabled);
	Node3D *node = scene.add_node();
	scene.director->register_instance(node->get_instance_id(), blob_asset(2), Transform3D(), 1.0f, 0.0f, 0u, false,
			0.75f, GaussianSplatSceneDirector::INSTANCE_WIND_FORCE_ENABLED);
	const uint64_t before_rows = scene.director->test_instance_generation_for_scenario(scene.scenario);
	const uint64_t before_assets = scene.director->test_instance_asset_generation_for_scenario(scene.scenario);
	submission.wind_intensity = 0.4f;
	submission.wind_mode = GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT;
	submission.scene_effectors_enabled = true;
	GS_NEED(scene.director->submit_world_submission(submission));
	Rows rows;
	LocalVector<uint64_t> keys;
	scene.rows(rows, keys);
	GS_NEED(rows.count() == 2u);
	CHECK(rows.instances[0].params[2] == doctest::Approx(0.4f));
	CHECK(rows.instances[0].params[3] == float(GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT));
	CHECK(rows.instances[1].params[2] == doctest::Approx(0.75f));
	CHECK(rows.instances[1].params[3] == float(GaussianSplatSceneDirector::INSTANCE_WIND_FORCE_ENABLED));
	CHECK(scene.director->test_instance_generation_for_scenario(scene.scenario) > before_rows);
	CHECK(scene.director->test_instance_asset_generation_for_scenario(scene.scenario) == before_assets);
	GaussianSplatSceneDirector::WorldSubmission queried;
	GS_NEED(scene.director->get_world_submission(scene.owner->get_instance_id(), &queried));
	CHECK(queried.wind_intensity == doctest::Approx(0.4f));
	CHECK(queried.wind_mode == GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT);
	CHECK(queried.scene_effectors_enabled);
	const uint64_t opted_rows = scene.director->test_instance_generation_for_scenario(scene.scenario);
	submission.wind_mode = GaussianSplatSceneDirector::INSTANCE_WIND_FORCE_DISABLED;
	submission.scene_effectors_enabled = false;
	GS_NEED(scene.director->submit_world_submission(submission));
	scene.rows(rows, keys);
	GS_NEED(rows.count() == 2u);
	CHECK(rows.instances[0].params[3] == float(GaussianSplatSceneDirector::INSTANCE_WIND_FORCE_DISABLED));
	CHECK(rows.instances[1].params[3] == float(GaussianSplatSceneDirector::INSTANCE_WIND_FORCE_ENABLED));
	CHECK(scene.director->test_instance_generation_for_scenario(scene.scenario) > opted_rows);
	CHECK(scene.director->test_instance_asset_generation_for_scenario(scene.scenario) == before_assets);
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] world effectors require their own opt-in while instance row masks retain their scope") {
	DirectorScene scene;
	GS_NEED(scene.init());
	GaussianSplatSceneDirector::WorldSubmission submission;
	GS_NEED(scene.director->get_world_submission(scene.owner->get_instance_id(), &submission));
	Node3D *node = scene.add_node();
	scene.director->register_instance(node->get_instance_id(), blob_asset(2), Transform3D(), 1.0f, 0.0f, 0u);
	Node3D *effector = scene.add_node();
	scene.director->register_sphere_effector(effector->get_instance_id(), Transform3D(), 10.0f, 1.0f, 1.0f, 1.0f,
			true, true, false, 1.0f, 0.0f, 1u, GaussianSplatSceneDirector::SPHERE_EFFECTOR_SCOPE_WORLD);
	Rows defaults;
	LocalVector<uint64_t> keys;
	scene.rows(defaults, keys);
	submission.scene_effectors_enabled = true;
	const bool submitted = scene.director->submit_world_submission(submission);
	Rows opted;
	scene.rows(opted, keys);
	// Unregister before any returning precondition so the fixture never leaves a scene effector behind.
	scene.director->unregister_sphere_effector(effector->get_instance_id());
	GS_NEED(submitted);
	GS_NEED(defaults.count() == 2u && opted.count() == 2u);
	auto mask = [](const InstanceDataGPU &p_row) {
		uint32_t bits = 0;
		std::memcpy(&bits, &p_row.effect_params[2], sizeof(bits));
		return bits;
	};
	CHECK(mask(defaults.instances[0]) == 0u);
	CHECK(defaults.instances[0].effect_params[0] == 0.0f); // Also blocks the project-effector fallback without scene masks.
	CHECK(defaults.instances[0].effect_params[1] == 0.0f);
	CHECK(mask(defaults.instances[1]) == 1u);
	CHECK(mask(opted.instances[0]) == 1u);
	CHECK(opted.instances[0].effect_params[0] == 1.0f);
	CHECK(opted.instances[0].effect_params[1] == 1.0f);
	CHECK(mask(opted.instances[1]) == 1u);
	CHECK(opted.instances[0].params[3] == float(GaussianSplatSceneDirector::INSTANCE_WIND_SEMANTIC_INHERIT));
}

// New API compile-red before W-S. The shared bound feeds the outer RenderingServer instance as well as the HLOD cut;
// an outside rest AABB must stay eligible for collection before the renderer gets a chance to select its nodes.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] outer visibility inflation follows world opt-in and the maximum enabled instance intensity") {
	DirectorScene scene;
	GS_NEED(scene.init());
	gs::settings::GSWindSettings wind;
	wind.enabled = true;
	wind.strength = 2.0f;
	// AUTO reserves the conservative envelope before per-splat semantic data is read.
	CHECK(scene.director->test_deformation_visibility_margin_for_scenario(scene.scenario, wind) == doctest::Approx(2.0));
	GaussianSplatSceneDirector::WorldSubmission submission;
	GS_NEED(scene.director->get_world_submission(scene.owner->get_instance_id(), &submission));
	submission.wind_mode = GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT;
	submission.wind_intensity = 0.4f;
	GS_NEED(scene.director->submit_world_submission(submission));
	CHECK(scene.director->test_deformation_visibility_margin_for_scenario(scene.scenario, wind) == doctest::Approx(0.8));
	Node3D *node = scene.add_node();
	scene.director->register_instance(node->get_instance_id(), blob_asset(2), Transform3D(), 1.0f, 0.0f, 0u, false,
			1.5f, GaussianSplatSceneDirector::INSTANCE_WIND_FORCE_ENABLED, Vector3(), 1.0f, /*visible=*/false);
	// A software-culled rest row must retain its envelope so wind can bring it back into the view next frame.
	CHECK(scene.director->test_deformation_visibility_margin_for_scenario(scene.scenario, wind) == doctest::Approx(3.0));
	wind.enabled = false;
	CHECK(scene.director->test_deformation_visibility_margin_for_scenario(scene.scenario, wind) == doctest::Approx(3.0));
	scene.director->unregister_instance(node->get_instance_id());
	CHECK(scene.director->test_deformation_visibility_margin_for_scenario(scene.scenario, wind) == 0.0);
	wind.enabled = true;
	wind.strength = 0.5f;
	CHECK(scene.director->test_deformation_visibility_margin_for_scenario(scene.scenario, wind) == doctest::Approx(0.2));
}

TEST_CASE("[GaussianSplatting][HLOD] outer visibility margin conservatively maps scene displacement through instance scale and shear") {
	CHECK(gs_wind::local_visibility_margin(0.0, Basis()) == 0.0f);
	CHECK(gs_wind::local_visibility_margin(0.5, Basis()) == 0.5f);
	Basis scaled;
	scaled.scale(Vector3(0.25f, 2.0f, 0.5f));
	CHECK(gs_wind::local_visibility_margin(0.5, scaled) >= 2.0f);
	Basis shear;
	shear[0] = Vector3(0.125f, -0.125f, 0.0f);
	shear[1] = Vector3(1.0f, 2.0f, 0.0f);
	shear[2] = Vector3(0.0f, 0.0f, 0.5f);
	const real_t margin = gs_wind::local_visibility_margin(0.3, shear);
	const AABB original(Vector3(-0.5f, -0.5f, -0.5f), Vector3(1.0f, 1.0f, 1.0f));
	const AABB expected = Transform3D(shear).xform(original).grow(0.3f);
	const AABB inflated = Transform3D(shear).xform(original.grow(margin));
	for (int axis = 0; axis < 3; ++axis) {
		CHECK(inflated.position[axis] <= expected.position[axis]);
		CHECK(inflated.get_end()[axis] >= expected.get_end()[axis]);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] the next pre-draw refreshes cached bounds after an effector scope disappears") {
	DirectorScene scene;
	GS_NEED(scene.init());
	RenderingServer *rs = RenderingServer::get_singleton();
	GS_NEED(rs != nullptr);
	Node3D *scope = memnew(Node3D);
	scene.root->add_child(scope);
	Node3D *node = scene.add_node();
	node->reparent(scope);
	scene.director->register_instance(node->get_instance_id(), blob_asset(2), Transform3D(), 1.0f, 0.0f, 0u, false,
			0.0f, GaussianSplatSceneDirector::INSTANCE_WIND_FORCE_DISABLED);
	// Registering through the director does not run the node's effector-filter setter. Cache the ancestor chain the
	// node setter would cache, so the explicit-root scope can contain this row (else its effector mask is 0).
	LocalVector<ObjectID> ancestors;
	ancestors.push_back(scope->get_instance_id());
	ancestors.push_back(scene.root->get_instance_id());
	scene.director->update_instance_scene_effector_filter(node->get_instance_id(), true, 1u, false, true, ObjectID(), ancestors);
	Node3D *effector = scene.add_node();
	scene.director->register_sphere_effector(effector->get_instance_id(), Transform3D(), 10.0f, 0.5f, 1.0f, 1.0f,
			true, true, false, 1.0f, 0.0f, 1u, GaussianSplatSceneDirector::SPHERE_EFFECTOR_SCOPE_EXPLICIT_ROOT,
			scope->get_instance_id());
	gs::settings::GSWindSettings no_wind;
	CHECK(scene.director->test_deformation_visibility_margin_for_scenario(scene.scenario, no_wind) > 0.0);
	// No director row/effector setter runs: the next frame must notice the live scope no longer exists. Merely
	// emitting pre-draw does not advance Engine's render counters, so a performance-counter-keyed cache stays stale.
	node->reparent(scene.root);
	scene.root->remove_child(scope);
	memdelete(scope);
	rs->emit_signal(SNAME("frame_pre_draw"));
	CHECK(scene.director->test_deformation_visibility_margin_for_scenario(scene.scenario, no_wind) == 0.0);
	scene.director->unregister_sphere_effector(effector->get_instance_id());
}

// Physics interpolation moves a node by a fraction of a tick's step per frame. None of these steps may get lost, however far
// from the origin: a mesh next to it does not lose any.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] small steps far from the origin reach splat objects and effectors") {
	DirectorScene scene;
	GS_NEED(scene.init());
	for (const float far : { 2000.0f, 20000.0f }) {
		Ref<GaussianSplatAsset> asset = blob_asset(2);
		Node3D *node = scene.add_node();
		Node3D *effector = scene.add_node();
		const ObjectID id = node->get_instance_id(), effector_id = effector->get_instance_id();
		uint32_t late_update = 0, late_register = 0, late_effector = 0;
		for (int step = 0; step < 24; ++step) {
			const Transform3D pose(Basis(), Vector3(far + 0.0078125f * float(step), 0.0f, 0.0f)); // 1/128 m: exact in float.
			auto drawn_x = [&]() {
				Rows rows;
				LocalVector<uint64_t> keys;
				scene.rows(rows, keys);
				const int64_t row = keys.find(uint64_t(id));
				return row < 0 ? 0.0f : rows.instances[uint32_t(row)].translation_scale[0];
			};
			// The two ways a pose arrives: the node moved, or it registered again.
			if (step % 2) {
				scene.director->update_instance_transform(id, pose);
				late_update += drawn_x() != pose.origin.x;
			} else {
				scene.director->register_instance(id, asset, pose, 1.0f, 0.0f, 0u);
				late_register += drawn_x() != pose.origin.x;
			}
			scene.director->register_sphere_effector(effector_id, pose, 1.0f, 1.0f, 1.0f, 1.0f,
					true, true, false, 1.0f, 0.0f, 1u, GaussianSplatSceneDirector::SPHERE_EFFECTOR_SCOPE_WORLD);
			late_effector += scene.director->test_sphere_effector_transform_for_scenario(scene.scenario, effector_id) != pose;
		}
		// At rest nothing is written: the same pose again changes no generation.
		const Transform3D rest(Basis(), Vector3(far, 0.0f, 0.0f));
		scene.director->update_instance_transform(id, rest);
		const uint64_t generation = scene.director->test_instance_generation_for_scenario(scene.scenario);
		scene.director->update_instance_transform(id, rest);
		const bool still = scene.director->test_instance_generation_for_scenario(scene.scenario) == generation;
		scene.director->unregister_sphere_effector(effector_id);
		CHECK_MESSAGE(late_update == 0u, far);
		CHECK_MESSAGE(late_register == 0u, far);
		CHECK_MESSAGE(late_effector == 0u, far);
		CHECK_MESSAGE(still, far);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] moving world-scene nodes re-uploads the rows in place; a hidden or added node rebuilds") {
	DirectorScene scene;
	GS_NEED(scene.init());
	Ref<GaussianSplatAsset> asset = blob_asset(4);
	for (uint32_t i = 0; i < 8; ++i) {
		Node3D *node = scene.add_node();
		Transform3D t;
		t.origin = Vector3(float(i), 0.0f, -5.0f);
		scene.director->register_instance(node->get_instance_id(), asset, t, 1.0f, 0.0f, 0u);
	}
	Rows prepared;
	LocalVector<uint64_t> keys;
	scene.rows(prepared, keys);
	GS_NEED(prepared.count() == 9u);
	LocalVector<uint64_t> ids;
	ids.push_back(uint64_t(asset->get_instance_id()));
	LocalVector<uint64_t> splats;
	splats.push_back(4);
	const InstanceRegion region = region_for(ids, splats, 4096u, &prepared);
	GS_NEED(rows_refusal(prepared, 7u, region) == nullptr);
	CHECK(region.row_chunks == 8u); // Two instances of one asset share its payload: 8 rows, 1 packed asset.
	CHECK(region.records == 4u);
	uint64_t asset_gen = scene.director->test_instance_asset_generation_for_scenario(scene.scenario);
	uint64_t row_gen = scene.director->test_instance_generation_for_scenario(scene.scenario);
	// Every node moves (a game frame): the row generation moves, the asset set does not, so the prepared bundle is kept
	// and its rows are re-uploaded; the new rows still pack against the same region (same assets per row).
	for (uint32_t frame = 1; frame <= 3; ++frame) {
		for (uint32_t i = 0; i < 8; ++i) {
			Transform3D t;
			t.origin = Vector3(float(i), 0.1f * float(frame), -5.0f - float(frame));
			scene.director->update_instance_transform(scene.nodes[i]->get_instance_id(), t);
		}
		const uint64_t next_asset = scene.director->test_instance_asset_generation_for_scenario(scene.scenario);
		const uint64_t next_row = scene.director->test_instance_generation_for_scenario(scene.scenario);
		Rows moved;
		LocalVector<uint64_t> moved_keys;
		scene.rows(moved, moved_keys);
		CHECK(next_asset == asset_gen);
		CHECK(next_row > row_gen);
		CHECK(prepared_rows_action(asset_gen, next_asset, row_gen, next_row, prepared.count(), moved.count()) == PreparedRows::REUPLOAD);
		CHECK(rows_refusal(moved, 7u, region) == nullptr);
		if (moved.count() == 9u) {
			CHECK(moved.instances[3].translation_scale[2] == doctest::Approx(-5.0f - float(frame)));
			CHECK(moved_keys[3] == keys[3]);
		}
		row_gen = next_row;
	}
	// Hiding a node changes the asset selection (and the row count): rebuild.
	scene.director->update_instance_params(scene.nodes[2]->get_instance_id(), 1.0f, 0.0f, 0u, false, 1.0f, GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT,
			Vector3(), 1.0f, /*visible=*/false);
	Rows hidden;
	LocalVector<uint64_t> hidden_keys;
	scene.rows(hidden, hidden_keys);
	CHECK(hidden.count() == 8u);
	CHECK(prepared_rows_action(asset_gen, scene.director->test_instance_asset_generation_for_scenario(scene.scenario), row_gen,
				  scene.director->test_instance_generation_for_scenario(scene.scenario), prepared.count(), hidden.count()) == PreparedRows::REBUILD);
	// A row set that no longer matches the packed region's tallies is refused, never re-uploaded into the old layout.
	CHECK(String(rows_refusal(hidden, 7u, region)) == "hlod_bundle_rows_region_mismatch");
}

TEST_CASE("[GaussianSplatting][HLOD] fixed object tail is charged empty and replacement tables overlap old allocations (#1473)") {
	CHECK(object_tail_pages(100, 10) == 10);
	CHECK(object_tail_pages(99, 10) == 9);
	CHECK(object_tail_pages(100, 0) == 0);
	CHECK(object_tail_pages(100, 100) == 100);
	for (bool quantized : { false, true }) {
		CAPTURE(quantized);
		InstanceRegion region;
		const uint64_t plain = bundle_bytes(3, 90 * 1024, true, quantized, 64, 1, region);
		region.reserved_records = 10 * 1024;
		const uint64_t stride = quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
		const uint64_t old_bytes = bundle_bytes(3, 90 * 1024, true, quantized, 64, 1, region);
		CHECK(old_bytes - plain == 10 * 1024 * stride);
		region.records = 1;
		CHECK(bundle_bytes(3, 90 * 1024, true, quantized, 64, 1, region) == old_bytes);
		region.chunk_count = 1;
		const uint64_t replacement = bundle_bytes(3, 90 * 1024, true, quantized, 64, 2, region) - 100 * 1024 * stride;
		DeviceVramLedger ledger;
		ledger.configure(0, old_bytes + replacement - 1);
		ledger.observe_device_bytes(old_bytes);
		CHECK_FALSE(ledger.reserve(DeviceVramLedger::VIEW, replacement));
		ledger.configure(0, old_bytes + replacement);
		{
			DeviceVramLedger::ScopedReservation held(ledger, DeviceVramLedger::VIEW);
			CHECK(held.acquire(replacement));
			CHECK(ledger.snapshot().device_bytes == old_bytes);
			CHECK(ledger.snapshot().pending_bytes == replacement);
		}
		CHECK(ledger.snapshot().pending_bytes == 0);
	}
}

TEST_CASE("[GaussianSplatting][HLOD] an object-less tree keeps all world pages when the tail fits headroom (#1473)") {
	const auto placement = place_object_tail(100, 150, 10);
	CHECK(placement.world_pages == 100); // Identical to the existing tree-capped world budget.
	CHECK(placement.tail_pages == 10); // Base is 100, not the uncapped 150 pages.
	CHECK(placement.world_pages + placement.tail_pages <= 150);
}

TEST_CASE("[GaussianSplatting][HLOD] constrained tail placement carves exactly the remainder from world pages (#1473)") {
	for (uint64_t budget : { 0u, 80u, 100u, 104u, 110u }) {
		CAPTURE(budget);
		const auto placement = place_object_tail(100, budget, 10);
		const uint64_t base = MIN(uint64_t(100), budget);
		const uint64_t headroom = budget > 100 ? budget - 100 : 0;
		const uint64_t loss = base - placement.world_pages;
		CHECK(loss <= placement.tail_pages);
		CHECK(loss == placement.tail_pages - MIN(headroom, placement.tail_pages));
		CHECK(placement.world_pages + placement.tail_pages <= budget);
	}
	CHECK(place_object_tail(100, 104, 10).world_pages == 94); // Four spare pages, six carved.
	CHECK(place_object_tail(100, 80, 10).world_pages == 72); // No spare pages: carve all eight.
}

TEST_CASE("[GaussianSplatting][HLOD] first object spawn uses the tail prepared with zero objects (#1473)") {
	const auto placement = place_object_tail(100, 110, 10);
	InstanceRegion empty;
	empty.reserved_records = placement.tail_pages * 1024;
	if (empty.records != 0 || empty.reserved_records == 0) {
		FAIL("#1473 first-spawn fixture requires a prepared empty object region with a real tail"); return;
	}
	ContractChange change;
	change.prepared_asset_generation = 4;
	change.asset_generation = 5;
	change.prepared_row_generation = 9;
	change.row_generation = 10;
	change.reserved_object_pages = empty.reserved_records / 1024;
	change.object_pages = 1;
	CHECK(hlod_contract_change_action(change).action == ContractChangeAction::INSTANCE_REGION_ONLY);
	CHECK(placement.world_pages == 100);
}

TEST_CASE("[GaussianSplatting][HLOD] the world-plus-instances ledger charges each node asset once and is PR1a's ledger without instances") {
	// Empty region: exactly PR1a's ledger and capacities, in every bundle shape.
	const uint64_t node_counts[] = { 1u, 7u, 4096u };
	const uint64_t record_counts[] = { 1u, 1000u, 1u << 20 };
	const uint32_t capacities[] = { 1u, 999u, 1u << 22 };
	for (uint64_t nodes : node_counts) {
		for (uint64_t records : record_counts) {
			for (uint32_t capacity : capacities) {
				for (bool relative : { false, true }) {
					for (bool quantized : { false, true }) {
						for (uint32_t rows : { 1u, 3u }) {
							InstanceRegion empty;
							empty.world_rows = rows;
							CHECK(bundle_bytes(nodes, records, relative, quantized, capacity, rows, empty) ==
									bundle_bytes(nodes, records, relative, quantized, capacity, rows));
							CHECK(visible_chunk_capacity(nodes, relative, empty) == visible_chunk_capacity(nodes, relative, rows));
						}
					}
				}
			}
		}
	}
	for (uint32_t leaf : { 1u, 20000u, 6000000u }) {
		for (int max_splats : { 0, 1, 15000, 5000000 }) {
			// Whatever the view cap C (it is only the objects' pool), an empty region gives PR1a's capacity.
			for (uint64_t view : { uint64_t(0), uint64_t(1), uint64_t(20000), uint64_t(50000000) }) {
				CHECK(relative_capacity(leaf, max_splats, view, InstanceRegion()) == MIN<uint32_t>(leaf, uint32_t(MAX(1, max_splats))));
			}
		}
	}
	// Two assets (A: 5000 splats in 2 chunks, B: 100 splats in 1 chunk); three rows of A and one of B after the world.
	Rows rows;
	for (uint64_t asset : { uint64_t(0), uint64_t(900), uint64_t(77), uint64_t(900), uint64_t(900) }) {
		InstanceDataGPU r = {};
		rows.instances.push_back(r);
		rows.grading.push_back(InstanceGradingGPU{});
		rows.asset_ids.push_back(asset);
	}
	LocalVector<uint64_t> ids;
	ids.push_back(900);
	ids.push_back(77);
	LocalVector<uint64_t> splats;
	splats.push_back(5000);
	splats.push_back(100);
	const InstanceRegion region = region_for(ids, splats, 4096u, &rows);
	GS_NEED(region.assets.size() == 2u);
	CHECK(region.assets[0].asset_id == 77u); // Ascending ids; dense id = 1 + index.
	CHECK(dense_id_for_asset(77u, region) == 1u);
	CHECK(dense_id_for_asset(900u, region) == 2u);
	CHECK(dense_id_for_asset(5u, region) == UINT32_MAX);
	CHECK(region.chunk_count == 3u);
	CHECK(region.records == 5100u); // Each asset's payload once, however many rows name it.
	CHECK(region.row_chunks == 3u * 2u + 1u);
	CHECK(region.row_splats == 3u * 5000u + 100u);
	CHECK(region.world_rows == 1u);
	CHECK(rows_refusal(rows, 31u, region) == nullptr);
	LocalVector<InstanceDataGPU> packed;
	pack_instance_rows(rows, region, packed);
	GS_NEED(packed.size() == 5u);
	CHECK(packed[0].ids[0] == 0u);
	CHECK(packed[1].ids[0] == 2u);
	CHECK(packed[2].ids[0] == 1u);
	const uint64_t nodes = 31u, world_records = 20000u;
	const uint32_t capacity = 40000u;
	for (bool relative : { false, true }) {
		for (bool quantized : { false, true }) {
			const uint64_t stride = quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
			const uint64_t tables = sizeof(ChunkMetaGPU) + sizeof(AssetChunkIndexGPU) + (quantized ? sizeof(ChunkQuantizationGPU) : 0);
			const uint64_t slot = relative ? sizeof(DrawnNodeGPU) : sizeof(VisibleChunkRefGPU);
			const uint64_t expected = bundle_bytes(nodes, world_records, relative, quantized, capacity, 5u) // PR1a, 5 world-style rows
					- (relative ? 0u : 4u * nodes * slot) // PR1a gave every row a canonical slot per node; node rows use their asset's chunks.
					+ region.records * stride + region.chunk_count * tables + region.row_chunks * slot + 2u * sizeof(AssetMetaGPU);
			CHECK(bundle_bytes(nodes, world_records, relative, quantized, capacity, 5u, region) == expected);
		}
	}
	CHECK(visible_chunk_capacity(nodes, true, region) == nodes + 7u);
	CHECK(visible_chunk_capacity(nodes, false, region) == nodes + 7u);
	// The streamed page budget: everything but the world's atlas records is fixed bytes, so the instance region (atlas tail
	// included) shrinks the page budget by exactly its own bytes.
	for (bool quantized : { false, true }) {
		const uint64_t stride = quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian);
		InstanceRegion world_only;
		world_only.world_rows = 1;
		const uint64_t fixed_with = bundle_bytes(nodes, 1u, true, quantized, capacity, 5u, region) - stride;
		const uint64_t fixed_without = bundle_bytes(nodes, 1u, true, quantized, capacity, 5u, world_only) - stride;
		const uint64_t tables = sizeof(ChunkMetaGPU) + sizeof(AssetChunkIndexGPU) + (quantized ? sizeof(ChunkQuantizationGPU) : 0);
		CHECK(fixed_with - fixed_without == region.records * stride + region.chunk_count * tables + region.row_chunks * sizeof(DrawnNodeGPU) +
						2u * sizeof(AssetMetaGPU));
	}
	// Capacities: the relative bundle holds the world's PR1a capacity plus what the rows can be admitted to (at most the
	// object share), never more than S. (PR-11a-1 deleted the canonical bundle and its capacity.)
	CHECK(relative_capacity(20000u, 5000000, 5000000u, region) == 20000u + 15100u);
	CHECK(relative_capacity(20000u, 30000, 30000u, region) == 30000u);
	CHECK(relative_capacity(4000u, 30000, 30000u, region) == 4000u + 15000u); // object share of 30000 is 15000
	// A world clamped to its own data count (S = 20000 = leaf count) in a view of C = 1,000,000: room for every row.
	CHECK(relative_capacity(20000u, 20000, 1000000u, region) == 20000u + 15100u);
	// Capacity refusals: a draw list that does not fit a 32-bit buffer.
	CHECK(String(rows_refusal(rows, uint64_t(1u) << 30, region)) == "hlod_bundle_rows_exceed_capacity");
	Rows not_world_first = rows;
	not_world_first.asset_ids[0] = 77u;
	CHECK(String(rows_refusal(not_world_first, 31u, region)) == "hlod_world_row_unavailable");
}

static ObjectDemand demand(uint64_t p_key, uint32_t p_row, uint64_t p_splats, double p_records, double p_importance, uint64_t p_chunks = 1) {
	ObjectDemand d;
	d.instance_key = p_key;
	d.row = p_row;
	d.splats = p_splats;
	d.chunks = p_chunks;
	d.records = p_records;
	d.importance = p_importance;
	return d;
}

TEST_CASE("[GaussianSplatting][HLOD] the budget rule admits objects in importance order with stable ties, refuses the rest whole and keeps the world floor") {
	// The floor F is one half of each performance cap.
	CHECK(WORLD_FLOOR_NUMERATOR * 2u == WORLD_FLOOR_DENOMINATOR);
	CHECK(world_floor_splats(1000u) == 500u);
	CHECK(object_share_splats(1000u) == 500u);
	CHECK(world_floor_splats(1001u) == 501u);
	CHECK(object_share_splats(1001u) == 500u);
	CHECK(world_floor_splats(1u) == 1u);
	CHECK(object_share_splats(1u) == 0u);
	CHECK(object_share_records(800.0) == doctest::Approx(400.0));
	CHECK(String(INSTANCE_REFUSAL_REASON) == "hlod_instance_reserve_exceeds_object_share");

	// Eight objects of 150 splats against a splat cap of 1000: the object share is 500, so exactly three fit. Importance
	// decides which; equal importance falls back to the stable instance key, never to the input order.
	LocalVector<ObjectDemand> objects;
	objects.push_back(demand(808, 1, 150, 10.0, 4.0));
	objects.push_back(demand(101, 2, 150, 10.0, 9.0));
	objects.push_back(demand(505, 3, 150, 10.0, 4.0));
	objects.push_back(demand(303, 4, 150, 10.0, 4.0));
	objects.push_back(demand(202, 5, 150, 10.0, 1.0));
	objects.push_back(demand(707, 6, 150, 10.0, 4.0));
	objects.push_back(demand(606, 7, 150, 10.0, NAN)); // Sorts as importance 0.
	objects.push_back(demand(404, 8, 150, 10.0, 2.0));
	ObjectShare share;
	share.splats = object_share_splats(1000u);
	share.nodes = 1000u;
	share.records = object_share_records(1.0e6);
	Admission reference;
	admit_objects(objects.ptr(), objects.size(), share, reference);
	GS_NEED(reference.admitted.size() == 3u);
	GS_NEED(reference.refused.size() == 5u);
	// Admitted: 101 (importance 9), then the two smallest keys among importance 4: 303 and 505. Reported in row order
	// (rows 2, 3, 4).
	CHECK(objects[reference.admitted[0]].instance_key == 101u);
	CHECK(objects[reference.admitted[1]].instance_key == 505u);
	CHECK(objects[reference.admitted[2]].instance_key == 303u);
	CHECK(objects[reference.admitted[0]].row < objects[reference.admitted[1]].row);
	CHECK(reference.splats == 450u);
	// Refused in admission order: 707, 808 (importance 4), 404 (2), 202 (1), 606 (NaN -> 0).
	const uint64_t refused_keys[5] = { 707, 808, 404, 202, 606 };
	for (uint32_t i = 0; i < 5; ++i) { CHECK(objects[reference.refused[i]].instance_key == refused_keys[i]); }
	// Determinism: every permutation of the input admits the same set (the same view always admits the same objects).
	RandomPCG rng(1131u);
	for (int trial = 0; trial < 64; ++trial) {
		LocalVector<ObjectDemand> shuffled = objects;
		for (uint32_t i = shuffled.size() - 1; i > 0; --i) {
			const uint32_t j = rng.rand() % (i + 1);
			SWAP(shuffled[i], shuffled[j]);
		}
		Admission again;
		admit_objects(shuffled.ptr(), shuffled.size(), share, again);
		GS_NEED(again.admitted.size() == 3u);
		LocalVector<uint64_t> keys;
		for (uint32_t index : again.admitted) { keys.push_back(shuffled[index].instance_key); }
		CHECK(keys[0] == 101u);
		CHECK(keys[1] == 505u);
		CHECK(keys[2] == 303u);
	}

	// A large object that does not fit is refused whole, and the smaller, less important objects behind it are still
	// admitted: objects are never dropped as a group because one does not fit.
	LocalVector<ObjectDemand> mixed;
	mixed.push_back(demand(1, 1, 400, 5.0, 10.0));
	mixed.push_back(demand(2, 2, 200, 5.0, 8.0)); // 400 + 200 > 500: refused.
	mixed.push_back(demand(3, 3, 90, 5.0, 1.0)); // Still fits.
	mixed.push_back(demand(4, 4, 20, 5.0, 0.5)); // 490 + 20 > 500: refused.
	Admission partial;
	admit_objects(mixed.ptr(), mixed.size(), share, partial);
	GS_NEED(partial.admitted.size() == 2u);
	CHECK(mixed[partial.admitted[0]].instance_key == 1u);
	CHECK(mixed[partial.admitted[1]].instance_key == 3u);
	GS_NEED(partial.refused.size() == 2u);
	CHECK(mixed[partial.refused[0]].instance_key == 2u);
	CHECK(mixed[partial.refused[1]].instance_key == 4u);
	CHECK(partial.splats == 490u);

	// Every cap binds: the record share and the draw-slot share refuse too.
	ObjectShare tight = share;
	tight.records = 12.0;
	Admission by_records;
	admit_objects(mixed.ptr(), mixed.size(), tight, by_records);
	CHECK(by_records.admitted.size() == 2u); // 5 + 5 <= 12, a third 5 does not fit.
	CHECK(by_records.records <= tight.records);
	ObjectShare one_slot = share;
	one_slot.nodes = 1u;
	Admission by_nodes;
	admit_objects(mixed.ptr(), mixed.size(), one_slot, by_nodes);
	CHECK(by_nodes.admitted.size() == 1u);
	// What the nodes are told about it.
	UndrawnObjects undrawn;
	undrawn.over_view.push_back(2u);
	undrawn.over_view.push_back(4u);
	undrawn.over_memory.push_back(7u);
	undrawn.view_splats = 710u;
	undrawn.splat_limit = 500u;
	undrawn.memory_limit = 1024u;
	CHECK(undrawn.find(1u).cause == UndrawnObject::DRAWN);
	CHECK(undrawn.find(4u).cause == UndrawnObject::VIEW_SPLATS);
	CHECK(undrawn.find(4u).needed == 710u);
	CHECK(undrawn.find(4u).limit == 500u);
	CHECK(undrawn.find(7u).cause == UndrawnObject::MEMORY);
	CHECK(undrawn.find(7u).limit == 1024u);
	UndrawnObjects moved = undrawn;
	moved.view_splats = 700u; // The camera moved and the same objects are refused: nothing new to say.
	CHECK(moved.same_as(undrawn));
	moved.over_view[1] = 5u;
	CHECK_FALSE(moved.same_as(undrawn));
	undrawn.view_splats = 400u; // The splats fit, so the overlap records did not.
	CHECK(undrawn.find(4u).cause == UndrawnObject::VIEW_RECORDS);
	undrawn.all_over_memory = true;
	CHECK(undrawn.find(1u).cause == UndrawnObject::MEMORY);
	// A non-finite record estimate never admits.
	LocalVector<ObjectDemand> broken;
	broken.push_back(demand(9, 1, 1, NAN, 1.0));
	Admission none;
	admit_objects(broken.ptr(), broken.size(), share, none);
	CHECK(none.admitted.size() == 0u);
	CHECK(none.refused.size() == 1u);

	// The world floor: whatever the objects take, the world cut keeps at least F of each cap; without objects it keeps the
	// PR1a caps exactly.
	for (uint32_t leaf : { 300u, 2000u, 9000000u }) {
		for (uint64_t cap : { uint64_t(1), uint64_t(1000), uint64_t(5000000) }) {
			for (bool streaming : { false, true }) {
				uint64_t splats = 0;
				double records = 0.0;
				world_view_caps(leaf, int(cap), cap, streaming, 700u, 1.0e5, Admission(), splats, records);
				const uint64_t pr1a = streaming ? MIN<uint64_t>(MIN<uint64_t>(leaf, cap), 700u) : MIN<uint64_t>(leaf, cap);
				CHECK(splats == pr1a);
				CHECK(records == 1.0e5);
				LocalVector<ObjectDemand> greedy;
				for (uint32_t i = 0; i < 40; ++i) { greedy.push_back(demand(i + 1, i + 1, cap / 7 + 1, 1.0e4, double(i))); }
				ObjectShare s;
				s.splats = object_share_splats(cap);
				s.nodes = 1000u;
				s.records = object_share_records(1.0e5);
				Admission taken;
				admit_objects(greedy.ptr(), greedy.size(), s, taken);
				CHECK(taken.splats <= object_share_splats(cap));
				CHECK(taken.records <= object_share_records(1.0e5));
				world_view_caps(leaf, int(cap), cap, streaming, 700u, 1.0e5, taken, splats, records);
				CHECK(splats >= MIN<uint64_t>(MIN<uint64_t>(leaf, streaming ? 700u : leaf), world_floor_splats(cap)));
				CHECK(records >= world_floor_records(1.0e5));
				CHECK(taken.refused.size() > 0u); // 40 objects of more than cap/7 each never all fit half the cap.
			}
		}
	}
}

// Coordinator follow-up 1 (ADR 4.5): the objects reserve from the VIEW cap C, not from the world's own splat count. A
// resident world's contract clamps max_splats to its data count; that bounds what the world draws, it is not the pool.
TEST_CASE("[GaussianSplatting][HLOD] world plus objects that fit under the view cap leave the world cut exactly as without objects") {
	const uint32_t leaf = 25600u;
	const int world_max_splats = 25600; // Clamped to the world's data count.
	const uint64_t view_cap = 1000000u; // The view's performance cap (pre-clamp).
	uint64_t alone = 0, with_objects = 0;
	double alone_records = 0.0, with_records = 0.0;
	world_view_caps(leaf, world_max_splats, view_cap, false, 0u, 2.0e5, Admission(), alone, alone_records);
	CHECK(alone == 25600u);
	LocalVector<ObjectDemand> objects;
	for (uint32_t i = 0; i < 8; ++i) { objects.push_back(demand(100 + i, i + 1, 1500, 8000.0, double(8 - i))); }
	ObjectShare share;
	share.splats = object_share_splats(view_cap);
	share.nodes = 8u;
	// The overlap storage was grown from the world's 2e5 to 2e5 + 64000 for the objects (ensure_hlod_overlap_capacity).
	share.records = object_share_records(double(UINT32_MAX), 2.64e5, 2.0e5);
	Admission admission;
	admit_objects(objects.ptr(), objects.size(), share, admission);
	CHECK(admission.admitted.size() == 8u);
	CHECK(admission.refused.size() == 0u);
	world_view_caps(leaf, world_max_splats, view_cap, false, 0u, 2.64e5, admission, with_objects, with_records);
	CHECK(with_objects == alone); // Nothing degraded: W + R <= C.
	CHECK(with_records == doctest::Approx(alone_records));
	// The bundle holds the total: world need plus every admitted object.
	InstanceRegion region;
	region.row_splats = 8u * 1500u;
	CHECK(relative_capacity(leaf, world_max_splats, view_cap, region) == 25600u + 12000u);
	// Control: with the clamped S as the objects' pool (the PR1b-draft behaviour) the objects came out of the world.
	uint64_t clamped_pool = 0;
	double ignored = 0.0;
	world_view_caps(leaf, world_max_splats, uint64_t(world_max_splats), false, 0u, 2.64e5, admission, clamped_pool, ignored);
	CHECK(clamped_pool == 25600u - 12000u);
}

TEST_CASE("[GaussianSplatting][HLOD] world plus objects over the view cap: the world keeps the floor and objects are refused in order") {
	const uint32_t leaf = 25600u;
	const uint64_t view_cap = 9010u; // max_splat_count lowered for the view; the world needs 25600.
	LocalVector<ObjectDemand> objects;
	for (uint32_t i = 0; i < 8; ++i) { objects.push_back(demand(200 + i, i + 1, 1500, 10.0, double(8 - i))); }
	ObjectShare share;
	share.splats = object_share_splats(view_cap); // 4505
	share.nodes = 8u;
	share.records = 1.0e9;
	Admission admission;
	admit_objects(objects.ptr(), objects.size(), share, admission);
	GS_NEED(admission.admitted.size() == 3u);
	GS_NEED(admission.refused.size() == 5u);
	for (uint32_t i = 0; i < 3; ++i) { CHECK(objects[admission.admitted[i]].instance_key == 200u + i); } // Most important first.
	for (uint32_t i = 0; i < 5; ++i) { CHECK(objects[admission.refused[i]].instance_key == 203u + i); }
	uint64_t world = 0;
	double records = 0.0;
	world_view_caps(leaf, int(view_cap), view_cap, false, 0u, 1.0e6, admission, world, records);
	CHECK(world == view_cap - 4500u);
	CHECK(world >= world_floor_splats(view_cap));
	// The record share never hands the objects what the storage holds for the world's floor.
	CHECK(object_share_records(1.0e9, 1.0e5, 1.0e5) == doctest::Approx(5.0e4));
	CHECK(object_share_records(1.0e9, 1.6e5, 1.0e5) == doctest::Approx(8.0e4)); // The world keeps min(need, storage / 2).
	CHECK(object_share_records(2.0e5, 1.0e6, 1.0e5) == doctest::Approx(5.0e5)); // The view cap is at least the storage.
	CHECK(object_share_records(3.0e6, 1.0e6, 9.0e5) == doctest::Approx(5.0e5)); // A big world need keeps half.
}

TEST_CASE("[GaussianSplatting][HLOD] a retained sorter keeps active demand across snapshots of the same world") {
	OverlapWorldNeed need{ 40000u, 100000u };
	need.commit_world(11u, 50000u);
	need.commit_world(11u, 10000u); // Another snapshot while the world still needs 40k.
	CHECK(world_overlap_need(need, 100000u, 10000u) == 40000u);
	need.commit_world(12u, 10000u);
	CHECK(need.storage_records == 100000u);
	CHECK(world_overlap_need(need, 100000u, 10000u) == 10000u);
	CHECK(world_overlap_need(need, 100000u, 18000u) == 18000u); // A larger seed still counts.
	CHECK(world_overlap_need(need, 150000u, 10000u) == 150000u); // Actual storage growth still counts.
	need.world_records = 32000u;
	need.commit_world(12u, 10000u);
	CHECK(need.world_records == 32000u); // A subsequent demand of the replacement survives.
}

// Codex P1 on #1308: the storage the route grew for the objects is not the world's need. Read as such, a stationary
// view added the same object estimate on top of it again every frame and regrew the overlap storage (reallocating it and
// rebuilding the sorter) until the record cap or the ledger headroom stopped it. This drives the publisher's sequence
// (world_overlap_need -> requirement -> growth with slack -> track) over frames.
TEST_CASE("[GaussianSplatting][HLOD] a stationary view with objects grows the overlap storage once, not every frame") {
	struct Storage {
		uint64_t capacity = 0;
		uint32_t growths = 0;
	};
	const uint64_t seed = 1280000u; // The world's seed (gs_hlod_bundle::world_overlap_seed_records); the sequence holds for any.
	const double objects = 64000.4;
	Storage storage;
	storage.capacity = seed; // Provisioned by the world's seed.
	OverlapWorldNeed tracked;
	// The publisher's step, with unlimited headroom (ensure_hlod_overlap_capacity grows to the slack request).
	auto frame = [&](double p_objects) -> uint64_t {
		const uint64_t world = world_overlap_need(tracked, storage.capacity, p_objects > 0.0 ? seed : 0u);
		if (p_objects > 0.0 && world_plus_objects_overlap_records(world, p_objects) > storage.capacity) {
			storage.capacity = world_plus_objects_overlap_growth(world, p_objects);
			++storage.growths;
		}
		tracked.world_records = world;
		tracked.storage_records = storage.capacity;
		return world;
	};
	for (int f = 0; f < 120; ++f) {
		const uint64_t world = frame(objects);
		CHECK(world == seed); // The world's need never absorbs the objects' estimate.
	}
	CHECK(storage.growths == 1u);
	CHECK(storage.capacity == seed + 96001u); // World + 3/2 of the objects' estimate.
	// Objects leave the view and come back: the storage already holds them, nothing grows.
	for (int f = 0; f < 10; ++f) { frame(0.0); }
	for (int f = 0; f < 10; ++f) { frame(objects); }
	CHECK(storage.growths == 1u);
	// Moving objects whose estimate rises a little every frame: the slack absorbs it, no growth per rise.
	for (int f = 0; f < 200; ++f) { frame(objects + 100.0 * f); }
	CHECK(storage.growths == 1u);
	// Two views of different demand alternate: the storage settles at the larger requirement and stays there.
	for (int f = 0; f < 20; ++f) { frame((f & 1) ? objects : 2.0 * objects); }
	CHECK(storage.growths == 2u);
	CHECK(storage.capacity == seed + 192002u); // 3/2 of 128000.8, rounded up.
	// A storage the route did not size (a measured-overflow growth) is read whole as the world's, once: one more growth,
	// then stable again.
	storage.capacity = 2000000u;
	for (int f = 0; f < 30; ++f) { frame(objects); }
	CHECK(storage.growths == 3u);
	CHECK(storage.capacity == 2000000u + 96001u);
	// The requirement is absolute and clamped; the slack never asks for less than the requirement.
	CHECK(world_plus_objects_overlap_records(100u, 0.0) == 100u);
	CHECK(world_plus_objects_overlap_records(100u, -5.0) == 100u);
	CHECK(world_plus_objects_overlap_records(100u, NAN) == 100u);
	CHECK(world_plus_objects_overlap_records(UINT32_MAX, 1.0e12) == UINT32_MAX);
	CHECK(world_plus_objects_overlap_growth(100u, NAN) == 100u);
	CHECK(world_plus_objects_overlap_growth(UINT32_MAX, 1.0e12) == UINT32_MAX);
	for (double d : { 0.0, 1.0, 7.3, 64000.4, 1.0e9 }) { CHECK(world_plus_objects_overlap_growth(5000u, d) >= world_plus_objects_overlap_records(5000u, d)); }
	CHECK(world_overlap_need(OverlapWorldNeed(), 0u, 7u) == 7u);
}

// Codex P2 on #1766: the publisher reads the world's share of this frame's single overlap growth BEFORE that growth runs.
// A world growth the headroom refuses must not count: read as the size it would have reached, the world's need jumps by a
// storage that was never allocated, the objects' share shrinks, and an object the step-by-step growth admitted is refused;
// the tracked need then keeps the jump in later frames. This drives the publisher's sequence (storage after the world's
// growth -> world_overlap_need -> object share -> growth -> track) with Codex' numbers.
TEST_CASE("[GaussianSplatting][HLOD] a world overlap growth the headroom refuses changes neither the world's need nor the objects' share") {
	const uint64_t capacity = 100000u; // Allocated storage.
	const uint64_t seed = 10000u; // The world's seed rule, below its need.
	const double object = 60000.0; // One object's record estimate.
	const uint32_t world_exact = 110000u; // The world's demand this frame, above the storage.
	const uint32_t world_padded = world_demand_overlap_growth(world_exact);
	const auto refused = [](uint32_t) { return false; }; // Headroom too tight for any growth.
	const auto unlimited = [](uint32_t) { return true; };
	OverlapWorldNeed tracked;
	tracked.world_records = 40000u; // The world's need the route last sized the storage for.
	tracked.storage_records = capacity;
	for (int frame = 0; frame < 3; ++frame) {
		const uint64_t storage = world_overlap_storage_after_growth(capacity, 0u, world_exact, world_padded, refused);
		CHECK(storage == capacity);
		const uint64_t world = world_overlap_need(tracked, storage, seed);
		CHECK_MESSAGE(world == 40000u, "frame ", frame, ": the refused growth became world need ", world);
		const double share = object_share_records(double(UINT32_MAX), double(capacity), double(world));
		CHECK_MESSAGE(share >= object, "frame ", frame, ": the object (", object, " records) does not fit its share ", share);
		// The growth for world + objects is refused as well, so the storage stays; the publisher tracks what exists.
		tracked.world_records = world;
		tracked.storage_records = capacity;
	}
	// Control: the share the read-ahead rule without the headroom test gave (the size the refused growth would reach).
	const uint64_t unchecked = world_overlap_need(tracked, MAX<uint64_t>(capacity, world_padded), seed);
	CHECK(object_share_records(double(UINT32_MAX), double(capacity), double(unchecked)) < object);
	// Without a refusal nothing changes: the world's demand is read with its slack, as the grown storage was before.
	CHECK(world_overlap_storage_after_growth(capacity, 0u, world_exact, world_padded, unlimited) == world_padded);
	// Only the exact size fits: the world grows exactly, as ensure_hlod_overlap_capacity drops the slack first.
	CHECK(world_overlap_storage_after_growth(capacity, 0u, world_exact, world_padded,
				  [&](uint32_t p_records) { return p_records <= world_exact; }) == world_exact);
	// A measured overflow grows first and exactly; a world demand it already holds adds nothing (110k <= 120k), as the
	// step-by-step growth did: the world grew only when its demand exceeded the storage the overflow left.
	CHECK(world_overlap_storage_after_growth(capacity, 120000u, world_exact, world_padded, unlimited) == 120000u);
	CHECK(world_overlap_storage_after_growth(capacity, 200000u, world_exact, world_padded, unlimited) == 200000u);
	CHECK(world_overlap_storage_after_growth(capacity, 200000u, world_exact, world_padded, refused) == capacity);
}

// Codex P2 on #1766 (third): the one request of a frame and the storage the publisher reads as the world's share come from
// the same plan. A world demand the measured overflow already covers adds no slack to the request, as the step-by-step
// growth did not grow the world after the measured step; a world demand above it keeps its slack.
TEST_CASE("[GaussianSplatting][HLOD] the single overlap request asks for what the world's share assumes, and no world slack the measured overflow covers") {
	// ensure_hlod_overlap_capacity() on a storage of p_capacity: the exact size if it fits, with the slack if that fits too.
	const auto grow = [](uint64_t p_capacity, const WorldOverlapGrowthPlan &p_plan, const auto &p_fits) -> uint64_t {
		if (p_plan.exact <= p_capacity || !p_fits(p_plan.exact)) { return p_capacity; }
		return p_fits(p_plan.padded) ? MAX(p_plan.padded, p_plan.exact) : p_plan.exact;
	};
	const auto unlimited = [](uint32_t) { return true; };
	const uint64_t capacity = 100000u;
	// Codex' numbers: measured 160k covers the world's 140k (slack 210k): the storage grows to 160k, not 210k.
	{
		const WorldOverlapGrowthPlan plan = world_overlap_growth_plan(capacity, 160000u, 140000u, 210000u, unlimited);
		CHECK(plan.exact == 160000u);
		CHECK(plan.padded == 160000u);
		CHECK(plan.storage == 160000u);
		CHECK(grow(capacity, plan, unlimited) == plan.storage);
	}
	// The world above the measured overflow keeps its slack, with and without a measurement.
	for (const uint32_t measured : { 0u, 120000u, 139999u }) {
		const WorldOverlapGrowthPlan plan = world_overlap_growth_plan(capacity, measured, 140000u, 210000u, unlimited);
		CHECK(plan.exact == 140000u);
		CHECK(plan.padded == 210000u);
		CHECK(plan.storage == 210000u);
		CHECK(grow(capacity, plan, unlimited) == plan.storage);
	}
	// Only the exact world size fits: request and share agree on it.
	{
		const auto exact_only = [](uint32_t p_records) { return p_records <= 140000u; };
		const WorldOverlapGrowthPlan plan = world_overlap_growth_plan(capacity, 120000u, 140000u, 210000u, exact_only);
		CHECK(plan.storage == 140000u);
		CHECK(grow(capacity, plan, exact_only) == plan.storage);
	}
	// Nothing fits: nothing grows, and the share reads the storage that exists.
	{
		const auto refused = [](uint32_t) { return false; };
		const WorldOverlapGrowthPlan plan = world_overlap_growth_plan(capacity, 160000u, 140000u, 210000u, refused);
		CHECK(plan.storage == capacity);
		CHECK(grow(capacity, plan, refused) == plan.storage);
	}
	// A storage that already holds both asks for nothing.
	const WorldOverlapGrowthPlan held = world_overlap_growth_plan(300000u, 0u, 140000u, 210000u, unlimited);
	CHECK(held.exact == 0u);
	CHECK(held.storage == 300000u);
}

// #1472: the overlap storage of a streamed or paged world was seeded with 50 records for EVERY leaf, capped only by
// max_overlap_records. On shared-layers T0 (run 43742475749) that is the cap, 100M records = 2.9 GB of the device ledger,
// for a cut whose estimate is 2.7M; the atlas pool can only grow into what the seed leaves.
TEST_CASE("[GaussianSplatting][HLOD] the world's overlap seed follows the drawn budget, never every leaf, the former rule or the record cap (#1472)") {
	const uint32_t hard_cap = 100000000u; // The default max_overlap_records (renderer/gpu_sorting_config.h).
	auto clamped = [&](uint32_t p_records) { return MIN(p_records, hard_cap); }; // TileRenderer::clamp_hlod_overlap_records.
	auto former = [](uint32_t p_leaves) { return uint32_t(MIN<uint64_t>(uint64_t(p_leaves) * 50u, UINT32_MAX)); };
	const uint32_t t0_leaves = 4194304u;
	CHECK(clamped(former(t0_leaves)) == hard_cap);
	uint32_t previous = 0;
	for (int max_splats : { 250000, 750000, 1000000, 2000000, 4194304, 8000000, INT32_MAX }) {
		const uint64_t drawn = world_need_splats(t0_leaves, max_splats);
		const uint32_t seed = world_overlap_seed_records(t0_leaves, max_splats);
		// It follows the estimate: 3/2 of the splats the world can draw, never below the floor.
		CHECK(uint64_t(seed) == MAX<uint64_t>(drawn + drawn / 2u, WORLD_OVERLAP_SEED_FLOOR_RECORDS));
		CHECK(seed >= previous); // A larger drawn budget never seeds less.
		previous = seed;
		CHECK(seed <= former(t0_leaves)); // Never more than before.
		CHECK(clamped(seed) <= hard_cap);
		CHECK(uint64_t(clamped(seed)) * 10u < uint64_t(hard_cap)); // No longer the cap: under a tenth of it.
	}
	// A world whose former seed is below the floor keeps it exactly: nothing changes for small worlds.
	for (uint32_t leaves : { 1u, 16u, 1000u, 20000u }) {
		CHECK(world_overlap_seed_records(leaves, INT32_MAX) == leaves * 50u);
		CHECK(world_overlap_seed_records(leaves, 1) == leaves * 50u);
	}
	// In between it is the floor (Holzbank, 252326 leaves, seeded 12.6M records before).
	CHECK(world_overlap_seed_records(252326u, INT32_MAX) == uint32_t(WORLD_OVERLAP_SEED_FLOOR_RECORDS));
	CHECK(world_overlap_seed_records(0u, 1000000) == 0u);
	// Every count stays inside 32 bits, and under the cap once clamped.
	const uint32_t huge = world_overlap_seed_records(UINT32_MAX, INT32_MAX);
	CHECK(huge == 3221225470u); // 3/2 of INT32_MAX splats.
	CHECK(clamped(huge) == hard_cap);
	CHECK(world_overlap_seed_records(UINT32_MAX, 0) == uint32_t(WORLD_OVERLAP_SEED_FLOOR_RECORDS)); // max_splats <= 0 draws one splat.
}

TEST_CASE("[GaussianSplatting][HLOD] the storage asked for a refused record demand admits it under the selector's factor, next to the objects (#1472)") {
	for (double demand : { 1.0, 10.0, 16.0, 2715339.82, 8.0e7 }) {
		const uint32_t records = world_demand_overlap_records(demand, 0.0);
		CHECK(gs_hlod_runtime::kRecordAdmissionFactor * double(records) >= demand); // The selector admits the demand.
		CHECK(double(records) <= demand / gs_hlod_runtime::kRecordAdmissionFactor + 2.0); // And no more than that.
		CHECK(world_demand_overlap_records(demand, 64000.4) == records + 64001u); // The objects' reserve is held next to it.
		CHECK(world_demand_overlap_records(demand, NAN) == records);
		CHECK(world_demand_overlap_records(demand, -3.0) == records);
		CHECK(world_demand_overlap_growth(records) >= records);
	}
	// No demand asks for nothing; an absurd one saturates (the caller clamps it to the configured cap).
	CHECK(world_demand_overlap_records(0.0, 5.0) == 0u);
	CHECK(world_demand_overlap_records(-1.0, 0.0) == 0u);
	CHECK(world_demand_overlap_records(NAN, 0.0) == 0u);
	CHECK(world_demand_overlap_records(INFINITY, 0.0) == 0u);
	CHECK(world_demand_overlap_records(1.0e12, 0.0) == UINT32_MAX);
	CHECK(world_demand_overlap_growth(100u) == 150u); // The slack a measured overflow gets (grow_hlod_overlap_storage).
	CHECK(world_demand_overlap_growth(UINT32_MAX) == UINT32_MAX);
}

// The same synthetic tree as test_hlod_runtime_selection.cpp: root (2 splats) -> two interiors (2 each) -> four leaves
// (4 each), no footprint, so a cut's record estimate is its splat count: 2, 4, 10, 16 along the refinement.
static void overlap_seed_tree(GaussianSplatHlodRuntimeData &r_data) {
	r_data.nodes.resize(7);
	for (int i = 0; i < 7; ++i) {
		auto &n = r_data.nodes.write[i];
		n.bounds_center = Vector3(0, 0, -10);
		n.topology.payload_count = i < 3 ? 2 : 4;
		n.topology.geometric_error = i == 0 ? 4.0f : (i < 3 ? 2.0f : 0.0f);
		if (i < 3) {
			n.topology.first_child = i * 2 + 1;
			n.topology.child_count = 2;
		}
	}
}

// The storage is the cut's record budget (the selector admits 80 percent of it), so a seed below the view's demand does
// not overflow: it holds the cut coarse, and the measured-overflow growth never sees it. This drives the publisher's
// sequence (prepare_hlod_frame) with the real selector: grow at the safe point from the demand the last cut reported,
// clamped by the configured cap, then select with the storage as the record budget.
TEST_CASE("[GaussianSplatting][HLOD] a seed below the view's demand grows from the refused record demand, settles, and stops at the record cap (#1472)") {
	GaussianSplatHlodRuntimeData data;
	overlap_seed_tree(data);
	struct Route {
		uint32_t storage = 0;
		uint32_t hard_cap = UINT32_MAX;
		uint32_t growths = 0;
		gs_hlod_runtime::CutHistory history;
		gs_hlod_runtime::CutHistory::Result cut;
	};
	auto frame = [&](Route &r_route) {
		const uint32_t wanted = world_demand_overlap_records(r_route.cut.record_demand, 0.0);
		if (MIN(wanted, r_route.hard_cap) > r_route.storage) {
			r_route.storage = MIN(world_demand_overlap_growth(wanted), r_route.hard_cap);
			++r_route.growths;
		}
		gs_hlod_runtime::CutRequest request;
		request.frustum_enabled = false;
		request.focal_pixels = 100;
		request.tau_pixels = 1;
		request.splat_budget = 100;
		request.node_budget = 7;
		request.record_budget = double(r_route.storage);
		r_route.cut = r_route.history.select(data, request);
	};
	Route route;
	GS_NEED(route.history.reserve(7));
	route.storage = 5u; // An under-estimate: 80 percent of it admits the two interiors (4 records) and nothing finer.
	frame(route);
	CHECK(route.cut.status == gs_hlod_runtime::CutHistory::COMPLETE);
	CHECK(route.cut.selected_splats == 4);
	CHECK(route.cut.budget_bound);
	CHECK(route.cut.record_demand == doctest::Approx(10.0)); // The refinement only the record cap refused.
	for (int f = 0; f < 8; ++f) { frame(route); }
	CHECK(route.cut.selected_splats == 16); // Every leaf: the cut the quality rule asks for.
	CHECK_FALSE(route.cut.budget_bound);
	CHECK(route.cut.record_demand == 0.0);
	CHECK(route.growths >= 1u);
	CHECK(route.growths <= 3u);
	CHECK(gs_hlod_runtime::kRecordAdmissionFactor * double(route.storage) >= 16.0);
	// Settled: unchanged content never grows it again.
	const uint32_t settled = route.storage, growths = route.growths;
	for (int f = 0; f < 20; ++f) { frame(route); }
	CHECK(route.storage == settled);
	CHECK(route.growths == growths);
	// The configured cap bounds the growth: the storage stops at it, once, and the cut stays explicitly budget-bound.
	Route capped;
	GS_NEED(capped.history.reserve(7));
	capped.storage = 5u;
	capped.hard_cap = 12u;
	for (int f = 0; f < 10; ++f) { frame(capped); }
	CHECK(capped.storage == 12u);
	CHECK(capped.growths == 1u);
	CHECK(capped.cut.selected_splats == 4);
	CHECK(capped.cut.budget_bound);
	CHECK(capped.cut.record_demand == doctest::Approx(10.0));
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector] a resident world's contract clamps max_splats to its data count but keeps the view cap") {
	GaussianSplatSceneDirector::WorldSubmission submission;
	submission.gaussian_data = world_data(16);
	submission.desired_renderer_overrides[StringName("max_splats")] = int64_t(500000);
	GaussianSplatRenderer::WorldSubmissionContract contract = GaussianSplatSceneDirector::test_build_world_contract(submission, 1000000);
	CHECK(contract.max_splats == 16); // What the world can draw.
	CHECK(contract.view_max_splats == 500000); // The pool the node instances reserve from.
	// No override: the renderer's baseline is the view cap.
	GaussianSplatSceneDirector::WorldSubmission plain;
	plain.gaussian_data = world_data(16);
	contract = GaussianSplatSceneDirector::test_build_world_contract(plain, 300000);
	CHECK(contract.max_splats == 16);
	CHECK(contract.view_max_splats == 300000);
	// A world larger than the cap: both are the cap.
	GaussianSplatSceneDirector::WorldSubmission big;
	big.gaussian_data = world_data(64);
	big.desired_renderer_overrides[StringName("max_splats")] = int64_t(40);
	contract = GaussianSplatSceneDirector::test_build_world_contract(big, 1000000);
	CHECK(contract.max_splats == 40);
	CHECK(contract.view_max_splats == 40);
}

TEST_CASE("[GaussianSplatting][HLOD] an object's view demand: outside the frustum it reserves nothing; inside it is priced like a world node") {
	InstanceAsset asset;
	asset.asset_id = 5;
	asset.splat_count = 200;
	asset.chunk_count = 1;
	asset.footprint = 2.0;
	asset.bounds_radius = 0.5f;
	Projection projection;
	projection.set_perspective(70.0f, 1.0f, 0.1f, 100.0f);
	Vector<Plane> planes = projection.get_projection_planes(Transform3D());
	GS_NEED(planes.size() == 6);
	Plane frustum[6];
	for (int i = 0; i < 6; ++i) { frustum[i] = planes[i]; }
	double importance = -1.0, records = -1.0;
	CHECK_FALSE(object_view_demand(asset, Vector3(0, 0, 10), 1.0f, frustum, true, Vector3(), 400.0, 256.0, importance, records)); // Behind.
	CHECK(object_view_demand(asset, Vector3(0, 0, 10), 1.0f, frustum, false, Vector3(), 400.0, 256.0, importance, records)); // Frustum off.
	GS_NEED(object_view_demand(asset, Vector3(0, 0, -10), 1.0f, frustum, true, Vector3(), 400.0, 256.0, importance, records));
	CHECK(importance == doctest::Approx(0.5 * 400.0 / 10.0));
	CHECK(records == doctest::Approx(293.89430).epsilon(1.0e-4)); // Numeric integration over the sphere and, for the view angle, over the image.
	double near_importance = 0.0, near_records = 0.0;
	GS_NEED(object_view_demand(asset, Vector3(0, 0, -2), 1.0f, frustum, true, Vector3(), 400.0, 256.0, near_importance, near_records));
	CHECK(near_importance > importance); // Closer is more important and costs more records.
	CHECK(near_records > records);
	CHECK(near_records == doctest::Approx(1043.25569).epsilon(1.0e-4));
	// Scale enlarges the object (radius and footprint); inside the sphere the estimate stays finite.
	double scaled_importance = 0.0, scaled_records = 0.0;
	GS_NEED(object_view_demand(asset, Vector3(0, 0, -10), 2.0f, frustum, true, Vector3(), 400.0, 256.0, scaled_importance, scaled_records));
	CHECK(scaled_importance == doctest::Approx(2.0 * importance));
	double inside_importance = 0.0, inside_records = 0.0;
	GS_NEED(object_view_demand(asset, Vector3(0, 0, -0.2f), 1.0f, frustum, false, Vector3(), 400.0, 256.0, inside_importance, inside_records));
	CHECK(inside_records == doctest::Approx(80200.0)); // All splats at a quarter of the radius: 200 + 2 x 400^2 / (0.125^2 x 256).
	CHECK(std::isfinite(inside_records));
	// A displacement margin enlarges the ball; that never lowers the object's estimate, inside, on and outside the sphere.
	for (const float z : { 0.0f, -0.2f, -0.5f, -0.8f, -2.0f, -10.0f }) {
		INFO("z ", z);
		double rest_records = 0.0, moved_records = 0.0, unused = 0.0;
		GS_NEED(object_view_demand(asset, Vector3(0, 0, z), 1.0f, frustum, false, Vector3(), 400.0, 256.0, unused, rest_records));
		GS_NEED(object_view_demand(asset, Vector3(0, 0, z), 1.0f, frustum, false, Vector3(), 400.0, 256.0, unused, moved_records, 0.3));
		CHECK(moved_records >= rest_records * (1.0 - 1.0e-9));
	}
}

TEST_CASE("[GaussianSplatting][HLOD] an object never costs less than its splats at the near surface, and costs the view-wide estimate where that is higher (#1734)") {
	InstanceAsset asset;
	asset.asset_id = 5;
	asset.splat_count = 200;
	asset.chunk_count = 1;
	asset.footprint = 2.0;
	asset.bounds_radius = 0.5f;
	int near_rule = 0, view_rule = 0;
	for (const float fov : { 30.0f, 60.0f, 100.0f }) {
		Projection projection;
		projection.set_perspective(fov, 16.0f / 9.0f, 0.01f, 1000.0f);
		const Vector<Plane> planes = projection.get_projection_planes(Transform3D());
		GS_NEED(planes.size() == 6);
		const double w = gs_hlod_runtime::view_angle_factor(planes.ptr());
		for (const float scale : { 0.5f, 1.0f, 3.0f }) {
			for (int i = 0; i <= 400; ++i) { // Centre, inside, surface, next to it, up to 40 radii away.
				const double radius = 0.5 * scale, dist = double(float(0.1 * i * radius));
				const double d = MAX(dist - radius, 0.25 * radius);
				const double at_surface = 200.0 + 2.0 * scale * scale * 400.0 * 400.0 / (d * d * 256.0);
				const double over_ball = gs_hlod_runtime::estimate_overlap_records(200.0, 2.0 * scale * scale, dist, radius, 400.0, 256.0, w);
				double importance = 0.0, records = 0.0;
				GS_NEED(object_view_demand(asset, Vector3(0, 0, real_t(-dist)), scale, planes.ptr(), false, Vector3(), 400.0, 256.0, importance, records));
				if (!(records >= at_surface * (1.0 - 1.0e-6)) || records != doctest::Approx(MAX(at_surface, over_ball)).epsilon(1.0e-6)) {
					FAIL("fov ", fov, " scale ", scale, " step ", i, ": ", records, " surface ", at_surface, " ball ", over_ball);
					return;
				}
				(at_surface > over_ball ? near_rule : view_rule)++;
			}
		}
	}
	CHECK(near_rule > 100); // Both rules decide somewhere.
	CHECK(view_rule > 100);
}

TEST_CASE("[GaussianSplatting][HLOD] instance draw records name their row and chunk after the world, with T - camera in double at 1 km and 100 km") {
	LocalVector<uint64_t> ids;
	ids.push_back(10);
	ids.push_back(20);
	LocalVector<uint64_t> splats;
	splats.push_back(9000); // 3 chunks of 4096
	splats.push_back(10); // 1 chunk
	const InstanceRegion region = region_for(ids, splats, 4096u);
	GS_NEED(region.assets.size() == 2u);
	LocalVector<DrawnNodeGPU> draws;
	append_instance_draws(region, 31u, 4u, 0u, Vector3(1, 2, 3), draws);
	append_instance_draws(region, 31u, 2u, 1u, Vector3(-4, 5, -6), draws);
	GS_NEED(draws.size() == 4u);
	for (uint32_t c = 0; c < 3; ++c) {
		CHECK(draws[c].instance_id == 4u);
		CHECK(draws[c].chunk_id == 31u + c);
		CHECK(draws[c].camera_offset[0] == 1.0f);
		CHECK(draws[c].fade == 1.0f);
	}
	CHECK(draws[3].instance_id == 2u);
	CHECK(draws[3].chunk_id == 31u + 3u); // Asset 20 follows asset 10 in the region.
	CHECK(draws[3].camera_offset[2] == -6.0f);
	// T - camera: a node 1 km and 100 km from the origin, the camera a few metres from it. The offset is formed in double
	// from the float T and the precise camera, so it is exact to float rounding of the small result.
	for (double distance : { 1000.0, 100000.0 }) {
		const Vector3 t(float(distance) + 0.25f, 3.5f, -float(distance) - 0.5f);
		const double camera_abs[3] = { double(t.x) - 1.2345, double(t.y) - 2.0, double(t.z) + 3.75 };
		gs_world_frame::PreciseCoord camera;
		GS_NEED(gs_world_frame::PreciseCoord::from_doubles(camera_abs, camera));
		Vector3 offset;
		GS_NEED(instance_camera_offset(t, gs_world_frame::PreciseCoord(), camera, offset));
		CHECK(std::fabs(double(offset.x) - 1.2345) < 1.0e-6);
		CHECK(offset.y == doctest::Approx(2.0).epsilon(1e-6));
		CHECK(offset.z == doctest::Approx(-3.75).epsilon(1e-6));
		// A float subtraction of the absolute positions loses the offset at 100 km (float spacing there is ~8 mm): the
		// control shows the precise path is what keeps it.
		const float naive = float(t.x) - float(camera_abs[0]);
		if (distance > 50000.0) { CHECK(std::fabs(double(naive) - 1.2345) > 1.0e-5); }
	}
}


// G1-3 (ADR one-route section 12.7, PR-1): the objects-only HLOD bundle's route matrix (renderer/hlod_objects_only.h). Node
// instances without a world cut take the HLOD route with an empty row 0, whatever the opt-out says (owner decision OD-2);
// a submitted world without a snapshot is named, never dropped silently; without node instances nothing changes.
TEST_CASE("[GaussianSplatting][HLOD] objects-only route matrix: nodes without a world cut take the route, a dropped world is named") {
	using gs_hlod_objects_only::Inputs;
	using gs_hlod_objects_only::Plan;
	struct Row {
		bool world_route;
		uint32_t node_rows;
		bool world_submission;
		bool world_renderable;
		bool snapshot;
		const char *submission_reason;
		bool objects_only;
		const char *world_reason;
	};
	const Row matrix[] = {
		// The world path is open: it decides (with or without nodes).
		{ true, 0, true, true, true, "", false, "" },
		{ true, 8, true, true, true, "", false, "" },
		// No node instance: nothing changes, whatever the world is.
		{ false, 0, false, true, false, "", false, "" },
		{ false, 0, true, true, false, "", false, "" },
		// Node-only scene: objects-only, no world to name.
		{ false, 1, false, true, false, "", true, "" },
		{ false, 32, false, true, false, "", true, "" },
		// A world without a snapshot beside nodes: objects-only, the world named with its cause.
		{ false, 1, true, true, false, "", true, "hlod_world_without_snapshot:no_runtime_tree" },
		{ false, 4, true, true, false, "hlod_world_transform_unsupported", true, "hlod_world_without_snapshot:hlod_world_transform_unsupported" },
		// A snapshot whose submission this renderer does not own (the world path is closed).
		{ false, 2, true, true, true, "", true, "hlod_world_without_snapshot:world_submission_not_owned" },
		// A V4 paged world whose in-memory fallback the materialize RAM budget refused (MF-1): submitted, never loaded,
		// named with the guard's own reason; without a reason, as a world with no renderable payload.
		{ false, 1, true, false, false, "hlod_paged_materialize_over_ram_budget", true,
				"hlod_world_without_snapshot:hlod_paged_materialize_over_ram_budget" },
		{ false, 1, true, false, false, "", true, "hlod_world_without_snapshot:world_without_renderable_payload" },
	};
	for (uint32_t i = 0; i < sizeof(matrix) / sizeof(matrix[0]); ++i) {
		const Row &row = matrix[i];
		Inputs in;
		in.world_route = row.world_route;
		in.node_rows = row.node_rows;
		in.world_submission = row.world_submission;
		in.world_renderable = row.world_renderable;
		in.snapshot = row.snapshot;
		in.submission_reason = row.submission_reason;
		const Plan plan = gs_hlod_objects_only::plan(in);
		CHECK_MESSAGE(plan.objects_only == row.objects_only, "row ", i);
		CHECK_MESSAGE(plan.world_reason == String(row.world_reason), "row ", i, ": ", plan.world_reason);
	}
}

// PR-11a-3b-2 (N8): the route exit is pure (renderer/hlod_route_exit.h), so the mapping of every publication outcome to its
// exit, the shadow-row refusal (B3), the brake's choice and the objects-only plan of a world the route cannot serve are a
// CPU table. Mutation M7 (a route refusal treated as a shadow refusal again) and a route refusal that falls through to path
// (b) turn this case red.
TEST_CASE("[GaussianSplatting][HLOD] the route exit maps every refusal to brake, refusal or route change") {
	using gs_hlod_route_exit::BrakeAction;
	using gs_hlod_route_exit::BrakeCause;
	using gs_hlod_route_exit::Exit;
	using gs_hlod_route_exit::Outcome;
	struct ExitRow {
		Outcome outcome;
		Exit exit;
		bool shadow_unlatched;
		bool shadow_latched;
	};
	const ExitRow exits[] = {
		{ Outcome::PUBLISHED, Exit::DRAW_ROUTE, false, false },
		// Only a frame the route does not own may reach path (b).
		{ Outcome::NOT_ROUTE_OWNED, Exit::PATH_B, false, true },
		// B3: a route refusal (world_layout and every other key) is not a shadow refusal unless the rows were latched.
		{ Outcome::ROUTE_REFUSED, Exit::ROUTE_EMPTY, false, true },
		{ Outcome::SHADOW_ROWS_REFUSED, Exit::SHADOW_ROWS_REFUSAL, true, true },
		// Owner decision 9: a route-owned frame without a render target is refused, empty.
		{ Outcome::NO_RENDER_TARGET, Exit::ROUTE_EMPTY, false, true },
	};
	for (const ExitRow &row : exits) {
		const int outcome = int(row.outcome);
		CHECK_MESSAGE(int(gs_hlod_route_exit::exit_for(row.outcome)) == int(row.exit), "outcome ", outcome);
		CHECK_MESSAGE(gs_hlod_route_exit::refuses_shadow_rows(row.outcome, false, false) == row.shadow_unlatched, "outcome ", outcome);
		CHECK_MESSAGE(gs_hlod_route_exit::refuses_shadow_rows(row.outcome, true, false) == row.shadow_latched, "outcome ", outcome, " latched");
		// A refused shadow colour refuses every frame's rows.
		CHECK_MESSAGE(gs_hlod_route_exit::refuses_shadow_rows(row.outcome, false, true), "outcome ", outcome, " colour refused");
		// No route-owned outcome reaches path (b).
		if (row.outcome != Outcome::NOT_ROUTE_OWNED) {
			CHECK_MESSAGE((gs_hlod_route_exit::exit_for(row.outcome) != Exit::PATH_B), "outcome ", outcome, " falls through to path (b)");
		}
	}
	// Every brake cause has its own name (the owner table and the stat hlod_emergency_brake_reason key on it).
	HashSet<String> names;
	for (int cause = 0; cause < int(BrakeCause::COUNT); ++cause) {
		const char *name = gs_hlod_route_exit::brake_cause_name(BrakeCause(cause));
		if (name == nullptr) {
			FAIL("brake cause ", cause, " has no name");
			continue;
		}
		CHECK_MESSAGE(String(name).length() > 0, "cause ", cause);
		CHECK_MESSAGE(!names.has(String(name)), "duplicate brake cause name ", name);
		names.insert(String(name));
	}
	CHECK(names.size() == uint32_t(BrakeCause::COUNT));
	CHECK(gs_hlod_route_exit::brake_cause_name(BrakeCause::COUNT) == nullptr);
	CHECK(String(gs_hlod_route_exit::BRAKE_REASON_PREFIX) == String("hlod_emergency_brake:"));
	// The brake: hold a current contract (owner decision 8: never a stale one), else the node instances without the world
	// (never for an edited world, whose F-2 frame draws them), else empty.
	struct BrakeRow {
		bool current;
		bool nodes;
		bool edit;
		BrakeAction action;
	};
	const BrakeRow brakes[] = {
		{ true, false, false, BrakeAction::HELD },
		{ true, true, true, BrakeAction::HELD },
		{ false, true, false, BrakeAction::OBJECTS_ONLY },
		{ false, true, true, BrakeAction::EMPTY },
		{ false, false, false, BrakeAction::EMPTY },
	};
	for (const BrakeRow &row : brakes) {
		CHECK_MESSAGE(int(gs_hlod_route_exit::brake_action(row.current, row.nodes, row.edit)) == int(row.action), "current ", row.current,
				" nodes ", row.nodes, " edit ", row.edit);
	}
	CHECK(String(gs_hlod_route_exit::brake_action_name(BrakeAction::OBJECTS_ONLY)) == String("objects_only"));
	// The objects-only plan of a world the route cannot serve this frame: the nodes take the route without the world, which
	// is named as omitted (not as a world without a snapshot); without nodes nothing changes; without the flag the open world
	// route decides as before.
	gs_hlod_objects_only::Inputs in;
	in.world_route = true;
	in.node_rows = 3;
	in.world_submission = true;
	in.snapshot = true;
	CHECK_FALSE(gs_hlod_objects_only::plan(in).objects_only);
	in.edit_omits_world = true;
	const gs_hlod_objects_only::Plan omitted = gs_hlod_objects_only::plan(in);
	CHECK(omitted.objects_only);
	CHECK(omitted.world_reason == String(gs_hlod_objects_only::WORLD_OMITTED_THIS_FRAME));
	in.node_rows = 0;
	CHECK_FALSE(gs_hlod_objects_only::plan(in).objects_only);
}

// G1-3: no world floor without a world (P0 absent). The floor protects the world cut; applied to a node-only scene it would
// silently halve every object's share of the view caps.
TEST_CASE("[GaussianSplatting][HLOD] objects-only capacities: the world floor applies only when the world cut exists") {
	const uint64_t cap = 1000;
	CHECK(object_share_splats(cap) == cap - world_floor_splats(cap));
	CHECK(object_share_splats(cap, true) == object_share_splats(cap));
	CHECK(object_share_splats(cap, false) == cap);
	CHECK(object_share_records(2000.0, 1000.0, 300.0) == doctest::Approx(object_share_records(2000.0, 1000.0, 300.0, true)));
	CHECK(object_share_records(2000.0, 1000.0, 300.0, false) == doctest::Approx(1000.0));
	InstanceRegion region;
	region.row_splats = 900;
	// With a world of 0 leaves the floor still takes half of the view (the pre-PR-1 arithmetic): 500 of 900.
	CHECK(relative_capacity(0u, 1000, cap, region) == 500u);
	// P0 absent: the rows fill the view cap.
	CHECK(relative_capacity(0u, 1000, cap, region, false) == 900u);
	region.row_splats = 5000;
	CHECK(relative_capacity(0u, 1000, cap, region, false) == uint32_t(cap));
	// A world keeps its PR1b arithmetic exactly.
	region.row_splats = 900;
	CHECK(relative_capacity(400u, 1000, cap, region) == relative_capacity(400u, 1000, cap, region, true));
}

// #1811: what the render thread draws from is the scene at its frame_pre_draw. The scripts of the next frame change the scene
// while it draws; nothing of that may show before the next publication, whatever kind of change it is. And a publication
// copies what changed, not everything.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] the drawn state stands still until it is published again, and a publication copies only what changed (#1811)") {
	DirectorScene scene;
	GS_NEED(scene.init());
	const Ref<GaussianSplatAsset> asset = blob_asset(7);
	LocalVector<Ref<GSRegionOverrideState>> regions;
	HashMap<uint64_t, Ref<GSRegionOverrideState>> regions_of;
	const auto place = [](float p_x) {
		Transform3D t;
		t.origin = Vector3(p_x, 0.0f, -4.0f);
		return t;
	};
	const auto add = [&](float p_x) {
		Node3D *node = scene.add_node();
		scene.director->register_instance(node->get_instance_id(), asset, place(p_x), 1.0f, 0.0f, 0u, false, 1.0f,
				GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT, Vector3(), 1.0f, /*visible=*/true);
		Ref<GSRegionOverrideState> state;
		state.instantiate();
		scene.director->update_region_overrides(node->get_instance_id(), state);
		regions.push_back(state);
		regions_of[uint64_t(node->get_instance_id())] = state;
		return node->get_instance_id();
	};
	LocalVector<ObjectID> ids;
	for (int i = 0; i < 20; ++i) { ids.push_back(add(float(i))); }
	CHECK_MESSAGE(scene.director->test_changes_noted(scene.scenario) == 0u, "without a drawn state nobody empties the list of changes");
	Node3D *root = scene.add_node(); // Of the effector's scope, and not an object.
	Node3D *effector = scene.add_node(); // The director takes an effector only from the tree.
	const auto effect = [&](float p_x) {
		scene.director->register_sphere_effector(effector->get_instance_id(), place(p_x), 2.0f, 1.0f, 2.0f, 2.0f, true, true, false, 1.0f, 0.0f, 1u,
				GaussianSplatSceneDirector::SPHERE_EFFECTOR_SCOPE_SUBTREE, root->get_instance_id());
	};
	effect(1.0f);
	Ref<ColorGradingResource> grading;
	grading.instantiate();
	grading->set_enabled(true);
	grading->set_exposure(1.0f);
	scene.director->update_instance_color_grading(ids[2], grading);

	struct State {
		LocalVector<InstanceDataGPU> rows;
		LocalVector<InstanceGradingGPU> grading;
		LocalVector<uint64_t> keys;
		LocalVector<GaussianSplatSceneDirector::SphereEffectorSelection> effectors;
		LocalVector<RegionOverrideGPU> regions;
		uint64_t copied = 0;
		bool operator==(const State &p_other) const {
			const auto same = [](const auto &a, const auto &b) { return a.size() == b.size() && (a.is_empty() || memcmp(a.ptr(), b.ptr(), a.size() * sizeof(a[0])) == 0); };
			bool same_effectors = effectors.size() == p_other.effectors.size();
			for (uint32_t i = 0; same_effectors && i < effectors.size(); ++i) { same_effectors = effectors[i].transform == p_other.effectors[i].transform; }
			return same(rows, p_other.rows) && same(grading, p_other.grading) && same(keys, p_other.keys) && same(regions, p_other.regions) && same_effectors;
		}
	};
	const auto drawn = [&]() {
		State state;
		state.copied = scene.director->test_build_drawn_rows(scene.scenario, state.rows, state.grading, state.keys, state.effectors, state.regions);
		return state;
	};
	scene.director->test_publish_drawn_world(scene.scenario);
	State before = drawn();
	if (before.rows.size() != 21 || before.effectors.size() != 1 || before.regions.size() != 20) {
		FAIL("premise: ", before.rows.size(), " rows, ", before.effectors.size(), " effectors, ", before.regions.size(), " regions");
		scene.director->unregister_sphere_effector(effector->get_instance_id());
		return;
	}
	scene.director->test_publish_drawn_world(scene.scenario);
	CHECK_MESSAGE(drawn().copied == before.copied, "a scene at rest was copied");

	const auto changes = [&](const char *p_what, uint64_t p_most, const auto &p_change) {
		p_change();
		CHECK_MESSAGE(drawn() == before, p_what, ": the frame that is drawn changed");
		scene.director->test_publish_drawn_world(scene.scenario);
		const State after = drawn();
		CHECK_MESSAGE(!(after == before), p_what, ": the next frame does not show it");
		CHECK_MESSAGE(after.copied - before.copied <= p_most, p_what, ": ", after.copied - before.copied, " objects copied");
		before = after;
	};
	changes("a move", 1, [&]() { scene.director->update_instance_transform(ids[3], place(50.0f)); });
	changes("a colour", 1, [&]() {
		grading->set_exposure(2.0f); // The same resource with another value.
		scene.director->update_instance_color_grading(ids[2], grading, true);
	});
	changes("a hidden region", 0, [&]() { regions[4]->set_hidden(true); });
	changes("an effector", 0, [&]() { effect(2.0f); });
	changes("the end of the effector's scope", 0, [&]() {
		scene.nodes.erase(root);
		scene.root->remove_child(root);
		memdelete(root);
	});
	const Ref<GaussianSplatAsset> other = blob_asset(5);
	changes("another asset", 1, [&]() { scene.director->register_instance(ids[6], other, place(6.0f), 1.0f, 0.0f, 0u); });
	CHECK(scene.director->test_get_drawn_asset(scene.scenario, uint64_t(other->get_instance_id())).is_valid());
	// The world itself: not in the rows compared above.
	using Submission = GaussianSplatSceneDirector::WorldSubmission;
	Submission world;
	const ObjectID owner = scene.owner->get_instance_id();
	scene.director->update_world_submission_transform(owner, place(9.0f));
	scene.director->set_world_submission_casts_shadow(owner, false);
	CHECK(scene.director->test_get_drawn_world(scene.scenario, &world));
	CHECK(world.transform == Transform3D());
	CHECK(world.casts_shadow);
	scene.director->test_publish_drawn_world(scene.scenario);
	CHECK(scene.director->test_get_drawn_world(scene.scenario, &world));
	CHECK(world.transform == place(9.0f));
	CHECK_FALSE(world.casts_shadow);
	changes("a hidden object", 21, [&]() {
		scene.director->update_instance_params(ids[8], 1.0f, 0.0f, 0u, false, 1.0f, GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT, Vector3(), 1.0f, /*visible=*/false);
	});
	changes("a new object", 21, [&]() { ids.push_back(add(30.0f)); }); // The sort tags of all objects change with their number.
	changes("an object less", 21, [&]() { scene.director->unregister_instance(ids[0]); });

	scene.director->unregister_sphere_effector(effector->get_instance_id());
	// Moved, removed and added in any order: the drawn state is the scene's in the end.
	uint32_t seed = 7;
	for (int round = 0; round < 40; ++round) {
		for (int i = 0; i < 6; ++i) {
			seed = seed * 1664525u + 1013904223u;
			const uint32_t pick = 1u + (seed >> 8) % (ids.size() - 1u);
			if ((seed >> 28) < 3 && ids.size() > 8) {
				scene.director->unregister_instance(ids[pick]);
				ids.remove_at_unordered(pick);
			} else if ((seed >> 28) < 6) {
				ids.push_back(add(float(round)));
			} else {
				scene.director->update_instance_transform(ids[pick], place(float(seed % 97u)));
				Ref<ColorGradingResource> own;
				own.instantiate();
				own->set_enabled(true);
				own->set_exposure(float(seed % 13u) * 0.1f);
				scene.director->update_instance_color_grading(ids[pick], own);
				regions_of[uint64_t(ids[pick])]->whole_asset()->set_tint(Color(float(seed % 11u) * 0.1f, 0.2f, 0.3f));
				regions_of[uint64_t(ids[pick])]->whole_asset()->set_tint_strength(0.5f);
			}
		}
		scene.director->test_publish_drawn_world(scene.scenario);
		Rows live;
		LocalVector<uint64_t> live_keys;
		scene.director->test_build_hlod_instance_rows_for_scenario(scene.scenario, live.instances, live.grading, live.asset_ids, live_keys, true);
		const State state = drawn();
		const bool same = live.instances.size() == state.rows.size() && memcmp(live.instances.ptr(), state.rows.ptr(), state.rows.size() * sizeof(InstanceDataGPU)) == 0 &&
				memcmp(live_keys.ptr(), state.keys.ptr(), live_keys.size() * sizeof(uint64_t)) == 0;
		const bool same_colours = live.grading.size() == state.grading.size() &&
				memcmp(live.grading.ptr(), state.grading.ptr(), state.grading.size() * sizeof(InstanceGradingGPU)) == 0;
		CHECK_MESSAGE(same_colours, "round ", round, ": the colours belong to other objects");
		LocalVector<RegionOverrideGPU> live_regions;
		scene.director->test_collect_live_regions(scene.scenario, live_regions);
		const bool same_regions = live_regions.size() == state.regions.size() && !live_regions.is_empty() &&
				memcmp(live_regions.ptr(), state.regions.ptr(), live_regions.size() * sizeof(RegionOverrideGPU)) == 0;
		CHECK_MESSAGE(same_regions, "round ", round, ": the regions belong to other objects");
		CHECK_MESSAGE(same, "round ", round, ": ", live.instances.size(), " rows in the scene, ", state.rows.size(), " drawn");
		if (!same) { break; }
	}
}

// With a separate render thread a frame reads the regions from the drawn state, and GSRegionOverrideState::changes() says when to
// copy them. A node's property writes single values, and most writes tell the director nothing else.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] every single value of a region reaches the drawn state, also one that is given back") {
	DirectorScene scene;
	GS_NEED(scene.init());
	Ref<GSRegionOverrideState> state;
	state.instantiate();
	Dictionary region, metadata;
	region["id"] = 1;
	region["name"] = "red";
	Array regions;
	regions.push_back(region);
	metadata["regions"] = regions;
	state->set_manifest(metadata);
	const ObjectID id = scene.add_node()->get_instance_id();
	scene.director->register_instance(id, blob_asset(3), Transform3D(), 1.0f, 0.0f, 0u);
	bool layout_changed = false;
	CHECK(state->set_field("red", "opacity", 0.5f, layout_changed)); // The region's entry: from here on only its values change.
	scene.director->update_region_overrides(id, state);
	const struct {
		const char *name;
		const char *field;
		Variant value;
	} writes[] = {
		{ "a first value", "emissive", Color(4, 0, 0) },
		{ "another value", "emissive", Color(2, 0, 0) },
		{ "a value given back", "emissive", Variant() },
	};
	for (const auto &write : writes) {
		const String what = write.name;
		scene.director->test_publish_drawn_world(scene.scenario);
		CHECK(state->set_field("red", write.field, write.value, layout_changed));
		CHECK_FALSE_MESSAGE(layout_changed, what, ": the director would be told anyway");
		scene.director->test_publish_drawn_world(scene.scenario);
		LocalVector<InstanceDataGPU> rows;
		LocalVector<InstanceGradingGPU> grading;
		LocalVector<uint64_t> keys;
		LocalVector<GaussianSplatSceneDirector::SphereEffectorSelection> effectors;
		LocalVector<RegionOverrideGPU> drawn, live;
		scene.director->test_build_drawn_rows(scene.scenario, rows, grading, keys, effectors, drawn);
		scene.director->test_collect_live_regions(scene.scenario, live);
		if (live.is_empty() || drawn.size() != live.size()) { FAIL(what, ": ", drawn.size(), " region rows drawn, ", live.size(), " in the scene"); return; }
		CHECK_MESSAGE(memcmp(drawn.ptr(), live.ptr(), live.size() * sizeof(RegionOverrideGPU)) == 0, what, ": the next frame does not show it");
	}
}

// The last splat node goes and another one comes between two frames: a new world for the same scenario, and its renderer can
// have the address of the old one. The old drawn state must not pass for the new world's.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] a new world does not take over the drawn state of the one before it (#1811)") {
	DirectorScene scene;
	GS_NEED(scene.init());
	const auto place = [](float p_x) { return Transform3D(Basis(), Vector3(p_x, 0.0f, -4.0f)); };
	const Ref<GaussianSplatAsset> asset = blob_asset(3), other = blob_asset(4);
	for (int i = 0; i < 3; ++i) { scene.director->register_instance(scene.add_node()->get_instance_id(), asset, place(float(i)), 1.0f, 0.0f, 0u); }
	scene.director->test_publish_drawn_world(scene.scenario);
	scene.director->teardown_world_for_scenario(scene.scenario);
	const ObjectID id = scene.add_node()->get_instance_id();
	scene.director->register_instance(id, other, place(7.0f), 1.0f, 0.0f, 0u);
	const auto drawn_x = [&]() {
		LocalVector<InstanceDataGPU> rows;
		LocalVector<InstanceGradingGPU> grading;
		LocalVector<uint64_t> keys;
		LocalVector<GaussianSplatSceneDirector::SphereEffectorSelection> effectors;
		LocalVector<RegionOverrideGPU> regions;
		scene.director->test_publish_drawn_world(scene.scenario);
		scene.director->test_build_drawn_rows(scene.scenario, rows, grading, keys, effectors, regions);
		return rows.size() == 2 && keys[1] == uint64_t(id) ? rows[1].translation_scale[0] : -1.0f;
	};
	CHECK(drawn_x() == 7.0f);
	CHECK(scene.director->test_get_drawn_asset(scene.scenario, uint64_t(other->get_instance_id())).is_valid());
	scene.director->update_instance_transform(id, place(8.0f));
	CHECK(drawn_x() == 8.0f); // And its changes are noted from now on.
}

// Spawning and despawning for hours, with the default thread model or in a window that draws nothing.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] the list of changes for the drawn state does not grow without a frame (#1811)") {
	for (const bool with_drawn_state : { false, true }) {
		DirectorScene scene;
		GS_NEED(scene.init());
		const Ref<GaussianSplatAsset> asset = blob_asset(3);
		for (int i = 0; i < 4; ++i) { scene.director->register_instance(scene.add_node()->get_instance_id(), asset, Transform3D(), 1.0f, 0.0f, 0u); }
		if (with_drawn_state) { scene.director->test_publish_drawn_world(scene.scenario); }
		Node3D *guest = scene.add_node();
		uint32_t most = 0;
		for (int i = 0; i < 2000; ++i) {
			scene.director->register_instance(guest->get_instance_id(), asset, Transform3D(), 1.0f, 0.0f, 0u);
			scene.director->unregister_instance(guest->get_instance_id());
			most = MAX(most, scene.director->test_changes_noted(scene.scenario));
		}
		CHECK_MESSAGE(most <= (with_drawn_state ? 100u : 0u), most, " changes noted, drawn state: ", with_drawn_state);
	}
}

// The next two run on a RenderingServer with a thread of its own, as a game does with the separate thread model.
struct DrawReceiver : public Object {
	uint32_t calls = 0;
	bool rests = false;
	void connect_once() { RenderingServer::get_singleton()->connect(SNAME("frame_pre_draw"), callable_mp(this, &DrawReceiver::on_pre_draw), CONNECT_ONE_SHOT); }
	void on_pre_draw() { // `while true: await RenderingServer.frame_pre_draw`
		++calls;
		connect_once();
		if (rests) { GaussianSplatSceneDirector::rest_render_thread(); }
	}
};
static bool publication_is_last(const GaussianSplatSceneDirector *p_director) {
	List<Object::Connection> receivers;
	RenderingServer::get_singleton()->get_signal_connection_list(SNAME("frame_pre_draw"), &receivers);
	return !receivers.is_empty() && receivers.back()->get().callable.get_object() == p_director;
}
struct OwnDirector {
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	bool owns = director == nullptr;
	OwnDirector() {
		if (owns) { director = memnew(GaussianSplatSceneDirector); }
		GaussianSplatSceneDirector::keep_publication_last(); // The director may be older than this server.
	}
	~OwnDirector() {
		if (owns) { memdelete(director); }
	}
};
static void be_busy_at(uint64_t p_done) {
	OS::get_singleton()->delay_usec(60000);
	reinterpret_cast<std::atomic<bool> *>(p_done)->store(true);
}
static void render_thread_is_busy(std::atomic<bool> &r_done) {
	r_done = false;
	RenderingServer::get_singleton()->call_on_render_thread(callable_mp_static(&be_busy_at).bind(uint64_t(&r_done)));
}

TEST_CASE("[GaussianSplatting][RenderThread] a wait for the render thread is a wait, also after a late receiver of frame_pre_draw has waited (#1811)") {
	TestGaussianSplatting::GsTestThreadedRenderingServer server;
	if (!server.is_valid()) { FAIL("no threaded RenderingServer: ", server.get_failure()); return; }
	OwnDirector own;
	DrawReceiver late;
	late.rests = true;
	late.connect_once(); // After the publication: its wait comes when the frame is about to be queued.
	std::atomic<bool> done{ false };
	render_thread_is_busy(done);
	GaussianSplatSceneDirector::rest_render_thread();
	CHECK_MESSAGE(done.load(), "before any frame");
	for (int frame = 0; frame < 3; ++frame) {
		// The publication waits itself: force_draw() comes without the main loop's sync().
		render_thread_is_busy(done);
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		CHECK_MESSAGE(done.load(), "the publication, frame ", frame);
		render_thread_is_busy(done); // The frame that draw() queues now.
		GaussianSplatSceneDirector::rest_render_thread();
		CHECK_MESSAGE(done.load(), "while the frame is drawn, frame ", frame);
	}
	CHECK(late.calls == 3u);
	RenderingServer::get_singleton()->sync();
}

// The contract of a world runs on the render thread, and whoever changes the world waits for that (#1858). The render thread
// needs world_mutex to draw, so with that lock held both would wait for ever. Here the render thread asks for the lock while the
// other one waits, and gives up after two seconds: a wrong order fails by name and hangs nothing.
struct WorldRelease {
	static inline std::atomic<int> releases{ 0 }, blocked{ 0 }, elsewhere{ 0 };
	static void ask() {
		++releases;
		if (!RenderingServer::get_singleton()->is_on_render_thread()) { ++elsewhere; }
		if (!GaussianSplatSceneDirector::get_singleton()->test_world_mutex_free_within(2000)) { ++blocked; }
	}
	TestGaussianSplatting::GsTestThreadedRenderingServer server;
	OwnDirector own;
	RID scenario;
	Node *owner = memnew(Node);
	GaussianSplatSceneDirector::WorldSubmission submission;
	Ref<GaussianSplatRenderer> renderer;
	WorldRelease() {
		if (!server.is_valid()) { return; }
		scenario = RenderingServer::get_singleton()->scenario_create();
		submission.owner_id = owner->get_instance_id();
		submission.scenario = scenario;
		renderer.instantiate();
		renderer->test_during_contract = &ask;
		own.director->test_set_renderer_for_scenario(scenario, renderer);
		releases = blocked = elsewhere = 0;
	}
	~WorldRelease() {
		if (server.is_valid()) {
			own.director->release_world_submission(submission.owner_id);
			own.director->teardown_world_for_scenario(scenario);
			renderer.unref();
			RenderingServer::get_singleton()->free(scenario);
		}
		memdelete(owner);
	}
	bool submit(int p_splats) { // Another world each time.
		Ref<GaussianSplatWorld> world;
		world.instantiate();
		world->set_gaussian_data(world_data(p_splats));
		String reason;
		submission.gaussian_data = world->get_gaussian_data();
		if (world->bake_hlod() != OK || world->capture_hlod_runtime_snapshot(submission.hlod_snapshot, reason) != OK) { return false; }
		return own.director->submit_world_submission(submission);
	}
	void expect(const String &p_step) {
		CHECK_MESSAGE(releases.load() > 0, p_step, ": nothing ran on the render thread");
		CHECK_MESSAGE(elsewhere.load() == 0, p_step, ": ran on another thread");
		CHECK_MESSAGE(blocked.load() == 0, p_step, ": waits for the render thread with world_mutex held");
		releases = blocked = elsewhere = 0;
	}
};
// Until the test lets go, at most ten seconds or so. The render thread waits for a task of the pool, because only then it lets go
// of the lock of its command queue. Otherwise the next one who asks the render thread for something hangs in that call.
static void hold_render_thread(uint64_t p_go_on) {
	struct Hold {
		std::atomic<bool> *go_on;
		std::atomic<bool> taken{ false };
	} hold{ reinterpret_cast<std::atomic<bool> *>(p_go_on) };
	const WorkerThreadPool::TaskID task = WorkerThreadPool::get_singleton()->add_native_task([](void *p_hold) {
		Hold *held = static_cast<Hold *>(p_hold);
		held->taken = true;
		const uint64_t end = OS::get_singleton()->get_ticks_msec() + 10000;
		while (!held->go_on->load() && OS::get_singleton()->get_ticks_msec() < end) { OS::get_singleton()->delay_usec(1000); }
	}, &hold, true);
	while (!hold.taken.load()) { OS::get_singleton()->delay_usec(100); } // By another thread: this one would run it itself, with the lock.
	WorkerThreadPool::get_singleton()->wait_for_task_completion(task);
}
struct GameThread { // A thread of the game, or of the loader.
	std::function<void()> work;
	std::atomic<bool> done{ false };
	Thread thread;
	explicit GameThread(std::function<void()> p_work) :
			work(std::move(p_work)) {
		thread.start([](void *p_self) { GameThread *self = static_cast<GameThread *>(p_self); self->work(); self->done = true; }, this);
	}
	~GameThread() {
		if (thread.is_started()) { thread.wait_to_finish(); }
	}
};
static void take_world_away(WorldRelease &r_test) { r_test.own.director->release_world_submission(r_test.submission.owner_id); }

// Keep these runtime edits in memory and restore builtin/override status as well as the value.
struct SortSetting {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	String key;
	Variant saved;
	int order;
	explicit SortSetting(const String &p_key) :
			key(p_key), saved(ps->get_setting(key)), order(ps->has_setting(key) ? ps->get_order(key) : -1) {}
	~SortSetting() {
		ps->set_setting(key, saved);
		if (order >= 0) { ps->set_order(key, order); }
		ps->emit_signal("settings_changed");
	}
};

TEST_CASE("[GaussianSplatting][RenderThread] sorting strategy changes publish a complete snapshot before the next render-thread read") {
	WorldRelease test;
	if (!test.server.is_valid()) { FAIL("no threaded RenderingServer: ", test.server.get_failure()); return; }
	ProjectSettings *ps = ProjectSettings::get_singleton();
	GS_NEED(ps);
	SortSetting algorithm("rendering/gaussian_splatting/sorting/force_algorithm");
	SortSetting history("rendering/gaussian_splatting/sorting/history_size");
	using Algorithm = SortingStrategyConfig::ForcedAlgorithm;
	const auto read = [&](Algorithm p_algorithm, uint32_t p_history) {
		SortingStrategyConfig observed;
		CHECK(test.renderer->_run_contract_on_render_thread([&]() {
			observed = SortingStrategyConfig::load_from_project_settings();
			return OK;
		}, true) == OK);
		test.expect("read strategy");
		CHECK(observed.force_algorithm == p_algorithm);
		CHECK(observed.history_size == p_history);
	};
	ps->set_setting(algorithm.key, int(Algorithm::RADIX));
	ps->set_setting(history.key, 71);
	ps->emit_signal("settings_changed");
	// The next edit is still in progress. A lazy refresh on the render thread
	// would combine its first field with the last published history size.
	ps->set_setting(algorithm.key, int(Algorithm::BITONIC));
	read(Algorithm::RADIX, 71);
	ps->set_setting(history.key, 97);
	ps->emit_signal("settings_changed");
	read(Algorithm::BITONIC, 97);
	CHECK(SortingStrategyConfig::load_from_project_settings().force_algorithm == Algorithm::BITONIC);
	// A script edits a setting and creates the first splat node in the same call: settings_changed is
	// still queued when the renderer initializes, but its sorter has to see the edit.
	ps->set_setting(algorithm.key, int(Algorithm::RADIX));
	ps->set_setting(history.key, 83);
	test.renderer->initialize();
	read(Algorithm::RADIX, 83);
}

TEST_CASE("[GaussianSplatting][RenderThread] sorting reload never changes live GPU settings on the caller or after a refusal") {
	WorldRelease test;
	if (!test.server.is_valid()) { FAIL("no threaded RenderingServer: ", test.server.get_failure()); return; }
	GS_NEED(ProjectSettings::get_singleton());
	SortSetting strict(GPUSortingConfig::STRICT_GLOBAL_SORT_PATH);
	const GPUSortingConfig saved = g_gpu_sorting_config;
	strict.ps->set_setting(strict.key, !saved.strict_global_sort);

	const uint64_t timeout = test.renderer->test_get_render_thread_dispatch_timeout_usec();
	test.renderer->test_set_render_thread_dispatch_timeout_usec(10000);
	std::atomic<bool> go_on{ false };
	RenderingServer::get_singleton()->call_on_render_thread(callable_mp_static(&hold_render_thread).bind(uint64_t(&go_on)));
	test.renderer->reload_gpu_sorting_config_from_project_settings();
	CHECK(g_gpu_sorting_config.strict_global_sort == saved.strict_global_sort);
	CHECK(WorldRelease::releases.load() == 0);
	go_on = true;
	RenderingServer::get_singleton()->sync();
	CHECK(g_gpu_sorting_config.strict_global_sort == saved.strict_global_sort);
	CHECK(WorldRelease::releases.load() == 0);
	test.renderer->test_set_render_thread_dispatch_timeout_usec(timeout);

	test.renderer->reload_gpu_sorting_config_from_project_settings();
	test.expect("main thread requests sorting reload");
	CHECK(g_gpu_sorting_config.strict_global_sort != saved.strict_global_sort);
	strict.ps->set_setting(strict.key, saved.strict_global_sort);
	{ GameThread loader([&]() { test.renderer->reload_gpu_sorting_config_from_project_settings(); }); }
	test.expect("game worker requests sorting reload");
	CHECK(g_gpu_sorting_config.strict_global_sort == saved.strict_global_sort);
	g_gpu_sorting_config = saved;
}

TEST_CASE("[GaussianSplatting][RenderThread] the GPU data of a world goes on the render thread, and nobody waits for that with world_mutex held (#1858)") {
	WorldRelease test;
	if (!test.server.is_valid()) { FAIL("no threaded RenderingServer: ", test.server.get_failure()); return; }
	(void)test.submit(16); // Without a device the renderer refuses every world. It has let go of the old one by then.
	test.expect("a world is set");
	(void)test.submit(24);
	test.expect("another world is set");
	for (const bool from_a_thread : { false, true }) {
		// A world that was accepted before its renderer came: only so there is one to take away without a device.
		test.own.director->test_set_renderer_for_scenario(test.scenario, Ref<GaussianSplatRenderer>());
		if (!test.submit(16)) { FAIL("a world without a renderer is refused"); return; }
		test.own.director->test_set_renderer_for_scenario(test.scenario, test.renderer);
		WorldRelease::releases = 0;
		if (from_a_thread) {
			GameThread loader([&]() { take_world_away(test); });
		} else {
			take_world_away(test);
		}
		test.expect(from_a_thread ? "a thread of the game takes the world away" : "the node leaves");
	}
	test.own.director->test_set_renderer_for_scenario(test.scenario, test.renderer);
	test.own.director->teardown_world_for_scenario(test.scenario);
	test.expect("the scenario ends");
}

TEST_CASE("[GaussianSplatting][RenderThread] a new world is refused while the render thread does not release the old one (#1858)") {
	WorldRelease test;
	if (!test.server.is_valid()) { FAIL("no threaded RenderingServer: ", test.server.get_failure()); return; }
	const uint64_t timeout = test.renderer->test_get_render_thread_dispatch_timeout_usec();
	test.renderer->test_set_render_thread_dispatch_timeout_usec(10000);
	std::atomic<bool> go_on{ false };
	RenderingServer::get_singleton()->call_on_render_thread(callable_mp_static(&hold_render_thread).bind(uint64_t(&go_on)));
	WorldRelease::releases = 0;
	// From a thread of the game: the main thread waits for the render thread before it submits, and has no limit there.
	bool accepted = true;
	{ GameThread loader([&]() { accepted = test.submit(16); }); }
	CHECK_FALSE(accepted);
	CHECK(test.renderer->get_resource_state().hlod_snapshot.is_null());
	CHECK_MESSAGE(test.renderer->get_resource_state().hlod_world_admissions == 0u, "some of the new world was installed");
	CHECK_MESSAGE(WorldRelease::releases.load() == 0, "the render thread was not held");
	go_on = true;
	RenderingServer::get_singleton()->sync();
	CHECK_MESSAGE(test.renderer->get_resource_state().hlod_world_admissions == 0u, "a refused world was installed later");
	CHECK_MESSAGE(WorldRelease::releases.load() == 0, "something of a refused world ran later");
	test.renderer->test_set_render_thread_dispatch_timeout_usec(timeout);
}

struct DirectContract { // What the main thread does with the "safe" model: it is on the render thread already.
	GaussianSplatRenderer *renderer;
	std::function<Error()> work;
	std::atomic<bool> go_on{ false };
	static void hold_then_run(uint64_t p_self) {
		DirectContract *self = reinterpret_cast<DirectContract *>(p_self);
		hold_render_thread(uint64_t(&self->go_on));
		if (self->work) { self->renderer->_run_contract_on_render_thread(self->work, true); }
	}
};
TEST_CASE("[GaussianSplatting][RenderThread] a world contract that comes too late is refused, or runs in its place before the next one (#1858)") {
	WorldRelease test;
	if (!test.server.is_valid()) { FAIL("no threaded RenderingServer: ", test.server.get_failure()); return; }
	const uint64_t timeout = test.renderer->test_get_render_thread_dispatch_timeout_usec();
	String order;
	const auto contract = [&](const char *p_name) { return [&order, p_name]() { order += p_name; return OK; }; };
	for (const bool direct : { false, true }) {
		order = "";
		DirectContract next{ test.renderer.ptr(), nullptr };
		if (direct) { next.work = contract("next "); }
		RenderingServer::get_singleton()->call_on_render_thread(callable_mp_static(&DirectContract::hold_then_run).bind(uint64_t(&next)));
		test.renderer->test_set_render_thread_dispatch_timeout_usec(10000);
		CHECK(test.renderer->_run_contract_on_render_thread(contract("set "), true) == ERR_BUSY);
		CHECK(test.renderer->_run_contract_on_render_thread(contract("clear "), false) == OK);
		CHECK_MESSAGE(order.is_empty(), "the render thread was not held");
		CHECK(test.renderer->has_unfinished_contract());
		test.renderer->test_set_render_thread_dispatch_timeout_usec(timeout);
		next.go_on = true;
		if (!direct) { CHECK(test.renderer->_run_contract_on_render_thread(contract("next "), true) == OK); }
		RenderingServer::get_singleton()->sync();
		CHECK_MESSAGE(order == "clear next ", String(direct ? "on the render thread itself: " : "through the queue: "), order);
	}
}

TEST_CASE("[GaussianSplatting][RenderThread] two threads with a contract for one renderer each wait for their own (#1858)") {
	WorldRelease test;
	if (!test.server.is_valid()) { FAIL("no threaded RenderingServer: ", test.server.get_failure()); return; }
	const Error answers[] = { ERR_FILE_EOF, ERR_TIMEOUT };
	for (int round = 0; round < 5; ++round) {
		std::atomic<bool> go_on{ false };
		RenderingServer::get_singleton()->call_on_render_thread(callable_mp_static(&hold_render_thread).bind(uint64_t(&go_on)));
		std::atomic<int> wrong{ 0 };
		const auto ask = [&](Error p_answer) {
			std::shared_ptr<std::atomic<bool>> ran = std::make_shared<std::atomic<bool>>(false);
			const Error answer = test.renderer->_run_contract_on_render_thread([ran, p_answer]() {
				OS::get_singleton()->delay_usec(20000);
				ran->store(true);
				return p_answer;
			}, true);
			if (answer != p_answer || !ran->load()) { ++wrong; }
		};
		{
			GameThread first([&]() { ask(answers[0]); }), second([&]() { ask(answers[1]); });
			OS::get_singleton()->delay_usec(10000);
			go_on = true;
		}
		RenderingServer::get_singleton()->sync();
		CHECK_MESSAGE(wrong.load() == 0, "a caller went on with the answer of another one, round ", round);
	}
}

// What a submission would restore later is read from the renderer. While the world before is still to be cleared there, that
// would be this world, and it would come back.
TEST_CASE("[GaussianSplatting][RenderThread] a world is not submitted to a renderer that has yet to clear the last one (#1858)") {
	WorldRelease test;
	if (!test.server.is_valid()) { FAIL("no threaded RenderingServer: ", test.server.get_failure()); return; }
	const uint64_t timeout = test.renderer->test_get_render_thread_dispatch_timeout_usec();
	test.own.director->test_set_renderer_for_scenario(test.scenario, Ref<GaussianSplatRenderer>());
	if (!test.submit(16)) { FAIL("a world without a renderer is refused"); return; }
	RenderingServer::get_singleton()->sync();
	test.own.director->test_set_renderer_for_scenario(test.scenario, test.renderer);
	std::atomic<bool> go_on{ false };
	RenderingServer::get_singleton()->call_on_render_thread(callable_mp_static(&hold_render_thread).bind(uint64_t(&go_on)));
	test.renderer->test_set_render_thread_dispatch_timeout_usec(10000);
	WorldRelease::releases = 0;
	{ GameThread loader([&]() { take_world_away(test); }); }
	CHECK_MESSAGE(test.renderer->has_unfinished_contract(), "the render thread was not held");
	test.renderer->test_set_render_thread_dispatch_timeout_usec(timeout);
	bool accepted = true;
	{
		GameThread loader([&]() { accepted = test.submit(24); });
		for (int i = 0; i < 1000 && !loader.done.load(); ++i) { OS::get_singleton()->delay_usec(1000); }
		go_on = true;
	}
	RenderingServer::get_singleton()->sync();
	CHECK_FALSE(accepted);
	CHECK_MESSAGE(test.own.director->is_world_waiting(test.submission.owner_id), "the world does not come back by itself");
	CHECK_MESSAGE(WorldRelease::releases.load() == 1, "a contract was built on a world that was about to go");
}

// A thread of the game takes a world away while frames go on. Each stands for a frame here: it must find the world whole or
// gone, never released on the GPU and still named, because the thread would then drop the world while the frame reads it.
struct FrameLook {
	static inline std::atomic<int> after{ 0 }, half_way{ 0 };
	static void look(uint64_t p_renderer) {
		if (WorldRelease::releases.load() == 0) { return; }
		++after;
		if (reinterpret_cast<GaussianSplatRenderer *>(p_renderer)->get_resource_state().hlod_snapshot.is_valid()) { ++half_way; }
	}
};
TEST_CASE("[GaussianSplatting][RenderThread] no frame begins while a thread of the game takes a world away (#1858)") {
	WorldRelease test;
	if (!test.server.is_valid()) { FAIL("no threaded RenderingServer: ", test.server.get_failure()); return; }
	for (int round = 0; round < 10; ++round) {
		// As above; and the renderer gets the world by hand, which it refuses without a device.
		test.own.director->test_set_renderer_for_scenario(test.scenario, Ref<GaussianSplatRenderer>());
		if (!test.submit(16)) { FAIL("a world without a renderer is refused"); return; }
		RenderingServer::get_singleton()->sync();
		test.renderer->get_resource_state().hlod_snapshot = test.submission.hlod_snapshot;
		test.own.director->test_set_renderer_for_scenario(test.scenario, test.renderer);
		WorldRelease::releases = FrameLook::after = FrameLook::half_way = 0;
		{
			GameThread loader([&]() { take_world_away(test); });
			while (!loader.done.load()) {
				RenderingServer::get_singleton()->call_on_render_thread(callable_mp_static(&FrameLook::look).bind(uint64_t(test.renderer.ptr())));
				OS::get_singleton()->delay_usec(50);
			}
		}
		RenderingServer::get_singleton()->call_on_render_thread(callable_mp_static(&FrameLook::look).bind(uint64_t(test.renderer.ptr())));
		RenderingServer::get_singleton()->sync();
		CHECK_MESSAGE(FrameLook::after.load() > 0, "no frame came after the contract had begun");
		CHECK_MESSAGE(FrameLook::half_way.load() == 0, "a frame found a world that was half taken away, round ", round);
	}
}

// A thread of the game changes a setting while a frame is drawn. The renderer gets it between two frames, not in the middle (#1877).
TEST_CASE("[GaussianSplatting][RenderThread] a setting that a thread of the game changes is not written while a frame is drawn (#1877)") {
	WorldRelease test;
	if (!test.server.is_valid()) { FAIL("no threaded RenderingServer: ", test.server.get_failure()); return; }
	test.own.director->test_set_renderer_for_scenario(test.scenario, Ref<GaussianSplatRenderer>()); // Without a device it would refuse the world.
	if (!test.submit(16)) { FAIL("a world without a renderer is refused"); return; }
	test.own.director->test_set_renderer_for_scenario(test.scenario, test.renderer);
	RenderingServer::get_singleton()->sync();
	const float before = test.renderer->get_resource_state().hlod_tau_px;
	GaussianSplatSceneDirector::WorldSettings settings;
	settings.hlod_tau_px = before + 3.0f;
	std::atomic<bool> go_on{ false };
	RenderingServer::get_singleton()->call_on_render_thread(callable_mp_static(&hold_render_thread).bind(uint64_t(&go_on)));
	bool taken = false;
	{ GameThread loader([&]() { taken = test.own.director->update_world_submission_settings(test.submission.owner_id, settings); }); }
	CHECK(taken);
	CHECK_MESSAGE(test.renderer->get_resource_state().hlod_tau_px == before, "it was written while the frame was drawn");
	go_on = true;
	RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
	CHECK_MESSAGE(test.renderer->get_resource_state().hlod_tau_px == before + 3.0f, "the next frame does not have it");
}

// A loading screen turns the render loop off and frees the level at once, while the last frame is still drawn. The device frees
// nothing for another thread, so whatever the renderer frees there is lost (#1877).
struct RendererEnd {
	static inline std::atomic<int> ends{ 0 }, elsewhere{ 0 }, beside_frame{ 0 }, blocked{ 0 };
	static inline std::atomic<bool> frame_done{ false };
	static void look() {
		++ends;
		if (!RenderingServer::get_singleton()->is_on_render_thread()) { ++elsewhere; }
		if (!frame_done.load()) { ++beside_frame; }
		// A frame needs this lock. Whoever waits for the render thread with it held stops the game for ever.
		if (!GaussianSplatSceneDirector::get_singleton()->test_world_mutex_free_within(2000)) { ++blocked; }
	}
	RendererEnd() {
		ends = elsewhere = beside_frame = blocked = 0;
		GaussianSplatRenderer::test_on_teardown = &look;
	}
	~RendererEnd() { GaussianSplatRenderer::test_on_teardown = nullptr; }
};
TEST_CASE("[GaussianSplatting][RenderThread] a renderer ends on the render thread and after the frame, also while the render loop is off (#1877)") {
	for (const bool loop : { true, false }) {
		for (const bool from_a_thread : { false, true }) {
			for (const String &way : { String("the last reference goes"), String("the scenario ends"), String("the world is no longer used") }) {
				WorldRelease test;
				if (!test.server.is_valid()) { FAIL("no threaded RenderingServer: ", test.server.get_failure()); return; }
				const String what = vformat("%s, %s, loop %s", way,
						from_a_thread ? "a thread of the game" : "main thread", loop ? "on" : "off");
				Ref<GaussianSplatRenderer> last = test.renderer;
				test.renderer.unref();
				const bool director_has_it = way != "the last reference goes";
				if (director_has_it) {
					last.unref();
				} else {
					test.own.director->test_set_renderer_for_scenario(test.scenario, Ref<GaussianSplatRenderer>());
				}
				RendererEnd look;
				RendererEnd::frame_done = false;
				RenderingServer::get_singleton()->call_on_render_thread(callable_mp_static(&hold_render_thread).bind(uint64_t(&RendererEnd::frame_done)));
				RenderingServer::get_singleton()->set_render_loop_enabled(loop);
				{
					GameThread frame([]() {
						OS::get_singleton()->delay_usec(100000);
						RendererEnd::frame_done = true;
					});
					const auto end = [&]() {
						last.unref();
						if (way == "the scenario ends") { test.own.director->teardown_world_for_scenario(test.scenario); }
						if (way == "the world is no longer used") { test.own.director->try_prune_world_if_unused(test.scenario); }
					};
					if (from_a_thread) {
						GameThread loader(end);
					} else {
						end();
					}
				}
				RenderingServer::get_singleton()->sync();
				RenderingServer::get_singleton()->set_render_loop_enabled(true);
				CHECK_MESSAGE(RendererEnd::ends.load() == 1, what, ": ", RendererEnd::ends.load(), " renderers ended");
				CHECK_MESSAGE(RendererEnd::elsewhere.load() == 0, what, ": on another thread");
				CHECK_MESSAGE(RendererEnd::beside_frame.load() == 0, what, ": beside the frame");
				CHECK_MESSAGE(RendererEnd::blocked.load() == 0, what, ": waits for the render thread with world_mutex held");
			}
		}
	}
}

// A frame that is being drawn writes the strings, lists and dictionaries that a query copies: that crashed the engine (#1030).
// Every public query of the renderer that returns such values has to wait for the frame first.
TEST_CASE("[GaussianSplatting][RenderThread] a query of the renderer's statistics waits for the frame that is being drawn (#1030)") {
	TestGaussianSplatting::GsTestThreadedRenderingServer server;
	if (!server.is_valid()) { FAIL("no threaded RenderingServer: ", server.get_failure()); return; }
	OwnDirector own;
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	const struct {
		String name;
		void (*ask)(const Ref<GaussianSplatRenderer> &);
	} queries[] = {
		{ "get_render_stats", [](const Ref<GaussianSplatRenderer> &r) { (void)r->get_render_stats(); } },
		{ "get_last_sort_metrics", [](const Ref<GaussianSplatRenderer> &r) { (void)r->get_last_sort_metrics(); } },
		{ "get_sort_metrics_history", [](const Ref<GaussianSplatRenderer> &r) { (void)r->get_sort_metrics_history(); } },
		{ "get_runtime_diagnostic_snapshot", [](const Ref<GaussianSplatRenderer> &r) { (void)r->get_runtime_diagnostic_snapshot(); } },
		{ "get_monitor_streaming_snapshot", [](const Ref<GaussianSplatRenderer> &r) { (void)r->get_monitor_streaming_snapshot(); } },
		{ "get_binning_debug_counters", [](const Ref<GaussianSplatRenderer> &r) { (void)r->get_binning_debug_counters(); } },
		{ "get_overflow_stats", [](const Ref<GaussianSplatRenderer> &r) { (void)r->get_overflow_stats(); } },
		{ "get_pipeline_trace_snapshot", [](const Ref<GaussianSplatRenderer> &r) { (void)r->get_pipeline_trace_snapshot(); } },
		{ "get_pipeline_trace_json", [](const Ref<GaussianSplatRenderer> &r) { (void)r->get_pipeline_trace_json(); } },
		{ "dump_pipeline_trace_to_file", [](const Ref<GaussianSplatRenderer> &r) { (void)r->dump_pipeline_trace_to_file(String()); } },
	};
	std::atomic<bool> done{ false };
	for (const auto &query : queries) {
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw")); // From here on a frame may be drawn.
		render_thread_is_busy(done);
		const uint64_t waits = GaussianSplatSceneDirector::test_waits_for_render_thread();
		query.ask(renderer);
		// Counted, too: a query can take longer than the thread is busy, or meet it on its way, and then only looks as if it waited.
		CHECK_MESSAGE(GaussianSplatSceneDirector::test_waits_for_render_thread() == waits + 1, query.name);
		CHECK_MESSAGE(done.load(), query.name);
	}
	RenderingServer::get_singleton()->sync();
}

// Writes into every dictionary and list below p_value, and names each in r_paths.
static void write_everywhere(const Variant &p_value, const String &p_path, Vector<String> &r_paths) {
	if (p_value.get_type() == Variant::DICTIONARY) {
		Dictionary dictionary = p_value;
		const Array keys = dictionary.keys();
		for (int i = 0; i < keys.size(); ++i) { write_everywhere(dictionary[keys[i]], p_path + "/" + String(keys[i]), r_paths); }
		dictionary["written_by_a_script"] = true;
		r_paths.push_back(p_path);
	} else if (p_value.get_type() == Variant::ARRAY) {
		Array array = p_value;
		for (int i = 0; i < array.size(); ++i) { write_everywhere(array[i], p_path + "/" + itos(i), r_paths); }
		array.push_back("written_by_a_script");
		r_paths.push_back(p_path);
	}
}

static void find_written(const Variant &p_value, const String &p_path, Vector<String> &r_paths) {
	if (p_value.get_type() == Variant::DICTIONARY) {
		const Dictionary dictionary = p_value;
		if (dictionary.has("written_by_a_script")) { r_paths.push_back(p_path); }
		const Array keys = dictionary.keys();
		for (int i = 0; i < keys.size(); ++i) { find_written(dictionary[keys[i]], p_path + "/" + String(keys[i]), r_paths); }
	} else if (p_value.get_type() == Variant::ARRAY) {
		const Array array = p_value;
		if (array.has("written_by_a_script")) { r_paths.push_back(p_path); }
		for (int i = 0; i < array.size(); ++i) { find_written(array[i], p_path + "/" + itos(i), r_paths); }
	}
}

// A script may keep what it got, and even write into it. A later frame must not write into the same dictionary or list, on
// whatever level. The two that need a sorter and a streamed world have their own checks: below, and in
// test_hlod_page_store_streamer.cpp.
TEST_CASE("[GaussianSplatting] the statistics of a renderer share no dictionary or list with it (#1030)") {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	const StringName interval("rendering/gaussian_splatting/diagnostics/summary_interval_frames");
	struct RestoreSetting {
		ProjectSettings *ps;
		StringName key;
		Variant saved;
		~RestoreSetting() { ps->set_setting(key, saved); }
	} restore{ ps, interval, ps->get_setting(interval, 600) };
	ps->set_setting(interval, 1); // A summary after every frame.
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	renderer->test_finalize_frame_metrics();
	const struct {
		String name;
		Dictionary (*ask)(const Ref<GaussianSplatRenderer> &);
		Vector<String> needed; // Without these the test would prove nothing.
	} queries[] = {
		{ "stats", [](const Ref<GaussianSplatRenderer> &r) { return r->get_render_stats(); },
				{ "stats/telemetry", "stats/production_metrics", "stats/production_metrics_validation", "stats/perf_gate" } },
		{ "snapshot", [](const Ref<GaussianSplatRenderer> &r) { return r->get_runtime_diagnostic_snapshot(); },
				{ "snapshot/telemetry", "snapshot/production_metrics", "snapshot/production_metrics_validation", "snapshot/perf_gate",
						"snapshot/production_metrics_summaries/0", "snapshot/error_statistics/last_error_context" } },
	};
	for (const auto &query : queries) {
		Vector<String> written, found;
		write_everywhere(query.ask(renderer), query.name, written);
		for (const String &path : query.needed) { CHECK_MESSAGE(written.has(path), path, " is missing"); }
		find_written(query.ask(renderer), query.name, found);
		CHECK_MESSAGE(found.is_empty(), "shared: ", String(", ").join(found));
	}
}

TEST_CASE("[GaussianSplatting] the metrics of a sorter share no dictionary with it (#1030)") {
	SortingMetricsCollector collector;
	collector.record_fallback("a");
	SortingMetrics kept = collector.get_metrics();
	collector.record_fallback("a");
	CHECK(int(kept.fallback_reason_counts.get("a", 0)) == 1);
	kept.fallback_reason_counts["written_by_a_script"] = true;
	CHECK_FALSE(collector.get_metrics().fallback_reason_counts.has("written_by_a_script"));
	CHECK(int(collector.get_metrics().fallback_reason_counts.get("a", 0)) == 2);
}

TEST_CASE("[GaussianSplatting][RenderThread] a receiver that connects again during every emission does not stay behind the publication (#1811)") {
	TestGaussianSplatting::GsTestThreadedRenderingServer server;
	if (!server.is_valid()) { FAIL("no threaded RenderingServer: ", server.get_failure()); return; }
	OwnDirector own;
	DrawReceiver loop;
	loop.connect_once();
	CHECK_FALSE(publication_is_last(own.director)); // The first time it is late.
	for (int frame = 0; frame < 4; ++frame) {
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		GaussianSplatSceneDirector::on_scene_processed(); // As at the end of SceneTree::process().
		CHECK_MESSAGE(publication_is_last(own.director), "before frame ", frame + 1);
	}
	CHECK(loop.calls == 4u);
}

// Receivers of a signal are called in the order in which they connected, and nodes write their poses in frame_pre_draw.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] the drawn state is published after a node that connected later has written (#1811)") {
	DirectorScene scene;
	GS_NEED(scene.init());
	RenderingServer *rs = RenderingServer::get_singleton();
	GS_NEED(rs != nullptr);
	SphereEffector3D *effector = memnew(SphereEffector3D);
	scene.root->add_child(effector);
	List<Object::Connection> receivers;
	rs->get_signal_connection_list(SNAME("frame_pre_draw"), &receivers);
	const Object *last = receivers.is_empty() ? nullptr : receivers.back()->get().callable.get_object();
	bool connected = false;
	for (const Object::Connection &receiver : receivers) { connected = connected || receiver.callable.get_object() == effector; }
	scene.root->remove_child(effector);
	memdelete(effector);
	CHECK(connected);
	CHECK(last == scene.director);
}

// G1-3: the director's P0-absent rows. Row 0 is an empty identity row (asset 0, key 0, no wind, no effectors) with or
// without a world submission; without the mode, no world submission still means no rows (the world path is unchanged).
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] objects-only rows: an empty row 0 before the node rows, with or without a world") {
	DirectorScene scene;
	GS_NEED(scene.init());
	Ref<GaussianSplatAsset> asset = blob_asset(7);
	const uint64_t asset_id = uint64_t(asset->get_instance_id());
	for (uint32_t i = 0; i < 3; ++i) {
		Node3D *node = scene.add_node();
		Transform3D t;
		t.origin = Vector3(float(i), 0.0f, -4.0f);
		scene.director->register_instance(node->get_instance_id(), asset, t, 1.0f, 0.0f, 0u, false, 1.0f,
				GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT, Vector3(), 1.0f, /*visible=*/true);
	}
	for (bool with_world : { true, false }) {
		if (!with_world) { scene.director->release_world_submission(scene.owner->get_instance_id()); }
		Rows rows;
		LocalVector<uint64_t> keys;
		scene.director->test_build_hlod_instance_rows_for_scenario(scene.scenario, rows.instances, rows.grading, rows.asset_ids, keys, true);
		if (rows.count() != 4 || keys.size() != 4 || rows.asset_ids.size() != 4 || rows.grading.size() != 4) {
			FAIL("with_world=", with_world, ": expected 4 parallel rows, got ", rows.count(), "/", keys.size(), "/", rows.asset_ids.size());
			return;
		}
		CHECK(rows.asset_ids[0] == WORLD_ASSET_ID);
		CHECK(keys[0] == 0u);
		CHECK(rows.instances[0].ids[0] == 0u);
		CHECK(rows.instances[0].translation_scale[3] == 1.0f);
		CHECK(rows.instances[0].params[2] == 0.0f); // No wind intensity on the empty row.
		CHECK(rows.instances[0].effect_params[0] == 0.0f); // No effectors.
		for (uint32_t r = 1; r < 4; ++r) {
			CHECK(rows.asset_ids[r] == asset_id);
			CHECK(keys[r] == uint64_t(scene.nodes[r - 1]->get_instance_id()));
		}
		// The region packs the node asset once; the rows are admissible with zero world nodes.
		LocalVector<uint64_t> assets;
		LocalVector<uint64_t> splats;
		assets.push_back(asset_id);
		splats.push_back(7);
		const InstanceRegion region = region_for(assets, splats, 4096u, &rows);
		const char *reason = rows_refusal(rows, 0u, region);
		CHECK_MESSAGE(reason == nullptr, "with_world=", with_world, " reason=", reason ? reason : "");
		// Without the mode: rows only with a world submission (unchanged world path).
		Rows world_rows;
		LocalVector<uint64_t> world_keys;
		scene.rows(world_rows, world_keys);
		CHECK(world_rows.count() == (with_world ? 4u : 0u));
	}
}

// One-route PR-4: a node outside the camera frustum keeps its HLOD row (it can cast into a light view), while every other
// consumer sees it exactly as before the split: not visible. A frustum flip invalidates like a visibility flip.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] a frustum-culled node keeps its HLOD row and stays hidden elsewhere") {
	DirectorScene scene;
	GS_NEED(scene.init());
	Ref<GaussianSplatAsset> asset = blob_asset(7);
	for (uint32_t i = 0; i < 2; ++i) {
		Node3D *node = scene.add_node();
		Transform3D t;
		t.origin = Vector3(float(i), 0.0f, -4.0f);
		scene.director->register_instance(node->get_instance_id(), asset, t, 1.0f, 0.0f, 0u, true, 1.0f,
				GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT, Vector3(), 1.0f, /*visible=*/true);
	}
	const ObjectID culled = scene.nodes[1]->get_instance_id();
	auto row_count = [&]() {
		Rows rows;
		LocalVector<uint64_t> keys;
		scene.director->test_build_hlod_instance_rows_for_scenario(scene.scenario, rows.instances, rows.grading, rows.asset_ids, keys, true);
		return rows.count();
	};
	GaussianSplatSceneDirector::InstanceSubmission submission;
	CHECK(row_count() == 3);
	const uint64_t generation = scene.director->test_instance_generation_for_scenario(scene.scenario);
	scene.director->set_instance_frustum_culled(culled, true);
	CHECK(scene.director->test_instance_generation_for_scenario(scene.scenario) != generation);
	CHECK(row_count() == 3); // Still a row: the light views can list it.
	if (!scene.director->get_instance_submission(culled, &submission)) {
		FAIL("the culled node lost its submission");
		return;
	}
	CHECK_FALSE(submission.visible); // Every other consumer: hidden, as before the split.
	const uint64_t culled_generation = scene.director->test_instance_generation_for_scenario(scene.scenario);
	scene.director->set_instance_frustum_culled(culled, true); // No flip: no invalidation.
	CHECK(scene.director->test_instance_generation_for_scenario(scene.scenario) == culled_generation);
	scene.director->set_instance_frustum_culled(culled, false);
	CHECK(scene.director->get_instance_submission(culled, &submission));
	CHECK(submission.visible);
	// Scene visibility still removes the row (tree, parent, max distance).
	scene.director->update_instance_params(culled, 1.0f, 0.0f, 0u, true, 1.0f, GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT,
			Vector3(), 1.0f, /*visible=*/false);
	CHECK(row_count() == 2);
}

// Owner decision 34: a frustum flip invalidates the canonical consumers (which draw `visible && !frustum_culled`) exactly
// as before, but not the HLOD asset generation, so a camera pan rebuilds no bundle and the off-screen shadow route keeps a
// current bundle with no main view. A scene-visibility change (tree, parent, max distance) and an asset change still bump
// both generations.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] a frustum flip bumps the canonical asset generation, not the HLOD one") {
	DirectorScene scene;
	GS_NEED(scene.init());
	Ref<GaussianSplatAsset> asset = blob_asset(7);
	Node3D *node = scene.add_node();
	const ObjectID id = node->get_instance_id();
	Transform3D t;
	t.origin = Vector3(0.0f, 0.0f, -4.0f);
	auto reg = [&](const Ref<GaussianSplatAsset> &p_asset) {
		scene.director->register_instance(id, p_asset, t, 1.0f, 0.0f, 0u, true, 1.0f,
				GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT, Vector3(), 1.0f, /*visible=*/true);
	};
	reg(asset);
	auto hlod = [&]() { return scene.director->test_instance_asset_generation_for_scenario(scene.scenario); };
	auto canonical = [&]() { return scene.director->test_instance_canonical_asset_generation_for_scenario(scene.scenario); };
	auto rows = [&]() { return scene.director->test_instance_generation_for_scenario(scene.scenario); };
	if (hlod() == 0 || canonical() == 0) {
		FAIL("no world for the scenario");
		return;
	}
	// Frustum flip, both directions: canonical and row generations move, the HLOD asset generation does not.
	for (bool culled : { true, false }) {
		const uint64_t h = hlod(), c = canonical(), r = rows();
		scene.director->set_instance_frustum_culled(id, culled);
		CHECK_MESSAGE(hlod() == h, "culled=", culled);
		CHECK_MESSAGE(canonical() != c, "culled=", culled);
		CHECK_MESSAGE(rows() != r, "culled=", culled);
	}
	// No flip: nothing moves.
	{
		const uint64_t h = hlod(), c = canonical(), r = rows();
		scene.director->set_instance_frustum_culled(id, false);
		CHECK(hlod() == h);
		CHECK(canonical() == c);
		CHECK(rows() == r);
	}
	// Scene visibility (the node folds tree, parent and max distance into `visible`): both move.
	for (bool visible : { false, true }) {
		const uint64_t h = hlod(), c = canonical();
		scene.director->update_instance_params(id, 1.0f, 0.0f, 0u, true, 1.0f, GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT,
				Vector3(), 1.0f, visible);
		CHECK_MESSAGE(hlod() != h, "visible=", visible);
		CHECK_MESSAGE(canonical() != c, "visible=", visible);
	}
	// Asset change: both move.
	{
		const uint64_t h = hlod(), c = canonical();
		reg(blob_asset(9));
		CHECK(hlod() != h);
		CHECK(canonical() != c);
	}
	// Unregistering the instance (its asset released): both move.
	{
		const uint64_t h = hlod(), c = canonical();
		scene.director->unregister_instance(id);
		CHECK(hlod() != h);
		CHECK(canonical() != c);
	}
}

// PR-11a-3c1 (review m2): the object admission's arithmetic, one boundary per term. live + tables + new sort + scratch
// must not exceed the limit: each case sits exactly on the limit (admitted) and one byte over it (refused) through one term.
TEST_CASE("[GaussianSplatting][HLOD] object admission charges tables, sort growth and scratch against the limit, and refuses overflow (PR-11a-3c1)") {
	using namespace gs_hlod_budget;
	ObjectAdmissionInputs in;
	in.limit = 14000;
	in.live_bytes = 6000;
	in.owned_cap = 1u << 20;
	in.candidate_bundle_bytes = 1500; // Tables 500 over the 1000-byte retained atlas.
	in.retained_atlas_bytes = 1000;
	in.sort_bytes = 4000; // 10 bytes per element.
	in.sort_capacity = 400;
	in.needed_sort_capacity = 500; // A new sort of 500 elements next to the old one (PR-11a-3c2): 5000 bytes.
	in.scratch_bytes_per_record = 100;
	in.old_region_records = 10;
	in.new_region_records = 35; // 25 added records = 2500 bytes.
	ObjectAdmission a = admit_registered_objects(in);
	CHECK(a.new_bytes == 500 + 5000 + 2500);
	CHECK(a.required_bytes == 14000);
	CHECK(a.admitted);
	CHECK(object_admission_refusal_reason(a) == nullptr);
	SUBCASE("tables") {
		in.candidate_bundle_bytes += 1;
		a = admit_registered_objects(in);
		CHECK(a.required_bytes == 14001);
		CHECK_FALSE(a.admitted);
		CHECK(String(object_admission_refusal_reason(a)) == String(INSTANCE_OVER_ROUTE_BUDGET));
	}
	SUBCASE("sort growth") {
		in.needed_sort_capacity += 1; // One more element: 10 bytes.
		a = admit_registered_objects(in);
		CHECK(a.required_bytes == 14010);
		CHECK_FALSE(a.admitted);
		in.needed_sort_capacity = in.sort_capacity; // No growth: the 5000 bytes of a new sort fewer.
		CHECK(admit_registered_objects(in).required_bytes == 9000);
	}
	SUBCASE("scratch") {
		in.new_region_records += 1;
		a = admit_registered_objects(in);
		CHECK(a.required_bytes == 14100);
		CHECK_FALSE(a.admitted);
		in.new_region_records = 5; // Fewer records than before: no scratch.
		CHECK(admit_registered_objects(in).required_bytes == 11500);
	}
	SUBCASE("live bytes") {
		in.live_bytes += 1;
		CHECK_FALSE(admit_registered_objects(in).admitted);
	}
	SUBCASE("malformed or overflowing inputs refuse") {
		ObjectAdmissionInputs bad = in;
		bad.candidate_bundle_bytes = bad.retained_atlas_bytes - 1; // A candidate smaller than the atlas it keeps.
		CHECK(admit_registered_objects(bad).required_bytes == UINT64_MAX);
		CHECK_FALSE(admit_registered_objects(bad).admitted);
		bad = in;
		bad.candidate_bundle_bytes = bad.owned_cap + 1; // Over the HLOD-owned cap.
		CHECK_FALSE(admit_registered_objects(bad).admitted);
		bad = in;
		bad.scratch_bytes_per_record = UINT64_MAX / 2; // Scratch multiplication overflows.
		CHECK(admit_registered_objects(bad).required_bytes == UINT64_MAX);
		bad = in;
		bad.live_bytes = UINT64_MAX - 100; // live + new overflows.
		bad.limit = UINT64_MAX;
		CHECK(admit_registered_objects(bad).required_bytes == UINT64_MAX);
		CHECK_FALSE(admit_registered_objects(bad).admitted);
	}
	CHECK(sort_rebuild_bytes(4000, 0, 500) == 0); // Nothing allocated yet: nothing to scale.
	CHECK(sort_rebuild_bytes(4001, 400, 401) == 401u * 11u); // The whole new sort, rounded up per element.
	CHECK(sort_rebuild_bytes(4000, 400, 400) == 0); // Inside the capacity: nothing.
}

TEST_CASE("[GaussianSplatting][HLOD] the splat reserve is a quarter above the need, padded and capped, and a validated world cut replaces the half floor (PR-11a-3c2)") {
	// K_res = max(need, min(pad(ceil(need x 5/4)), max(C, need))).
	CHECK(SPLAT_RESERVE_NUMERATOR * 4u == SPLAT_RESERVE_DENOMINATOR * 5u);
	CHECK(splat_reserve(1000u, 1000000u) == 2048u); // ceil(1250) padded to the next power of two.
	CHECK(splat_reserve(1000u, 1000000u) == GaussianSplatting::get_sort_padding(1250u).padded_elements);
	CHECK(splat_reserve(1000u, 1500u) == 1500u); // Capped by the view's cap ...
	CHECK(splat_reserve(1000u, 1000u) == 1000u);
	CHECK(splat_reserve(2000u, 1500u) == 2000u); // ... but never below the need.
	CHECK(splat_reserve(0u, 1000000u) == 256u); // An empty need still reserves one sort workgroup.
	for (uint64_t need : { 1ull, 7ull, 255ull, 256ull, 257ull, 4095ull, 100000ull, 999999ull }) {
		for (uint64_t cap : { 1ull, 300ull, 5000ull, 2000000ull }) {
			const uint64_t k = splat_reserve(need, cap);
			CHECK(k >= need);
			CHECK(k <= MAX(cap, need));
			if (cap >= 2 * need + 512) {
				CHECK(k >= (need * 5 + 3) / 4); // The quarter fits under a roomy cap.
			}
		}
	}
	// The need is the relative capacity: the reserved tail is not counted (the tail is placed from the capacity).
	InstanceRegion region;
	region.row_splats = 300;
	region.reserved_records = 1u << 20;
	CHECK(reserve_need(5000u, 1000, 1000000u, region, true, 40u) == relative_capacity(5000u, 1000, 1000000u, region, true, 40u));

	// Objects first, the world's validated coarsest cut as the floor (plan section 2.2, C-M5).
	CHECK(world_keep_splats(1000u, WORLD_MIN_UNKNOWN) == 500u); // Not validated yet: the half floor.
	CHECK(object_share_splats(1000u, true, WORLD_MIN_UNKNOWN) == 500u);
	CHECK(object_share_splats(1000u, true, 40u) == 960u); // A small cut leaves the objects more than half ...
	CHECK(object_share_splats(1000u, true, 800u) == 200u); // ... a large one less than half (the control).
	CHECK(object_share_splats(1000u, true, 5000u) == 0u); // Never below zero.
	CHECK(object_share_splats(1000u, false, 800u) == 1000u); // No world: the whole cap.
	region.reserved_records = 0;
	region.row_splats = 2000;
	CHECK(relative_capacity(5000u, 1000, 1000u, region, true, 40u) == 1000u); // World 1000 + objects 960, capped at C.
	CHECK(relative_capacity(5000u, 100, 1000u, region, true, 40u) == 1000u);
	CHECK(relative_capacity(5000u, 100, 1000u, region, true, 800u) == 300u); // World 100 + objects 200.
	CHECK(relative_capacity(5000u, 100, 1000u, region, true, WORLD_MIN_UNKNOWN) == 600u); // World 100 + objects 500.
}

} // namespace TestHlodWorldInstances
