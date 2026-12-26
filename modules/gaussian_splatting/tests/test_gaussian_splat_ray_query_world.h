#pragma once

// GaussianSplatSceneDirector::intersect_ray() against an HLOD splat world, and the leaf cache behind it. Needs a SceneTree,
// but no RenderingDevice.

#include "test_gaussian_splat_ray_query.h"

#include "../core/gaussian_splat_ray_world_cache.h"
#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_splat_world_io.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/os/os.h"

#if defined(TESTS_ENABLED)

namespace TestGaussianSplatRayQueryWorld {

using TestGaussianSplatRayQuery::make_data;
using TestGaussianSplatRayQuery::make_splat;
using TestGaussianSplatRayQuery::Scene;

using Cache = GaussianSplatRayWorldCache;
using Splats = Vector<Gaussian>;

constexpr uint64_t FULL_LIMIT = uint64_t(Cache::MAX_LIMIT_MB) << 20;

// A two-level snapshot by hand: a root over p_leaves, in payload order. Boxes hold their splats to exactly 3 sigma, as the
// baker writes them. Positions are absolute, as a resident snapshot holds them.
inline Ref<GaussianSplatHlodRuntimeData> make_snapshot(const Vector<Splats> &p_leaves) {
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	snapshot.instantiate();
	Splats all;
	Vector3 world_low(INFINITY, INFINITY, INFINITY);
	Vector3 world_high(-INFINITY, -INFINITY, -INFINITY);
	const auto make_node = [](const Vector3 &p_low, const Vector3 &p_high) {
		GaussianSplatHlodRuntimeData::Node node;
		const Vector3 middle = (p_low + p_high) * 0.5f;
		const double center[3] = { middle.x, middle.y, middle.z };
		gs_world_frame::PreciseCoord::from_doubles(center, node.precise_center);
		node.topology.aabb_min = p_low - middle;
		node.topology.aabb_max = p_high - middle;
		return node;
	};
	snapshot->nodes.push_back(GaussianSplatHlodRuntimeData::Node());
	for (const Splats &leaf : p_leaves) {
		Vector3 low(INFINITY, INFINITY, INFINITY);
		Vector3 high(-INFINITY, -INFINITY, -INFINITY);
		for (const Gaussian &g : leaf) {
			const Basis axes(g.rotation);
			for (int axis = 0; axis < 3; axis++) {
				const real_t extent = 3.0f * (axes.rows[axis] * g.scale).length();
				low[axis] = MIN(low[axis], g.position[axis] - extent);
				high[axis] = MAX(high[axis], g.position[axis] + extent);
			}
		}
		GaussianSplatHlodRuntimeData::Node node = make_node(low, high);
		node.topology.parent = 0;
		node.topology.payload_first = all.size();
		node.topology.payload_count = leaf.size();
		snapshot->nodes.push_back(node);
		all.append_array(leaf);
		world_low = world_low.min(low);
		world_high = world_high.max(high);
	}
	GaussianSplatHlodRuntimeData::Node root = make_node(world_low, world_high);
	root.topology.first_child = 1;
	root.topology.child_count = p_leaves.size();
	snapshot->nodes.write[0] = root;
	snapshot->leaf_count = all.size();
	if (make_data(all)->capture_save_snapshot(snapshot->leaves) != OK) {
		FAIL("The hand-made snapshot must capture its splats.");
	}
	return snapshot;
}

// Random splats in a slab, deterministic. Coordinates are multiples of 1/1024, so the baker keeps every position exact.
inline Splats random_splats(int p_count, uint64_t p_seed) {
	RandomPCG random(p_seed);
	const auto unit = [&random]() { return real_t(random.randf() * 2.0 - 1.0); };
	Splats splats;
	splats.resize(p_count);
	for (int i = 0; i < p_count; i++) {
		const Vector3 position = (Vector3(unit() * 10, unit() * 10, unit() * 2) * 1024).round() / 1024;
		const Vector3 scale(0.02f + 0.06f * Math::abs(float(unit())), 0.02f + 0.06f * Math::abs(float(unit())), 0.02f + 0.06f * Math::abs(float(unit())));
		const Quaternion rotation = Quaternion(Vector3(unit(), unit(), unit() + 2).normalized(), unit() * 3);
		splats.write[i] = make_splat(position, 0.2f + 0.4f * Math::abs(float(unit())), scale, rotation);
	}
	return splats;
}

inline Ref<GaussianSplatWorld> bake(const Splats &p_splats) {
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(make_data(p_splats));
	return world->bake_hlod() == OK ? world : Ref<GaussianSplatWorld>();
}

struct WorldScene : Scene {
	Node3D *owner = nullptr;
	Cache *cache = nullptr;
	String file;

	WorldScene() {
		cache = director->get_ray_world_cache();
		if (root) {
			owner = memnew(Node3D);
			root->add_child(owner);
			nodes.push_back(owner->get_instance_id());
		}
	}
	~WorldScene() {
		cache->_test_hold_loading(false);
		if (owner) {
			director->release_world_submission(owner->get_instance_id());
		}
		cache->wait_until_idle();
		if (!file.is_empty()) {
			DirAccess::remove_absolute(file);
		}
	}

	bool submit(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, const Ref<GSRegionOverrideState> &p_regions = Ref<GSRegionOverrideState>(),
			float p_opacity = 1.0f) {
		GaussianSplatSceneDirector::WorldSubmission submission;
		submission.owner_id = owner->get_instance_id();
		submission.scenario = world->get_scenario();
		submission.hlod_snapshot = p_snapshot;
		submission.gaussian_data = make_data({ make_splat(Vector3()) });
		submission.bounds = AABB(Vector3(-50, -50, -50), Vector3(100, 100, 100));
		submission.transform = owner->get_global_transform();
		submission.region_overrides = p_regions;
		submission.desired_renderer_overrides[StringName("opacity_multiplier")] = p_opacity;
		return director->submit_world_submission(submission);
	}

