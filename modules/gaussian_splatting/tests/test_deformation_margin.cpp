extern "C" int test_deformation_margin_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gs_project_settings.h"
#include "core/config/project_settings.h"
#include "core/math/random_pcg.h"
#include "scene/3d/node_3d.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "servers/rendering_server.h"

// The deformation margin: how far wind and effectors can push any splat of a scene, by which every node's cull bounds
// grow. One too small makes objects vanish at the image edge. The director caches it, and the cache survives the changes
// that cannot alter it (InstanceStore::bump_generation_same_margin). These cases compare it, bit for bit, with the same
// computation over all rows and no cache, after every change; and they count the rows it builds, not time.
// tests/runtime/test_splat_wind_edge.gd judges the image.
namespace TestDeformationMargin {

static Ref<GaussianSplatAsset> one_splat() {
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	asset->set_splat_count(1);
	PackedFloat32Array vec, rotation, opacity;
	for (int i = 0; i < 3; ++i) { vec.push_back(0.05f); }
	for (int i = 0; i < 4; ++i) { rotation.push_back(i == 3 ? 1.0f : 0.0f); }
	opacity.push_back(10.0f);
	asset->set_positions(vec);
	asset->set_scales(vec);
	asset->set_rotations(rotation);
	asset->set_sh_dc_coefficients(vec);
	asset->set_opacity_logits(opacity);
	return asset;
}

// Director records only: there is no RenderingDevice here, and the margin needs none.
struct Scene {
	Window *root = nullptr;
	RID scenario;
	GaussianSplatSceneDirector *director = nullptr;
	bool owns_director = false;
	LocalVector<Node3D *> nodes, effectors, scopes;
	HashMap<ObjectID, Vector3> inputs; // What the margin reads of each node: wind intensity, wind mode, effector scale.
	Ref<GaussianSplatAsset> asset = one_splat();
	Variant kept_settings[3];
	static constexpr const char *SETTINGS[3] = { "rendering/gaussian_splatting/effects/sphere_effector_enabled",
		"rendering/gaussian_splatting/effects/sphere_effector_radius", "rendering/gaussian_splatting/effects/sphere_effector_strength" };