	// The paged form of a baked world: no splat of it is in memory.
	Ref<GaussianSplatHlodRuntimeData> page_out(const Ref<GaussianSplatWorld> &p_baked) {
		file = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_ray_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		if (p_baked->save_hlod_paged(file) != OK) {
			return snapshot;
		}
		Error error = OK;
		ResourceFormatLoaderGaussianSplatWorld loader;
		Ref<GaussianSplatWorld> paged = loader.load(file, "", &error);
		String reason;
		if (error == OK && paged.is_valid()) {
			paged->capture_hlod_runtime_snapshot(snapshot, reason);
		}
		return snapshot.is_valid() && snapshot->is_paged() ? snapshot : Ref<GaussianSplatHlodRuntimeData>();
	}

	// Loads everything in p_region, as a loading screen would.
	Error load(const AABB &p_region = AABB(Vector3(-100, -100, -100), Vector3(200, 200, 200))) {
		Error error = director->prepare_ray_query_region(world, p_region);
		for (int i = 0; i < 100 && error == ERR_BUSY; i++) {
			cache->wait_until_idle();
			error = director->prepare_ray_query_region(world, p_region);
		}
		return error;
	}
};

#define RAY_WORLD_SCENE(m_scene)                                             \
	WorldScene m_scene;                                                      \
	if (!m_scene.is_ready()) {                                               \
		FAIL("The case needs the SceneTree's root window and its World3D."); \
		return;                                                              \
	}
#define RAY_WORLD_NEED(m_condition)                   \
	if (!(m_condition)) {                             \
		FAIL("requirement failed: ", #m_condition);   \
		return;                                       \
	}

struct Expected {
	bool hit = false;
	bool near_tie = false; // The sum passes within rounding of the threshold: either answer would do.
	double parameter = 0.0;
	Vector3 splat_position;
};

// The answer by testing every splat with its inverse covariance, without any box or index.
inline Expected brute_force(const Splats &p_splats, const Vector3 &p_from, const Vector3 &p_to) {
	struct Passed {
		double t;
		double alpha;
		int splat;
		bool operator<(const Passed &p_other) const { return t < p_other.t; }
	};
	Vector<Passed> passed;
	const Vector3 direction = p_to - p_from;
	for (int i = 0; i < p_splats.size(); i++) {
		const Gaussian &g = p_splats[i];
		// Cheap reject far outside the cut-off; everything near is tested in full.
		const Vector3 offset = p_from - g.position;
		const real_t reach = 4.0f * MAX(g.scale.x, MAX(g.scale.y, g.scale.z));
		if (offset.cross(direction).length_squared() > reach * reach * direction.length_squared()) {
			continue;
		}
		const Basis axes(g.rotation);
		const Basis precision = axes * Basis::from_scale(Vector3(1, 1, 1) / (g.scale * g.scale)) * axes.transposed();
		const double t = -double(offset.dot(precision.xform(direction))) / double(direction.dot(precision.xform(direction)));
		const Vector3 nearest = offset + direction * t;
		const double q = nearest.dot(precision.xform(nearest));
		const double alpha = MIN(double(g.opacity), 0.99) * Math::exp(-0.5 * q);
		if (t >= 0 && t <= 1 && q <= 11.08252716 && alpha > 1.0 / 255.0) {
			passed.push_back({ t, alpha, i });
		}
	}
	passed.sort();
	Expected expected;
	double transmittance = 1.0;
	for (const Passed &item : passed) {
		transmittance *= 1.0 - item.alpha;
		expected.near_tie = expected.near_tie || Math::abs(transmittance - 0.5) < 1e-3;
		if (transmittance <= 0.5) {
			expected.hit = true;
			expected.parameter = item.t;
			expected.splat_position = p_splats[item.splat].position;
			break;
		}
	}
	return expected;
}

TEST_CASE("[GaussianSplatting][RayQuery][World][SceneTree] Resident and paged worlds give what testing every splat gives") {
	const Splats splats = random_splats(40000, 20261215);
	const Ref<GaussianSplatWorld> baked = bake(splats);
	RAY_WORLD_NEED(baked.is_valid());
	Ref<GaussianSplatHlodRuntimeData> resident;
	String reason;
	RAY_WORLD_NEED(baked->capture_hlod_runtime_snapshot(resident, reason) == OK);
	for (const bool paged : { false, true }) {
		CAPTURE(paged);
		RAY_WORLD_SCENE(scene);
		const Ref<GaussianSplatHlodRuntimeData> snapshot = paged ? scene.page_out(baked) : resident;
		RAY_WORLD_NEED(snapshot.is_valid());
		RAY_WORLD_NEED(scene.submit(snapshot));
		CHECK(scene.load() == OK);
		CHECK(scene.cache->get_stats().leaves > 2);

		RandomPCG random(7);
		const auto unit = [&random]() { return real_t(random.randf() * 2.0 - 1.0); };
		int hits = 0;
		int misses = 0;
		int wrong = 0;
		for (int ray = 0; ray < 200; ray++) {
			// Every third ray only grazes the slab's rim, so misses occur too.
			const real_t spread = ray % 3 == 0 ? 11.0f : 9.0f;
			const Vector3 from(unit() * spread, unit() * spread, 12);
			const Vector3 to = from + Vector3(unit() * 4, unit() * 4, ray % 5 == 0 ? -12.5f : -24.0f);
			const Expected expected = brute_force(splats, from, to);
			if (expected.near_tie) {
				continue;
			}
			const bool hit = scene.pick(from, to);
			(expected.hit ? hits : misses)++;
			bool same = hit == expected.hit && !scene.result->is_partial();
			if (same && hit) {
				const int index = scene.result->get_splat_index();
				same = Math::abs(double(scene.result->get_distance()) - expected.parameter * (to - from).length()) < 1e-3 &&
						scene.result->get_collider() == scene.owner && scene.result->is_rest_pose_only() && index >= 0 &&
						resident->gaussian(index).position == expected.splat_position;
			}
			wrong += same ? 0 : 1;
		}
		CHECK(wrong == 0);
		CHECK(hits > 50);
		CHECK(misses > 20);
	}
}

// A wall of opaque splats at z = p_z with a hole around (0, 0), split into two leaves at y = 0.
inline Vector<Splats> wall_with_hole(real_t p_z) {
	Splats lower;
	Splats upper;
	for (int x = -12; x <= 12; x++) {
		for (int y = -12; y <= 12; y++) {
			if (Math::abs(x) <= 2 && Math::abs(y) <= 2) {
				continue;
			}
			(y < 0 ? lower : upper).push_back(make_splat(Vector3(x * 0.25f, y * 0.25f, p_z), 0.95f, Vector3(0.1f, 0.1f, 0.02f)));
		}
	}
	return { lower, upper };
}

TEST_CASE("[GaussianSplatting][RayQuery][World][SceneTree] World and objects cover each other, and a hole lets the ray through") {
	RAY_WORLD_SCENE(scene);
	RAY_WORLD_NEED(scene.submit(make_snapshot(wall_with_hole(0))));
	CHECK(scene.load() == OK);
	GaussianSplatNode3D *behind = scene.add({ make_splat(Vector3(), 1.0f, Vector3(3, 3, 0.1f)) }, Vector3(0, 0, -4));

	CHECK(scene.pick_z(1.5, 1.5)); // The wall covers the object.
	CHECK(scene.result->get_collider() == scene.owner);
	CHECK(scene.result->get_position().is_equal_approx(Vector3(1.5, 1.5, 0)));
	CHECK(scene.result->get_distance() == doctest::Approx(10.0));
	CHECK(scene.pick_z()); // Through the hole.
	CHECK(scene.result->get_collider() == behind);
	CHECK_FALSE(scene.result->is_partial());
	CHECK(scene.pick(Vector3(1.5, 1.5, -10), Vector3(1.5, 1.5, 10))); // From behind the object is first.
	CHECK(scene.result->get_collider() == behind);

	GaussianSplatNode3D *front = scene.add({ make_splat(Vector3(), 1.0f, Vector3(3, 3, 0.1f)) }, Vector3(0, 0, 4));
	CHECK(scene.pick_z(1, 1));
	CHECK(scene.result->get_collider() == front);

	// Faint splats of an object and of the world add up: 0.3 in front, then 0.95.
	front->set_visible(false);
	scene.add({ make_splat(Vector3(), 0.3f) }, Vector3(2, 2, 4));
	scene.parameters->set_alpha_threshold(0.96);
	CHECK(scene.pick_z(2, 2));
	CHECK(scene.result->get_collider() == scene.owner);
	scene.parameters->set_alpha_threshold(0.5);
}

TEST_CASE("[GaussianSplatting][RayQuery][World][SceneTree] Visibility, pick_layer, mask and exclude apply to the world") {
	RAY_WORLD_SCENE(scene);
	GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
	scene.root->add_child(node);
	scene.nodes.push_back(node->get_instance_id());
	scene.owner = node; // Submitted by hand below, so no route setting decides the case.
	RAY_WORLD_NEED(scene.submit(make_snapshot(wall_with_hole(0))));
	CHECK(scene.load() == OK);
	GaussianSplatNode3D *behind = scene.add({ make_splat(Vector3()) }, Vector3(2, 2, -4));

	CHECK(node->get_pick_layer() == 1u);
	CHECK(scene.pick_z(2, 2));
	CHECK(scene.result->get_collider() == node);
	node->set_pick_layer(1u << 3);
	scene.parameters->set_pick_mask(1);
	CHECK(scene.pick_z(2, 2));
	CHECK(scene.result->get_collider() == behind);
	scene.parameters->set_pick_mask(1u << 3);
	CHECK(scene.pick_z(2, 2));
	CHECK(scene.result->get_collider() == node);
	scene.parameters->set_pick_mask(UINT32_MAX);

	TypedArray<Node> exclude;
	exclude.push_back(node);
	scene.parameters->set_exclude(exclude);
	CHECK(scene.pick_z(2, 2));
	CHECK(scene.result->get_collider() == behind);
	// An excluded world leaves nothing open either, loaded or not.
	RAY_WORLD_NEED(scene.submit(make_snapshot(wall_with_hole(0))));
	CHECK(scene.pick_z(2, 2));
	CHECK_FALSE(scene.result->is_partial());
	scene.parameters->set_exclude(TypedArray<Node>());
	CHECK(scene.load() == OK);

	node->set_visible(false);
	CHECK(scene.pick_z(2, 2));
	CHECK(scene.result->get_collider() == behind);
	node->set_visible(true);
	CHECK(scene.pick_z(2, 2));
	CHECK(scene.result->get_collider() == node);
}

TEST_CASE("[GaussianSplatting][RayQuery][World][SceneTree] A leaf that is not loaded makes the answer partial, later the same ray is exact") {
	RAY_WORLD_SCENE(scene);
	GaussianSplatNode3D *behind = scene.add({ make_splat(Vector3()) }, Vector3(2, 2, -4));
	RAY_WORLD_NEED(scene.submit(make_snapshot(wall_with_hole(0))));

	// The loader stands still, so this shows that the query does not wait for it.
	scene.cache->_test_hold_loading(true);
	for (int i = 0; i < 3; i++) {
		CHECK(scene.pick_z(2, 2));
		CHECK(scene.result->is_partial());
		CHECK(scene.result->get_collider() == behind);
	}
	CHECK(scene.cache->get_stats().waiting == 1); // Asked once, and only for the leaf on the ray.
	CHECK_FALSE(scene.pick(Vector3(2, 2, 10), Vector3(2, 2, 1))); // Ends before the leaf.
	CHECK_FALSE(scene.result->is_partial());
	CHECK(scene.pick(Vector3(2, 2, -10), Vector3(2, 2, 10))); // The leaf is behind the hit.
	CHECK_FALSE(scene.result->is_partial());

	scene.cache->_test_hold_loading(false);
	scene.cache->wait_until_idle();
	CHECK(scene.cache->get_stats().leaves == 1);
	CHECK(scene.pick_z(2, 2));
	CHECK_FALSE(scene.result->is_partial());
	CHECK(scene.result->get_collider() == scene.owner);
	CHECK(scene.result->get_distance() == doctest::Approx(10.0));
	scene.pick_z(2, -2); // The other leaf is still missing.
	CHECK(scene.result->is_partial());
}

TEST_CASE("[GaussianSplatting][RayQuery][World][SceneTree] A package that cannot be read leaves the answer partial and says so") {
	RAY_WORLD_SCENE(scene);
	const Ref<GaussianSplatWorld> baked = bake(random_splats(2000, 3));
	RAY_WORLD_NEED(baked.is_valid());
	const Ref<GaussianSplatHlodRuntimeData> snapshot = scene.page_out(baked);
	RAY_WORLD_NEED(snapshot.is_valid());
	RAY_WORLD_NEED(scene.submit(snapshot));
	RAY_WORLD_NEED(DirAccess::remove_absolute(scene.file) == OK);

	ERR_PRINT_OFF;
	CHECK(scene.load() == ERR_FILE_CANT_READ);
	ERR_PRINT_ON;
	CHECK_FALSE(scene.pick_z(1, 1));
	CHECK(scene.result->is_partial());
	CHECK(scene.cache->get_stats().waiting == 0); // No retry storm.
	CHECK(scene.cache->get_stats().used_bytes == 0);
	CHECK(scene.cache->get_stats().reserved_bytes == 0);
}

TEST_CASE("[GaussianSplatting][RayQuery][World][SceneTree] A moved, turned and scaled world is hit where it is now") {
	RAY_WORLD_SCENE(scene);
	// Long on x, at x = 2 in the world's own space.
	RAY_WORLD_NEED(scene.submit(make_snapshot({ { make_splat(Vector3(2, 0, 0), 1.0f, Vector3(0.3f, 0.05f, 0.05f)) } })));
	CHECK(scene.load() == OK);
	CHECK(scene.pick_z(2.3, 0));
	const uint64_t loads = scene.cache->get_stats().loads;

	// No frame and no transform notification in between. A quarter turn around z and twice the size: long on y at (1, 4).
	scene.owner->set_transform(Transform3D(Basis(Vector3(0, 0, 1), Math::PI / 2).scaled(Vector3(2, 2, 2)), Vector3(1, 0, 3)));
	CHECK_FALSE(scene.pick_z(2.3, 0));
	CHECK_FALSE(scene.result->is_partial());
	CHECK(scene.pick_z(1, 4.6));
	CHECK(scene.result->get_position().is_equal_approx(Vector3(1, 4.6, 3)));
	CHECK(scene.result->get_distance() == doctest::Approx(7.0));
	CHECK_FALSE(scene.pick_z(1.6, 4));
	CHECK(scene.cache->get_stats().loads == loads); // The leaves do not depend on the placement.

	// The region of prepare_ray_query_region() is global, too: where the splat was authored there is nothing any more.
	RAY_WORLD_NEED(scene.submit(make_snapshot({ { make_splat(Vector3(2, 0, 0), 1.0f, Vector3(0.3f, 0.05f, 0.05f)) } })));
	CHECK(scene.cache->get_stats().leaves == 0);
	CHECK(scene.load(AABB(Vector3(1.5, -0.5, -0.5), Vector3(1, 1, 1))) == OK);
	CHECK(scene.cache->get_stats().leaves == 0);
	CHECK(scene.load(AABB(Vector3(0.5, 3.5, 2.5), Vector3(1, 1, 1))) == OK);
	CHECK(scene.cache->get_stats().leaves == 1);
	// A transform the HLOD route cannot draw: the world is not drawn, so it is not hit and nothing of it is still to come.
	scene.owner->set_transform(Transform3D(Basis::from_scale(Vector3(1, 1, 3)), Vector3()));
	CHECK_FALSE(scene.pick_z(2.3, 0));
	CHECK_FALSE(scene.result->is_partial());
	CHECK(scene.director->prepare_ray_query_region(scene.world, AABB(Vector3(), Vector3(1, 1, 1))) == ERR_UNAVAILABLE);
}

TEST_CASE("[GaussianSplatting][RayQuery][World][SceneTree] Opacity, alpha_clip, regions and scale limits apply to the world as drawn") {
	RAY_WORLD_SCENE(scene);
	Gaussian lamp = make_splat(Vector3(), 0.6f);
	lamp.semantic = gaussian_pack_semantic(2, 0);
	const Gaussian huge = make_splat(Vector3(0, 0, -8), 1.0f, Vector3(150, 150, 0.1f)); // Past the raster's 100 m limit.
	const Ref<GaussianSplatHlodRuntimeData> snapshot = make_snapshot({ { lamp, huge } });
	Ref<GSRegionOverrideState> regions;
	regions.instantiate();
	RAY_WORLD_NEED(scene.submit(snapshot, regions));
	CHECK(scene.load() == OK);
	CHECK(scene.pick_z());
	CHECK(scene.result->get_splat_index() == 0);

	Ref<GaussianSplatRegionOverride> half;
	half.instantiate();
	half->set_opacity(0.5f);
	regions->set_override(1, half); // Another region.
	CHECK(scene.pick_z());
	regions->set_override(2, half); // 0.3 is left, and the huge splat behind is not drawn.
	CHECK_FALSE(scene.pick_z());
	CHECK_FALSE(scene.result->is_partial());
	regions->clear_override(2);
	CHECK(scene.pick_z());
	regions->set_hidden(true);
	CHECK_FALSE(scene.pick_z());
	RAY_WORLD_NEED(scene.submit(make_snapshot({ { lamp } }), regions)); // Hidden and not loaded: nothing is open.
	CHECK_FALSE(scene.pick_z());
	CHECK_FALSE(scene.result->is_partial());
	regions->set_hidden(false);
	RAY_WORLD_NEED(scene.submit(snapshot, regions));
	CHECK(scene.load() == OK);

	RAY_WORLD_NEED(scene.submit(snapshot, regions, 0.5f));
	CHECK_FALSE(scene.pick_z());
	CHECK_FALSE(scene.result->is_partial()); // The same payload: the leaf stayed loaded.
	RAY_WORLD_NEED(scene.submit(snapshot, regions, 1.0f));
	CHECK(scene.pick_z());

	ProjectSettings *settings = ProjectSettings::get_singleton();
	const StringName clip("rendering/gaussian_splatting/culling/alpha_clip");
	const bool had_clip = settings->has_setting(clip);
	const Variant old_clip = had_clip ? settings->get_setting(clip) : Variant();
	settings->set_setting(clip, 0.7);
	CHECK_FALSE(scene.pick_z());
	if (had_clip) {
		settings->set_setting(clip, old_clip);
	} else {
		settings->clear(clip);
	}

	// At half the size the huge splat is 75 m and drawn.
	scene.owner->set_scale(Vector3(0.5, 0.5, 0.5));
	CHECK(scene.pick(Vector3(5, 0, 10), Vector3(5, 0, -10)));
	CHECK(scene.result->get_splat_index() == 1);
	CHECK(scene.result->get_position().z == doctest::Approx(-4.0));
}

TEST_CASE("[GaussianSplatting][RayQuery][World][SceneTree] A ray between a leaf's 3 sigma box and the raster's cut-off still sees its splats") {
	RAY_WORLD_SCENE(scene);
	// At 3.2 sigma a splat still covers 0.6 %: three of them pass a threshold of 1 %.
	const Splats leaf = { make_splat(Vector3(0, 0, 0)), make_splat(Vector3(0, 0, 1)), make_splat(Vector3(0, 0, 2)) };
	RAY_WORLD_NEED(scene.submit(make_snapshot({ leaf })));
	CHECK(scene.load() == OK);
	scene.parameters->set_alpha_threshold(0.01);
	CHECK(scene.pick_z(0.32, 0));
	CHECK_FALSE(scene.pick_z(0.34, 0));
}

TEST_CASE("[GaussianSplatting][RayQuery][World][SceneTree] An edited leaf is hit with its new splats") {
	RAY_WORLD_SCENE(scene);
	const Ref<GaussianSplatHlodRuntimeData> base = make_snapshot({ { make_splat(Vector3()) }, { make_splat(Vector3(5, 0, 0)) } });
	const Ref<GaussianSplatHlodRuntimeData> edited = make_snapshot({ { make_splat(Vector3()) }, { make_splat(Vector3(5, 0, 0)) } });
	// One world, before and after an edit of its first leaf.
	for (const Ref<GaussianSplatHlodRuntimeData> &snapshot : { base, edited }) {
		snapshot->owner_key = 77;
		snapshot->source_revision = 1;
	}
	GaussianSplatHlodRuntimeData::EditedLeaf replacement;
	replacement.node = 1;
	replacement.revision = 1;
	replacement.base_count = 1;
	replacement.gaussians.push_back(make_splat(Vector3(0.2f, 0.2f, 0), 1.0f, Vector3(0.02f, 0.02f, 0.02f)));
	edited->edited.push_back(replacement);
	RAY_WORLD_NEED(edited->sort_edited_by_base());
	edited->edit_revision = 1;

	RAY_WORLD_NEED(scene.submit(base));
	CHECK(scene.load() == OK);
	CHECK(scene.pick_z());
	RAY_WORLD_NEED(scene.submit(edited));
	CHECK(scene.load() == OK);
	CHECK_FALSE(scene.pick_z());
	CHECK(scene.pick_z(0.2, 0.2));
	CHECK(scene.result->get_splat_index() == -1); // It has no index in the baked world.
	CHECK(scene.pick_z(5));
	CHECK(scene.result->get_splat_index() == 1);
}

TEST_CASE("[GaussianSplatting][RayQuery][World][SceneTree] A replaced or released world leaves nothing behind, also while its leaves load") {
	RAY_WORLD_SCENE(scene);
	const Ref<GaussianSplatWorld> baked = bake(random_splats(40000, 5));
	RAY_WORLD_NEED(baked.is_valid());
	const Ref<GaussianSplatHlodRuntimeData> paged = scene.page_out(baked);
	RAY_WORLD_NEED(paged.is_valid());

	// Replaced while its requests wait: they go, and the new world is answered from its own splats.
	scene.cache->_test_hold_loading(true);
	RAY_WORLD_NEED(scene.submit(paged));
	CHECK(scene.director->prepare_ray_query_region(scene.world, AABB(Vector3(-20, -20, -20), Vector3(40, 40, 40))) == ERR_BUSY);
	CHECK(scene.cache->get_stats().waiting > 2);
	RAY_WORLD_NEED(scene.submit(make_snapshot({ { make_splat(Vector3(20, 0, 0)) } })));
	CHECK(scene.cache->get_stats().waiting == 0);
	scene.cache->_test_hold_loading(false);
	CHECK(scene.load() == OK);
	CHECK(scene.cache->get_stats().leaves == 1);
	CHECK(scene.pick_z(20));
	CHECK_FALSE(scene.pick_z(1, 1));
	CHECK_FALSE(scene.result->is_partial());
	// Another world of the same shape, without a world resource behind either.
	RAY_WORLD_NEED(scene.submit(make_snapshot({ { make_splat(Vector3(25, 0, 0)) } })));
	CHECK(scene.load() == OK);
	CHECK_FALSE(scene.pick_z(20));
	CHECK(scene.pick_z(25));

	// Released at whatever point the load has reached: never anything left of it.
	for (int i = 0; i < 20; i++) {
		RAY_WORLD_NEED(scene.submit(paged));
		scene.director->prepare_ray_query_region(scene.world, AABB(Vector3(-20, -20, -20), Vector3(40, 40, 40)));
		OS::get_singleton()->delay_usec(i * 2000);
		scene.director->release_world_submission(scene.owner->get_instance_id());
		CHECK(scene.cache->get_stats().used_bytes == 0);
		CHECK(scene.cache->get_stats().waiting == 0);
		scene.cache->wait_until_idle();
		const Cache::Stats stats = scene.cache->get_stats();
		CHECK(stats.leaves == 0);
		CHECK(stats.used_bytes == 0);
		CHECK(stats.reserved_bytes == 0);
	}
	CHECK_FALSE(scene.pick_z(1, 1));
	CHECK_FALSE(scene.result->is_partial());
}

TEST_CASE("[GaussianSplatting][RayQuery][World][SceneTree] Neither the cache nor a request keeps the world alive when its node is freed in the tree") {
	RAY_WORLD_SCENE(scene);
	for (const bool while_waiting : { false, true }) {
		CAPTURE(while_waiting);
		ObjectID world_id;
		ObjectID snapshot_id;
		{
			Splats wall = wall_with_hole(0)[0];
			wall.append_array(wall_with_hole(0)[1]);
			const Ref<GaussianSplatWorld> baked = bake(wall);
			RAY_WORLD_NEED(baked.is_valid());
			world_id = baked->get_instance_id();
			GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
			node->set_auto_apply_on_ready(false);
			node->set_world(baked);
			scene.root->add_child(node);
			node->apply_world();
			GaussianSplatSceneDirector::WorldSubmission submission;
			RAY_WORLD_NEED(scene.director->get_world_submission(node->get_instance_id(), &submission));
			RAY_WORLD_NEED(submission.hlod_snapshot.is_valid());
			snapshot_id = submission.hlod_snapshot->get_instance_id();
			submission = GaussianSplatSceneDirector::WorldSubmission();

			scene.cache->_test_hold_loading(while_waiting);
			if (while_waiting) {
				scene.pick_z(1, 1);
				CHECK(scene.result->is_partial());
				CHECK(scene.cache->get_stats().waiting > 0);
			} else {
				CHECK(scene.load() == OK);
				CHECK(scene.pick_z(1, 1));
				CHECK(scene.result->get_collider() == node);
				CHECK(scene.cache->get_stats().used_bytes > 0);
			}
			// In the tree, so PREDELETE runs before EXIT_TREE (#1700).
			memdelete(node);
		}
		CHECK(ObjectDB::get_instance(snapshot_id) == nullptr);
		CHECK(ObjectDB::get_instance(world_id) == nullptr);
		CHECK_FALSE(scene.director->has_shared_world_for_scenario(scene.world->get_scenario()));
		CHECK(scene.cache->get_stats().used_bytes == 0);
		CHECK(scene.cache->get_stats().waiting == 0);
		scene.cache->_test_hold_loading(false);
	}
}

TEST_CASE("[GaussianSplatting][RayQuery][World][SceneTree] prepare_ray_query_region() loads its region, and says when it cannot") {
	RAY_WORLD_SCENE(scene);
	const AABB everything(Vector3(-50, -50, -50), Vector3(100, 100, 100));
	CHECK(scene.director->prepare_ray_query_region(scene.world, everything) == OK); // No splat world.

	RAY_WORLD_NEED(scene.submit(make_snapshot({ { make_splat(Vector3()) }, { make_splat(Vector3(5, 0, 0)) }, { make_splat(Vector3(10, 0, 0)) } })));
	const AABB around_first(Vector3(-1, -1, -1), Vector3(2, 2, 2));
	CHECK(scene.load(around_first) == OK);
	CHECK(scene.cache->get_stats().leaves == 1);
	CHECK(scene.pick_z());
	CHECK_FALSE(scene.result->is_partial());
	CHECK(scene.director->prepare_ray_query_region(scene.world, AABB(Vector3(2, 2, 2), Vector3(1, 1, 1))) == OK); // Empty space.
	CHECK(scene.load(everything) == OK);
	CHECK(scene.cache->get_stats().leaves == 3);

	// With the cache off the world is never loaded, and the query says so.
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const StringName limit("rendering/gaussian_splatting/ray_query/world_cache_mb");
	const bool had_limit = settings->has_setting(limit);
	const Variant old_limit = had_limit ? settings->get_setting(limit) : Variant();
	settings->set_setting(limit, 0);
	CHECK(scene.load(everything) == ERR_OUT_OF_MEMORY);
	CHECK(scene.cache->get_stats().used_bytes == 0);
	CHECK_FALSE(scene.pick_z());
	CHECK(scene.result->is_partial());
	// Above the hard limit the setting changes nothing.
	settings->set_setting(limit, 4096);
	CHECK(scene.load(everything) == OK);
	CHECK(scene.cache->get_stats().limit_bytes == FULL_LIMIT);
	if (had_limit) {
		settings->set_setting(limit, old_limit);
	} else {
		settings->clear(limit);
	}

	// A world without an HLOD tree is never tested.
	GaussianSplatSceneDirector::WorldSubmission chunks;
	chunks.owner_id = scene.owner->get_instance_id();
	chunks.scenario = scene.world->get_scenario();
	chunks.gaussian_data = make_data({ make_splat(Vector3()) });
	chunks.bounds = around_first;
	CHECK(scene.director->submit_world_submission(chunks));
	CHECK(scene.director->prepare_ray_query_region(scene.world, everything) == ERR_UNAVAILABLE);
}

// p_count leaves of one splat each along x.
inline Ref<GaussianSplatHlodRuntimeData> make_row(int p_count, int p_splats_per_leaf = 1) {
	Vector<Splats> leaves;
	for (int i = 0; i < p_count; i++) {
		Splats leaf;
		for (int k = 0; k < p_splats_per_leaf; k++) {
			leaf.push_back(make_splat(Vector3(i * 2, (k % 32) * 0.01f, (k / 32) * 0.01f)));
		}
		leaves.push_back(leaf);
	}
	return make_snapshot(leaves);
}

TEST_CASE("[GaussianSplatting][RayQuery][World] The cache never passes its limit and drops the least recently used leaf first") {
	const Ref<GaussianSplatHlodRuntimeData> row = make_row(12, 1000);
	const Cache::Source source = Cache::source_of(**row);
	Cache cache;
	uint64_t frame = 0;
	const auto ask = [&](uint32_t p_node, uint64_t p_limit) {
		cache.begin(++frame, p_limit);
		bool loaded = false;
		{
			MutexLock lock(cache.get_mutex());
			loaded = cache.use(source, **row, p_node) != nullptr;
			if (!loaded) {
				cache.request(source, **row, p_node);
			}
		}
		cache.wait_until_idle();
		return loaded;
	};
	CHECK_FALSE(ask(1, FULL_LIMIT));
	CHECK(ask(1, FULL_LIMIT));
	const uint64_t leaf_bytes = cache.get_stats().used_bytes;
	const uint64_t load_bytes = cache.get_stats().peak_bytes; // The first load had the cache to itself.
	CHECK(leaf_bytes > 1000 * sizeof(GaussianSplatRaySplat));
	CHECK(load_bytes > leaf_bytes);

	// Room for three leaves and one load on top.
	const uint64_t limit = 3 * leaf_bytes + load_bytes + leaf_bytes / 2;
	ask(2, limit);
	ask(3, limit);
	ask(4, limit);
	CHECK(cache.get_stats().leaves == 4);
	CHECK(ask(1, limit)); // Now 2 is the oldest.
	ask(5, limit);
	CHECK(ask(1, limit));
	CHECK(ask(5, limit));
	CHECK(ask(4, limit));
	CHECK(ask(3, limit));
	CHECK(cache.get_stats().evictions == 1);
	CHECK_FALSE(ask(2, limit));

	// Any order: the sum of leaves and working memory stays below the limit at every moment.
	Cache tight;
	RandomPCG random(11);
	for (int i = 0; i < 300; i++) {
		tight.begin(++frame, limit);
		{
			MutexLock lock(tight.get_mutex());
			const uint32_t node = 1 + random.rand() % 12;
			if (!tight.use(source, **row, node)) {
				tight.request(source, **row, node);
			}
		}
		tight.start_loading();
		if (i % 4 == 0) {
			tight.wait_until_idle(); // So the number of evictions does not depend on the worker's speed.
		}
		const Cache::Stats stats = tight.get_stats();
		if (stats.used_bytes + stats.reserved_bytes > limit) {
			FAIL("The cache holds ", stats.used_bytes + stats.reserved_bytes, " of ", limit, " bytes.");
			break;
		}
	}
	tight.wait_until_idle();
	CHECK(tight.get_stats().peak_bytes <= limit);
	CHECK(tight.get_stats().evictions > 10);

	// A lowered limit applies at once, and a load that cannot fit is refused instead of passing it.
	tight.begin(++frame, leaf_bytes);
	CHECK(tight.get_stats().used_bytes <= leaf_bytes);
	Cache small;
	small.begin(++frame, load_bytes - 1);
	{
		MutexLock lock(small.get_mutex());
		small.request(source, **row, 1);
	}
	small.wait_until_idle();
	CHECK(small.get_stats().loads == 0);
	CHECK(small.get_stats().failures == 1);
	CHECK(small.get_stats().peak_bytes == 0);
}

TEST_CASE("[GaussianSplatting][RayQuery][World] A region that does not fit is refused, and one that fits does not push out itself") {
	const Ref<GaussianSplatHlodRuntimeData> row = make_row(8, 1000);
	const Cache::Source source = Cache::source_of(**row);
	Cache cache;
	uint64_t frame = 0;
	const auto load = [&](uint32_t p_first, uint32_t p_count, uint64_t p_limit) {
		LocalVector<uint32_t> wanted;
		for (uint32_t i = 0; i < p_count; i++) {
			wanted.push_back(p_first + i);
		}
		Error error = ERR_BUSY;
		for (int i = 0; i < 50 && error == ERR_BUSY; i++) {
			cache.begin(++frame, p_limit);
			{
				MutexLock lock(cache.get_mutex());
				error = cache.request_region(source, **row, wanted);
			}
			cache.wait_until_idle();
		}
		return error;
	};
	CHECK(load(1, 1, FULL_LIMIT) == OK);
	const uint64_t leaf_bytes = cache.get_stats().used_bytes;
	const uint64_t limit = 3 * leaf_bytes + cache.get_stats().peak_bytes + leaf_bytes / 2;
	CHECK(load(1, 4, limit) == OK);
	CHECK(load(5, 4, limit) == OK); // Pushes the first region out.
	CHECK(cache.get_stats().leaves == 4);
	CHECK(load(1, 8, limit) == ERR_OUT_OF_MEMORY);
	CHECK(cache.get_stats().waiting == 0);
	CHECK(cache.get_stats().leaves == 4);

	// Room for four leaves; three others are there and rays use them again after the region was asked for. They go.
	Cache shared;
	const auto with_lock = [&](auto p_do) {
		shared.begin(++frame, limit);
		MutexLock lock(shared.get_mutex());
		return p_do();
	};
	for (uint32_t node = 5; node <= 7; node++) {
		with_lock([&]() { shared.request(source, **row, node); return true; });
		shared.wait_until_idle();
	}
	CHECK(shared.get_stats().leaves == 3);
	LocalVector<uint32_t> region;
	for (uint32_t node = 1; node <= 4; node++) {
		region.push_back(node);
	}
	shared._test_hold_loading(true);
	CHECK(with_lock([&]() { return shared.request_region(source, **row, region); }) == ERR_BUSY);
	for (uint32_t node = 5; node <= 7; node++) {
		CHECK(with_lock([&]() { return shared.use(source, **row, node) != nullptr; }));
	}
	shared._test_hold_loading(false);
	shared.wait_until_idle();
	CHECK(with_lock([&]() { return shared.request_region(source, **row, region); }) == OK);

	// Half of the region is there and older than what the rays use. It stays, and the rays' leaves go.
	LocalVector<uint32_t> half;
	half.push_back(1);
	half.push_back(2);
	CHECK(with_lock([&]() { return shared.request_region(source, **row, half); }) == OK);
	for (uint32_t node = 5; node <= 6; node++) {
		with_lock([&]() { shared.request(source, **row, node); return true; });
		shared.wait_until_idle();
	}
	shared._test_hold_loading(true);
	CHECK(with_lock([&]() { return shared.request_region(source, **row, region); }) == ERR_BUSY);
	for (uint32_t node = 5; node <= 6; node++) {
		CHECK(with_lock([&]() { return shared.use(source, **row, node) != nullptr; }));
	}
	shared._test_hold_loading(false);
	shared.wait_until_idle();
	CHECK(with_lock([&]() { return shared.request_region(source, **row, region); }) == OK);

	// Another region replaces one that still waits.
	Cache replaced;
	replaced._test_hold_loading(true);
	LocalVector<uint32_t> other;
	other.push_back(8);
	for (const LocalVector<uint32_t> *nodes : { &region, &other }) {
		replaced.begin(++frame, limit);
		MutexLock lock(replaced.get_mutex());
		CHECK(replaced.request_region(source, **row, *nodes) == ERR_BUSY);
	}
	CHECK(replaced.get_stats().waiting == 1);
	replaced._test_hold_loading(false);
	replaced.wait_until_idle();
	CHECK(replaced.get_stats().leaves == 1);

	// So does one that has nothing to load, because it is there, is empty or does not fit.
	LocalVector<uint32_t> all;
	for (uint32_t node = 1; node <= 8; node++) {
		all.push_back(node);
	}
	const LocalVector<uint32_t> none;
	const struct {
		const LocalVector<uint32_t> *nodes;
		Error expected;
	} nothing_to_load[] = { { &other, OK }, { &none, OK }, { &all, ERR_OUT_OF_MEMORY } };
	for (const auto &next : nothing_to_load) {
		replaced._test_hold_loading(true);
		replaced.begin(++frame, limit);
		{
			MutexLock lock(replaced.get_mutex());
			CHECK(replaced.request_region(source, **row, region) == ERR_BUSY);
			CHECK(replaced.request_region(source, **row, *next.nodes) == next.expected);
		}
		CHECK(replaced.get_stats().waiting == 0);
		replaced._test_hold_loading(false);
	}
}

// The region changes while a leaf loads. The callback runs on the worker, so the order does not depend on its speed.
struct RegionChange {
	Cache cache;
	const GaussianSplatHlodRuntimeData *snapshot = nullptr;
	Cache::Source source;
	LocalVector<uint32_t> region; // Asked for during the first load.
	LocalVector<uint32_t> used; // Used by rays during every load, as long as they are there.
	uint64_t limit = 0;
	uint64_t frame = 0;
	uint32_t loads = 0;
	Error error = FAILED;

	Error ask(const LocalVector<uint32_t> &p_nodes) {
		cache.begin(++frame, limit);
		MutexLock lock(cache.get_mutex());
		return cache.request_region(source, *snapshot, p_nodes);
	}

	static void during_load(void *p_self) {
		RegionChange *self = static_cast<RegionChange *>(p_self);
		if (self->loads++ == 0) {
			self->error = self->ask(self->region);
		}
		self->cache.begin(++self->frame, self->limit);
		MutexLock lock(self->cache.get_mutex());
		for (const uint32_t node : self->used) {
			self->cache.use(self->source, *self->snapshot, node);
		}
	}
};

TEST_CASE("[GaussianSplatting][RayQuery][World] A leaf that loads while the region changes belongs to the new region or to none") {
	const Ref<GaussianSplatHlodRuntimeData> row = make_row(8, 1000);
	uint64_t limit = 0; // Room for four leaves.
	{
		RegionChange one;
		one.snapshot = row.ptr();
		one.source = Cache::source_of(**row);
		one.limit = FULL_LIMIT;
		LocalVector<uint32_t> first;
		first.push_back(1);
		CHECK(one.ask(first) == ERR_BUSY);
		one.cache.wait_until_idle();
		const Cache::Stats stats = one.cache.get_stats();
		limit = 3 * stats.used_bytes + stats.peak_bytes + stats.used_bytes / 2;
	}

	SUBCASE("A leaf of the old region does not take the new one's room") {
		RegionChange change;
		change.snapshot = row.ptr();
		change.source = Cache::source_of(**row);
		change.limit = limit;
		LocalVector<uint32_t> old_region;
		for (uint32_t node = 1; node <= 4; node++) {
			old_region.push_back(node);
			change.region.push_back(node + 4);
		}
		CHECK(change.ask(old_region) == ERR_BUSY);
		change.cache._test_set_during_load(&RegionChange::during_load, &change);
		change.cache.wait_until_idle();
		CHECK(change.error == ERR_BUSY);
		CHECK(change.loads == 5);
		CHECK(change.ask(change.region) == OK);
	}

	SUBCASE("A ray's leaf that the new region names stays") {
		RegionChange change;
		change.snapshot = row.ptr();
		change.source = Cache::source_of(**row);
		change.limit = limit;
		const auto request = [&](uint32_t p_node) {
			change.cache.begin(++change.frame, limit);
			MutexLock lock(change.cache.get_mutex());
			change.cache.request(change.source, **row, p_node);
		};
		for (uint32_t node = 5; node <= 7; node++) {
			request(node);
			change.cache.wait_until_idle();
			change.used.push_back(node);
		}
		for (uint32_t node = 1; node <= 4; node++) {
			change.region.push_back(node);
		}
		request(1);
		change.cache._test_set_during_load(&RegionChange::during_load, &change);
		change.cache.wait_until_idle();
		CHECK(change.error == ERR_BUSY);
		CHECK(change.loads == 4);
		CHECK(change.ask(change.region) == OK);
	}
}

TEST_CASE("[GaussianSplatting][RayQuery][World] Requests are bounded per frame, stale ones are dropped, and the newest frame is served first") {
	const Ref<GaussianSplatHlodRuntimeData> row = make_row(100);
	const Cache::Source source = Cache::source_of(**row);
	Cache cache;
	cache._test_hold_loading(true);
	const auto ask = [&](uint64_t p_frame, uint32_t p_first, uint32_t p_count) {
		cache.begin(p_frame, FULL_LIMIT);
		MutexLock lock(cache.get_mutex());
		for (uint32_t i = 0; i < p_count; i++) {
			cache.request(source, **row, p_first + i);
		}
	};
	ask(1, 1, 20);
	CHECK(cache.get_stats().waiting == Cache::MAX_REQUESTS_PER_FRAME);
	ask(1, 41, 20); // A second ray of the same frame.
	CHECK(cache.get_stats().waiting == Cache::MAX_REQUESTS_PER_FRAME);
	for (uint64_t frame = 2; frame <= 11; frame++) {
		ask(frame, uint32_t(frame * 8), 8);
	}
	CHECK(cache.get_stats().waiting == Cache::MAX_WAITING_RAY_REQUESTS);

	// Only what a ray still asks for survives: leaf 1 is repeated, the rest is too old.
	ask(20, 1, 1);
	ask(20 + Cache::STALE_FRAMES, 99, 1);
	CHECK(cache.get_stats().waiting == 2);
	cache._test_hold_loading(false);
	cache.wait_until_idle();
	CHECK(cache.get_stats().loads == 2);

	// Room for one leaf only: what stays is what was loaded last, so the order shows.
	Cache ordered;
	ordered._test_hold_loading(true);
	for (const uint64_t frame : { 1, 2 }) {
		ordered.begin(frame, FULL_LIMIT);
		MutexLock lock(ordered.get_mutex());
		ordered.request(source, **row, uint32_t(frame));
	}
	ordered.begin(2, cache.get_stats().peak_bytes - 1);
	ordered._test_hold_loading(false);
	ordered.wait_until_idle();
	CHECK(ordered.get_stats().loads == 2);
	MutexLock lock(ordered.get_mutex());
	CHECK(ordered.use(source, **row, 1) != nullptr);
	CHECK(ordered.use(source, **row, 2) == nullptr);
}

#undef RAY_WORLD_SCENE
#undef RAY_WORLD_NEED

} // namespace TestGaussianSplatRayQueryWorld

#endif // TESTS_ENABLED