	bool init() {
		SceneTree *tree = SceneTree::get_singleton();
		root = tree ? tree->get_root() : nullptr;
		if (!root || root->get_world_3d().is_null() || !RenderingServer::get_singleton()) { return false; }
		scenario = root->get_world_3d()->get_scenario();
		director = GaussianSplatSceneDirector::get_singleton();
		if (!director) {
			director = memnew(GaussianSplatSceneDirector);
			owns_director = true;
		}
		tree->process(0.0);
		for (int i = 0; i < 3; ++i) { kept_settings[i] = ProjectSettings::get_singleton()->get_setting(SETTINGS[i]); }
		return true;
	}
	Node3D *add(LocalVector<Node3D *> &r_list, Node *p_parent = nullptr) {
		Node3D *node = memnew(Node3D);
		(p_parent ? p_parent : root)->add_child(node);
		r_list.push_back(node);
		return node;
	}
	static void drop(Node3D *p_node) {
		p_node->get_parent()->remove_child(p_node);
		memdelete(p_node);
	}
	void register_node(Node3D *p_node, float p_wind = 1.0f, uint32_t p_mode = GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT, float p_scale = 1.0f) {
		inputs[p_node->get_instance_id()] = Vector3(p_wind, float(p_mode), p_scale);
		director->register_instance(p_node->get_instance_id(), asset, p_node->get_transform(), 1.0f, 0.0f, 0u, false, p_wind, p_mode,
				Vector3(), 1.0f, true, false, 0, p_scale, 1.0f);
	}
	double cached(const gs::settings::GSWindSettings &p_wind) const { return director->test_deformation_visibility_margin_for_scenario(scenario, p_wind); }
	double from_all_rows(const gs::settings::GSWindSettings &p_wind) const { return director->test_uncached_deformation_visibility_margin_for_scenario(scenario, p_wind); }
	uint64_t rows_built() const { return director->test_deformation_margin_rows_built_for_scenario(scenario); }
	~Scene() {
		if (!root) { return; }
		for (int i = 0; i < 3; ++i) { ProjectSettings::get_singleton()->set_setting(SETTINGS[i], kept_settings[i]); }
		for (Node3D *effector : effectors) { director->unregister_sphere_effector(effector->get_instance_id()); drop(effector); }
		for (Node3D *node : nodes) { director->unregister_instance(node->get_instance_id()); drop(node); }
		for (Node3D *scope : scopes) { drop(scope); }
		SceneTree::get_singleton()->process(0.0);
		if (owns_director) { memdelete(director); }
	}
};

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] the cached deformation margin equals the one from all rows after every change of a random scene") {
	uint32_t changes = 0, kept = 0, positive = 0;
	for (uint64_t seed = 1; seed <= 12; ++seed) {
		Scene scene;
		if (!scene.init()) { FAIL("the SceneTree root and a RenderingServer are required"); return; }
		RandomPCG rng(seed);
		gs::settings::GSWindSettings wind;
		auto place = [&]() {
			const float size = rng.random(0.1f, 4.0f);
			return Transform3D(Basis::from_euler(Vector3(rng.randf(), rng.randf(), rng.randf())).scaled(Vector3(size, size, size)),
					Vector3(rng.random(-50.0f, 50.0f), rng.random(-5.0f, 5.0f), rng.random(-50.0f, 50.0f)));
		};
		auto params = [&](Node3D *p_node, bool p_margin_inputs) {
			// Without the margin's inputs this is what a flipped visibility, a fade or a changed shadow flag does.
			Vector3 &input = scene.inputs[p_node->get_instance_id()];
			if (p_margin_inputs) { input = Vector3(rng.random(0.0f, 3.0f), float(rng.rand() % 3u), (rng.rand() % 3u) ? rng.random(0.0f, 4.0f) : 0.0f); }
			scene.director->update_instance_params(p_node->get_instance_id(), rng.randf(), rng.randf(), 0u, rng.rand() % 2u, input.x, uint32_t(input.y),
					Vector3(rng.randf(), 0, rng.randf()), rng.randf(), rng.rand() % 2u, false, 0, input.z, rng.randf());
		};
		auto effect = [&](Node3D *p_effector, bool p_add) {
			const ObjectID scope = !scene.scopes.is_empty() && (rng.rand() % 2u) ? scene.scopes[rng.rand() % scene.scopes.size()]->get_instance_id() : ObjectID();
			const uint32_t mode = scope.is_valid() ? GaussianSplatSceneDirector::SPHERE_EFFECTOR_SCOPE_EXPLICIT_ROOT : GaussianSplatSceneDirector::SPHERE_EFFECTOR_SCOPE_WORLD;
			const float radius = rng.random(0.0f, 9.0f), strength = rng.random(-2.0f, 2.0f);
			const bool enabled = rng.rand() % 4u, position = rng.rand() % 4u;
			const uint32_t layers = 1u << (rng.rand() % 2u);
			if (p_add) {
				scene.director->register_sphere_effector(p_effector->get_instance_id(), place(), radius, strength, 1.0f, 1.0f, enabled, position, true, 1.0f, 0.0f, layers, mode, scope);
			} else {
				scene.director->update_sphere_effector(p_effector->get_instance_id(), place(), radius, strength, 1.0f, 1.0f, enabled, position, true, 1.0f, 0.0f, layers, mode, scope);
			}
		};
		scene.add(scene.scopes);
		for (int i = 0; i < 6; ++i) { scene.register_node(scene.add(scene.nodes)); }
		double last = scene.cached(wind);
		for (int step = 0; step < 400; ++step) {
			const uint64_t rows_before = scene.rows_built();
			Node3D *node = scene.nodes[rng.rand() % scene.nodes.size()];
			const ObjectID id = node->get_instance_id();
			const uint32_t kind = rng.rand() % 14u;
			switch (kind) {
				case 0: case 1: case 2: { scene.director->update_instance_transform(id, place()); } break;
				case 3: { scene.director->set_instance_frustum_culled(id, rng.rand() % 2u); } break;
				case 4: { params(node, false); } break;
				case 5: case 6: { params(node, true); } break;
				case 7: {
					LocalVector<ObjectID> ancestors;
					if (rng.rand() % 2u) { ancestors.push_back(scene.scopes[rng.rand() % scene.scopes.size()]->get_instance_id()); }
					scene.director->update_instance_scene_effector_filter(id, rng.rand() % 4u, rng.rand() % 4u, false, true, ObjectID(), ancestors);
				} break;
				case 8: { if (scene.nodes.size() < 20u) { scene.register_node(scene.add(scene.nodes), rng.random(0.0f, 3.0f), rng.rand() % 3u, rng.random(0.0f, 4.0f)); } } break;
				case 9: {
					if (scene.nodes.size() > 2u) {
						scene.director->unregister_instance(id);
						scene.nodes.erase(node);
						Scene::drop(node);
					}
				} break;
				case 10: { if (scene.effectors.size() < 5u) { effect(scene.add(scene.effectors), true); } } break;
				case 11: {
					if (!scene.effectors.is_empty()) {
						Node3D *effector = scene.effectors[rng.rand() % scene.effectors.size()];
						if (rng.rand() % 3u) {
							effect(effector, false);
						} else {
							scene.director->unregister_sphere_effector(effector->get_instance_id());
							scene.effectors.erase(effector);
							Scene::drop(effector);
						}
					}
				} break;
				case 12: {
					wind.enabled = rng.rand() % 2u;
					wind.strength = rng.random(0.0f, 2.0f);
					ProjectSettings::get_singleton()->set_setting(Scene::SETTINGS[0], bool(rng.rand() % 2u));
					ProjectSettings::get_singleton()->set_setting(Scene::SETTINGS[1], rng.random(0.0f, 5.0f));
					ProjectSettings::get_singleton()->set_setting(Scene::SETTINGS[2], rng.random(-2.0f, 2.0f));
				} break;
				default: {
					// A scope dies without any call into the director: only the next pre-draw may, and must, notice.
					scene.add(scene.scopes);
					Node3D *scope = scene.scopes[0];
					scene.scopes.remove_at(0);
					Scene::drop(scope);
					RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
				} break;
			}
			const double margin = scene.cached(wind);
			const bool from_cache = scene.rows_built() == rows_before;
			const double expected = scene.from_all_rows(wind);
			if (margin != expected) {
				FAIL("seed ", seed, " step ", step, " change ", kind, ": the cached margin is ", margin, ", all rows give ", expected);
				return;
			}
			changes += margin != last;
			kept += from_cache;
			positive += margin > 0.0;
			last = margin;
		}
	}
	// The comparison means something only if the margin moved, was positive, and really came from the cache.
	CHECK(changes > 500);
	CHECK(positive > 2000);
	CHECK(kept > 1000);
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] moving N objects builds the deformation margin's rows once per frame, not once per object") {
	Scene scene;
	if (!scene.init()) { FAIL("the SceneTree root and a RenderingServer are required"); return; }
	constexpr uint32_t COUNT = 200;
	for (uint32_t i = 0; i < COUNT; ++i) { scene.register_node(scene.add(scene.nodes)); }
	gs::settings::GSWindSettings wind;
	wind.enabled = true;
	wind.strength = 1.0f;
	for (int frame = 0; frame < 4; ++frame) {
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		const uint64_t before = scene.rows_built();
		for (uint32_t i = 0; i < COUNT; ++i) {
			// What a moving node does: its pose, its cull flag at the image edge, and a query for its own bounds.
			const ObjectID id = scene.nodes[i]->get_instance_id();
			scene.director->update_instance_transform(id, Transform3D(Basis(), Vector3(float(i), float(frame + 1), 0.0f)));
			scene.director->set_instance_frustum_culled(id, (i + frame) % 2u);
			CHECK(scene.cached(wind) == 1.0);
		}
		CHECK(scene.rows_built() - before == COUNT);
	}
	// One object with more wind is one more pass, and the margin grows at once.
	const uint64_t before = scene.rows_built();
	scene.director->update_instance_params(scene.nodes[7]->get_instance_id(), 1.0f, 0.0f, 0u, false, 2.5f,
			GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT, Vector3(), 1.0f, true, false, 0, 1.0f, 1.0f);
	CHECK(scene.cached(wind) == 2.5);
	CHECK(scene.rows_built() - before == COUNT);
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] a moving world builds no row of the deformation margin") {
	Scene scene;
	if (!scene.init()) { FAIL("the SceneTree root and a RenderingServer are required"); return; }
	for (int i = 0; i < 20; ++i) { scene.register_node(scene.add(scene.nodes)); }
	const ObjectID owner = scene.add(scene.scopes)->get_instance_id();
	GaussianSplatSceneDirector::WorldSubmission submission;
	submission.owner_id = owner;
	submission.scenario = scene.scenario;
	submission.gaussian_data = scene.asset->get_gaussian_data();
	if (!scene.director->submit_world_submission(submission)) { FAIL("the world was not submitted"); return; }
	gs::settings::GSWindSettings wind;
	wind.enabled = true;
	wind.strength = 1.0f;
	RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
	const double margin = scene.cached(wind);
	const uint64_t before = scene.rows_built();
	const uint64_t rows = scene.director->test_instance_generation_for_scenario(scene.scenario);
	for (int step = 1; step <= 10; ++step) {
		CHECK(scene.director->update_world_submission_transform(owner, Transform3D(Basis(), Vector3(float(step), 0.0f, 0.0f))));
		CHECK(scene.cached(wind) == margin);
	}
	const uint64_t built = scene.rows_built() - before;
	const double expected = scene.from_all_rows(wind);
	const uint64_t uploads = scene.director->test_instance_generation_for_scenario(scene.scenario) - rows;
	scene.director->release_world_submission(owner);
	CHECK(before > 0u);
	CHECK(margin > 0.0);
	CHECK(margin == expected);
	CHECK(built == 0u);
	CHECK(uploads == 10u); // The world did move: its row is uploaded every time.
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] a changed project setting reaches the next deformation margin") {
	Scene scene;
	if (!scene.init()) { FAIL("the SceneTree root and a RenderingServer are required"); return; }
	ProjectSettings *settings = ProjectSettings::get_singleton();
	// Everything the margin reads from the project beside Scene::SETTINGS: other cases may have left other values.
	const char *names[4] = { gs::settings::WIND_ENABLED_PATH, "rendering/gaussian_splatting/effects/max_effectors",
		"rendering/gaussian_splatting/effects/sphere_effector_affect_position", gs::settings::WIND_STRENGTH_PATH };
	Variant kept[4];
	for (int i = 0; i < 4; ++i) { kept[i] = settings->get_setting(names[i]); }
	settings->set_setting(names[1], 1);
	settings->set_setting(names[2], true);
	const double strength = 1.5; // The default, 0, would let every margin below pass as unchanged.
	settings->set_setting(names[3], strength);
	// No renderer: the margin of one row that follows the project. The settings are read once per ProjectSettings version.
	InstanceDataGPU row = {};
	row.params[2] = 1.0f;
	row.params[3] = float(GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT);
	row.effect_params[0] = 1.0f;
	auto margin = [&]() { return GaussianSplatSceneDirector::deformation_visibility_margin_for_renderer(nullptr, row); };
	settings->set_setting(Scene::SETTINGS[0], false);
	settings->set_setting(names[0], false);
	CHECK(margin() == 0.0);
	settings->set_setting(names[0], true);
	CHECK(margin() == doctest::Approx(strength));
	settings->set_setting(names[0], false);
	CHECK(margin() == 0.0);
	// Removing the setting counts as a change, too. The module's test guards rely on it: ProjectSettings::clear() does not.
	const Variant registered = settings->property_get_revert(names[0]); // Goes with the value.
	settings->set_setting(names[0], true);
	CHECK(margin() == doctest::Approx(strength));
	settings->set_setting(names[0], Variant());
	CHECK_FALSE(settings->has_setting(names[0]));
	CHECK(margin() == 0.0);
	settings->set_setting(names[0], false);
	settings->set_initial_value(names[0], registered);
	settings->set_setting(Scene::SETTINGS[0], true);
	settings->set_setting(Scene::SETTINGS[1], 4.0);
	settings->set_setting(Scene::SETTINGS[2], 1.0);
	// An effector works with a wind strength of at least 1, though the wind is off, times 1 + its push.
	CHECK(margin() == doctest::Approx(MAX(1.0, strength) * 2.0));
	settings->set_setting(Scene::SETTINGS[2], 0.5);
	CHECK(margin() == doctest::Approx(MAX(1.0, strength) * 1.5));
	for (int i = 0; i < 4; ++i) { settings->set_setting(names[i], kept[i]); }
}

} // namespace TestDeformationMargin
