#pragma once

// GaussianSplatSceneDirector::intersect_ray(): CPU picking of splat objects. Needs a SceneTree, but no RenderingDevice.

#include "test_macros.h"

#include "../lod/hlod_auto_route.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_ray_query.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "core/config/project_settings.h"
#include "core/math/random_pcg.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "servers/rendering_server.h"

#if defined(TESTS_ENABLED) || defined(TOOLS_ENABLED)

namespace TestGaussianSplatRayQuery {

inline Gaussian make_splat(const Vector3 &p_position, float p_opacity = 1.0f, const Vector3 &p_scale = Vector3(0.1f, 0.1f, 0.1f),
		const Quaternion &p_rotation = Quaternion()) {
	Gaussian g = {};
	g.position = p_position;
	g.opacity = p_opacity;
	g.scale = p_scale;
	g.rotation = p_rotation;
	g.normal = Vector3(0, 0, 1);
	return g;
}

inline Ref<GaussianData> make_data(const Vector<Gaussian> &p_splats) {
	Ref<GaussianData> data;
	data.instantiate();
	data->resize(p_splats.size());
	for (int i = 0; i < p_splats.size(); i++) {
		data->set_gaussian(i, p_splats[i]);
		if (p_splats[i].semantic != 0) {
			Dictionary side; // An asset carries region words only for data marked as semantic PLY input.
			side["semantic_words"] = PackedInt32Array();
			data->set_meta("gs_ply_semantics", side);
		}
	}
	return data;
}

inline Ref<GaussianSplatAsset> make_asset(const Vector<Gaussian> &p_splats) {
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	asset->set_asset_type(GaussianSplatAsset::ASSET_TYPE_DYNAMIC);
	if (asset->populate_from_gaussian_data(make_data(p_splats)) != OK) {
		return Ref<GaussianSplatAsset>();
	}
	return asset;
}

// The tree's world, the director and one reusable parameter/result pair. Owns every node it adds.
struct Scene {
	Window *root = nullptr;
	GaussianSplatSceneDirector *director = nullptr;
	bool owns_director = false;
	Ref<World3D> world;
	Ref<GaussianSplatRayQueryParameters3D> parameters;
	Ref<GaussianSplatRayQueryResult3D> result;
	LocalVector<ObjectID> nodes;

	Scene() {
		parameters.instantiate();
		result.instantiate();
		director = GaussianSplatSceneDirector::get_singleton();
		if (!director) {
			director = memnew(GaussianSplatSceneDirector);
			owns_director = true;
		}
		if (SceneTree *tree = SceneTree::get_singleton()) {
			root = tree->get_root();
		}
		if (root) {
			world = root->get_world_3d();
		}
	}

	~Scene() {
		for (const ObjectID &id : nodes) {
			free_node(ObjectDB::get_instance<Node>(id));
		}
		if (owns_director) {
			memdelete(director);
		}
	}

	bool is_ready() const { return root && world.is_valid(); }

	static void free_node(Node *p_node) {
		if (!p_node) {
			return;
		}
		if (p_node->get_parent()) {
			p_node->get_parent()->remove_child(p_node);
		}
		memdelete(p_node);
	}

	GaussianSplatNode3D *add(const Ref<GaussianSplatAsset> &p_asset, const Transform3D &p_transform = Transform3D()) {
		GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
		node->set_splat_asset(p_asset);
		node->set_transform(p_transform);
		root->add_child(node);
		nodes.push_back(node->get_instance_id());
		return node;
	}
	GaussianSplatNode3D *add(const Vector<Gaussian> &p_splats, const Vector3 &p_position = Vector3()) {
		return add(make_asset(p_splats), Transform3D(Basis(), p_position));
	}

	bool pick(const Vector3 &p_from, const Vector3 &p_to) {
		parameters->set_from(p_from);
		parameters->set_to(p_to);
		return director->intersect_ray(world, parameters, result);
	}
	// Down the -Z axis through (p_x, p_y), from z = 10 to z = -10.
	bool pick_z(real_t p_x = 0, real_t p_y = 0) { return pick(Vector3(p_x, p_y, 10), Vector3(p_x, p_y, -10)); }
};

#define RAY_QUERY_SCENE(m_scene)                                       \
	Scene m_scene;                                                     \
	if (!m_scene.is_ready()) {                                         \
		FAIL("The case needs the SceneTree's root window and its World3D."); \
		return;                                                        \
	}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] A ray reports the object it hits, and every query resets the result") {
	RAY_QUERY_SCENE(scene);
	GaussianSplatNode3D *node = scene.add({ make_splat(Vector3(5, 0, 0)), make_splat(Vector3(0, 0, 1)) }, Vector3(0, 0, 2));

	CHECK(scene.pick_z());
	CHECK(scene.result->get_collider() == node);
	CHECK(ObjectID(scene.result->get_collider_id()) == node->get_instance_id());
	CHECK(scene.result->get_splat_index() == 1);
	CHECK(scene.result->get_distance() == doctest::Approx(7.0));
	CHECK(scene.result->get_position().is_equal_approx(Vector3(0, 0, 3)));
	CHECK(scene.result->is_rest_pose_only());
	CHECK_FALSE(scene.result->is_partial());

	CHECK_FALSE(scene.pick_z(1, 1));
	CHECK(scene.result->get_collider() == nullptr);
	CHECK(scene.result->get_collider_id() == 0);
	CHECK(scene.result->get_splat_index() == -1);
	CHECK(scene.result->get_distance() == 0.0);
	CHECK(scene.result->get_position() == Vector3());
	CHECK_FALSE(scene.result->is_rest_pose_only());

	// The segment ends before the splat, starts behind it, or has no length.
	CHECK_FALSE(scene.pick(Vector3(0, 0, 10), Vector3(0, 0, 4)));
	CHECK_FALSE(scene.pick(Vector3(0, 0, 10), Vector3(0, 0, 3.2))); // Inside the splat's box, short of its centre.
	CHECK_FALSE(scene.pick(Vector3(0, 0, 2), Vector3(0, 0, -10)));
	CHECK_FALSE(scene.pick(Vector3(0, 0, 3), Vector3(0, 0, 3)));
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] The nearer object wins from either side") {
	RAY_QUERY_SCENE(scene);
	const Ref<GaussianSplatAsset> asset = make_asset({ make_splat(Vector3()) });
	GaussianSplatNode3D *back = scene.add(asset, Transform3D(Basis(), Vector3(0, 0, -3)));
	GaussianSplatNode3D *front = scene.add(asset, Transform3D(Basis(), Vector3(0, 0, 3)));

	CHECK(scene.pick(Vector3(0, 0, 10), Vector3(0, 0, -10)));
	CHECK(scene.result->get_collider() == front);
	CHECK(scene.pick(Vector3(0, 0, -10), Vector3(0, 0, 10)));
	CHECK(scene.result->get_collider() == back);
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] Opacity accumulates: one faint splat never blocks, dense fog does") {
	RAY_QUERY_SCENE(scene);
	// Each splat covers 30 %: 0.30, 0.51, 0.657 after one, two and three. Index order is not depth order.
	GaussianSplatNode3D *fog = scene.add({ make_splat(Vector3(0, 0, 1), 0.3f), make_splat(Vector3(0, 0, 3), 0.3f), make_splat(Vector3(0, 0, 2), 0.3f) });

	CHECK(scene.pick_z());
	CHECK(scene.result->get_collider() == fog);
	CHECK(scene.result->get_splat_index() == 2);
	CHECK(scene.result->get_position().z == doctest::Approx(2.0));
	scene.parameters->set_alpha_threshold(0.25);
	CHECK(scene.pick_z());
	CHECK(scene.result->get_splat_index() == 1);
	scene.parameters->set_alpha_threshold(0.6);
	CHECK(scene.pick_z());
	CHECK(scene.result->get_splat_index() == 0);
	scene.parameters->set_alpha_threshold(0.7);
	CHECK_FALSE(scene.pick_z());

	// Across objects: the faint one in front does not block, but it counts. 0.657 of fog leaves 0.343, so a 0.3 splat
	// behind it lifts the total to 0.76.
	GaussianSplatNode3D *behind = scene.add({ make_splat(Vector3(), 0.3f) });
	CHECK(scene.pick_z());
	CHECK(scene.result->get_collider() == behind);

	// Node opacity multiplies in: at half strength the fog alone covers only 1 - 0.85^3 = 0.39.
	scene.parameters->set_alpha_threshold(0.5);
	behind->set_visible(false);
	fog->set_opacity(0.5f);
	CHECK_FALSE(scene.pick_z());
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] The world's opacity_multiplier and the project's alpha_clip apply as drawn") {
	RAY_QUERY_SCENE(scene);
	// Three splats of 15 % cover 1 - 0.85^3 = 0.39: not opaque enough.
	GaussianSplatNode3D *fog = scene.add({ make_splat(Vector3(0, 0, 1), 0.15f), make_splat(Vector3(0, 0, 2), 0.15f), make_splat(Vector3(0, 0, 3), 0.15f) });
	CHECK_FALSE(scene.pick_z());

	// The world's opacity_multiplier override, which the renderer multiplies into every splat (tile_binning.glsl): at 2
	// each covers 30 %, so the fog reaches 0.66 and is hit.
	Node3D *owner = memnew(Node3D);
	scene.root->add_child(owner);
	scene.nodes.push_back(owner->get_instance_id());
	GaussianSplatSceneDirector::WorldSubmission submission;
	submission.owner_id = owner->get_instance_id();
	submission.scenario = scene.world->get_scenario();
	submission.gaussian_data = make_data({ make_splat(Vector3(40, 40, 40)) });
	submission.bounds = AABB(Vector3(39, 39, 39), Vector3(2, 2, 2)); // Off the ray, so partial stays false.
	submission.desired_renderer_overrides[StringName("opacity_multiplier")] = 2.0;
	CHECK(scene.director->submit_world_submission(submission));
	CHECK(scene.pick_z());
	CHECK(scene.result->get_collider() == fog);
	CHECK_FALSE(scene.result->is_partial());
	CHECK(scene.result->get_position().z == doctest::Approx(2.0));

	// The project's alpha_clip drops a splat whose stored opacity is at or below it, before the multiplier: 0.15 stays
	// 0.15 against the clip even though it is drawn at 0.3.
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const StringName clip("rendering/gaussian_splatting/culling/alpha_clip");
	const bool had_clip = settings->has_setting(clip);
	const Variant old_clip = had_clip ? settings->get_setting(clip) : Variant();
	settings->set_setting(clip, 0.15);
	CHECK_FALSE(scene.pick_z());
	settings->set_setting(clip, 0.14);
	CHECK(scene.pick_z());
	CHECK(scene.result->get_collider() == fog);

	// Without the multiplier a single opaque splat is hit, and the same clip leaves it alone; above its opacity it is gone.
	scene.director->release_world_submission(owner->get_instance_id());
	fog->set_visible(false);
	GaussianSplatNode3D *solid = scene.add({ make_splat(Vector3(), 0.6f) });
	CHECK(scene.pick_z());
	CHECK(scene.result->get_collider() == solid);
	settings->set_setting(clip, 0.6);
	CHECK_FALSE(scene.pick_z());

	if (had_clip) {
		settings->set_setting(clip, old_clip);
	} else {
		settings->clear(clip);
	}
	CHECK(scene.pick_z());
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] An object moved in the same frame is hit where it is now") {
	RAY_QUERY_SCENE(scene);
	Node3D *parent = memnew(Node3D);
	scene.root->add_child(parent);
	scene.nodes.push_back(parent->get_instance_id());
	GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
	node->set_splat_asset(make_asset({ make_splat(Vector3()) }));
	parent->add_child(node);
	CHECK(scene.pick_z());

	// No frame and no transform notification in between.
	node->set_position(Vector3(2, 0, 0));
	CHECK_FALSE(scene.pick_z());
	CHECK(scene.pick_z(2));
	parent->set_position(Vector3(0, 3, 0));
	CHECK_FALSE(scene.pick_z(2));
	CHECK(scene.pick_z(2, 3));
	CHECK(scene.result->get_collider() == node);
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] Rotation and scale follow what the renderer draws") {
	RAY_QUERY_SCENE(scene);
	// Long on x: sigma 0.5 against 0.05. At one sigma 61 % is left.
	const Vector<Gaussian> stick = { make_splat(Vector3(), 1.0f, Vector3(0.5f, 0.05f, 0.05f)) };
	GaussianSplatNode3D *node = scene.add(stick);
	CHECK(scene.pick_z(0.5, 0));
	CHECK_FALSE(scene.pick_z(0, 0.5));

	// A quarter turn around z and twice the size: sigma 1 on y, 0.1 on x.
	node->set_transform(Transform3D(Basis(Vector3(0, 0, 1), Math::PI / 2).scaled(Vector3(2, 2, 2)), Vector3(3, 0, 0)));
	CHECK(scene.pick_z(3, 1));
	CHECK(scene.result->get_position().is_equal_approx(Vector3(3, 1, 0)));
	CHECK(scene.result->get_distance() == doctest::Approx(10.0));
	CHECK_FALSE(scene.pick_z(3.4, 0));

	// The splat's own rotation does the same.
	node->set_visible(false);
	scene.add({ make_splat(Vector3(), 1.0f, Vector3(0.5f, 0.05f, 0.05f), Quaternion(Vector3(0, 0, 1), Math::PI / 2)) });
	CHECK(scene.pick_z(0, 0.5));
	CHECK_FALSE(scene.pick_z(0.5, 0));

	// A non-uniform node scale is drawn with its largest axis on every axis.
	GaussianSplatNode3D *uneven = scene.add({ make_splat(Vector3()) }, Vector3(-5, 0, 0));
	uneven->set_scale(Vector3(1, 1, 4));
	CHECK(scene.pick_z(-5.4, 0));
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] The raster's scale limits apply after the node's scale") {
	RAY_QUERY_SCENE(scene);
	// The raster refuses a splat whose drawn scale leaves (0, 100] (tile_binning.glsl, project_gaussian_2d).
	// Sigma 200 in the asset, 2 as drawn: drawn, so hit.
	GaussianSplatNode3D *small = scene.add({ make_splat(Vector3(), 1.0f, Vector3(200, 200, 200)) }, Vector3(10, 0, 0));
	small->set_scale(Vector3(0.01, 0.01, 0.01));
	CHECK(scene.pick_z(11, 0));
	CHECK(scene.result->get_collider() == small);
	small->set_visible(false);

	// Sigma 0.2 in the asset, 200 as drawn: refused by the raster, so not hit.
	GaussianSplatNode3D *large = scene.add({ make_splat(Vector3(), 1.0f, Vector3(0.2f, 0.2f, 0.2f)) }, Vector3(0, 30, 0));
	large->set_scale(Vector3(1000, 1000, 1000));
	CHECK_FALSE(scene.pick_z(0, 30));
	// The same node at sigma 80 as drawn is hit, so it was the limit that refused it.
	large->set_scale(Vector3(400, 400, 400));
	CHECK(scene.pick_z(0, 30));
	CHECK(scene.result->get_collider() == large);
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] A thin visible sheet can be picked across its face") {
	RAY_QUERY_SCENE(scene);
	for (float thickness : { 1e-7f, 1e-20f }) {
		CAPTURE(thickness);
		GaussianSplatNode3D *sheet = scene.add({ make_splat(Vector3(), 1.0f, Vector3(1, 1, thickness)) });
		// With the second thickness the ray starts 1e21 sigma from the sheet.
		CHECK(scene.pick(Vector3(0.5, 0, 10), Vector3(0.5, 0, -9)));
		CHECK(scene.result->get_collider() == sheet);
		CHECK(scene.result->get_distance() == doctest::Approx(10.0));
		CHECK_FALSE(scene.pick_z(3.0, 0));
		sheet->set_visible(false);
	}
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] A grazing ray can enter a sheet whose squared thickness underflows float") {
	RAY_QUERY_SCENE(scene);
	const float thickness = 1e-24f;
	scene.add({ make_splat(Vector3(), 1.0f, Vector3(1, 1, thickness)) });
	const Vector3 from(-2, 0, 0.5f * thickness);
	const Vector3 to(2, 0, 0.5f * thickness);
	// At half a sigma off the plane, alpha = 0.99 * exp(-0.125) = 0.87367.
	scene.parameters->set_alpha_threshold(0.87);
	CHECK(scene.pick(from, to));
	CHECK(scene.result->get_distance() == doctest::Approx(2.0));
	scene.parameters->set_alpha_threshold(0.88);
	CHECK_FALSE(scene.pick(from, to));
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] A ray through the centre hits even with two tiny axes") {
	RAY_QUERY_SCENE(scene);
	scene.add({ make_splat(Vector3(), 1.0f, Vector3(1, 1e-20f, 1e-20f)) });
	CHECK(scene.pick(Vector3(0, 10, 10), Vector3(0, -1, -1)));
	CHECK(scene.result->get_position().is_zero_approx());
	// The same line translated by two sigma along the long axis has alpha below 0.5.
	CHECK_FALSE(scene.pick(Vector3(2, 10, 10), Vector3(2, -1, -1)));
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] Hidden objects are not hit") {
	RAY_QUERY_SCENE(scene);
	Node3D *parent = memnew(Node3D);
	scene.root->add_child(parent);
	scene.nodes.push_back(parent->get_instance_id());
	GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
	Gaussian lamp = make_splat(Vector3());
	lamp.semantic = gaussian_pack_semantic(2, 0);
	node->set_splat_asset(make_asset({ lamp }));
	parent->add_child(node);
	CHECK(scene.pick_z());

	node->set_visible(false);
	CHECK_FALSE(scene.pick_z());
	node->set_visible(true);
	CHECK(scene.pick_z());
	parent->set_visible(false);
	CHECK_FALSE(scene.pick_z());
	parent->set_visible(true);
	CHECK(scene.pick_z());

	node->set_hidden(true);
	CHECK_FALSE(scene.pick_z());
	node->set_hidden(false);
	CHECK(scene.pick_z());
	node->set_opacity(0.0f);
	CHECK_FALSE(scene.pick_z());
	node->set_opacity(1.0f);

	// One baked region switched off; the same override on another region changes nothing.
	Ref<GaussianSplatRegionOverride> off;
	off.instantiate();
	off->set_opacity(0.0f);
	node->set_region_override(1, off);
	CHECK(scene.pick_z());
	node->set_region_override(2, off);
	CHECK_FALSE(scene.pick_z());
	node->clear_region_override(2);
	// Without an own override a region inherits the whole-asset default (region 0).
	node->set_region_override(0, off);
	CHECK_FALSE(scene.pick_z());
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] pick_layer, pick_mask and exclude filter objects") {
	RAY_QUERY_SCENE(scene);
	const Ref<GaussianSplatAsset> asset = make_asset({ make_splat(Vector3()) });
	GaussianSplatNode3D *back = scene.add(asset, Transform3D(Basis(), Vector3(0, 0, -3)));
	GaussianSplatNode3D *front = scene.add(asset, Transform3D(Basis(), Vector3(0, 0, 3)));
	CHECK(front->get_pick_layer() == 1u);

	front->set_pick_layer(1u << 4);
	scene.parameters->set_pick_mask(1);
	CHECK(scene.pick_z());
	CHECK(scene.result->get_collider() == back);
	scene.parameters->set_pick_mask(1u << 4);
	CHECK(scene.pick_z());
	CHECK(scene.result->get_collider() == front);
	scene.parameters->set_pick_mask(1u << 5);
	CHECK_FALSE(scene.pick_z());

	scene.parameters->set_pick_mask(UINT32_MAX);
	TypedArray<Node> exclude;
	exclude.push_back(front);
	scene.parameters->set_exclude(exclude);
	CHECK(scene.parameters->get_exclude().size() == 1);
	CHECK(scene.pick_z());
	CHECK(scene.result->get_collider() == back);
	exclude.push_back(back);
	scene.parameters->set_exclude(exclude);
	CHECK_FALSE(scene.pick_z());
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] Changed splat data is picked in its new state") {
	RAY_QUERY_SCENE(scene);
	const Ref<GaussianSplatAsset> asset = make_asset({ make_splat(Vector3()) });
	scene.add(asset);
	CHECK(scene.pick_z());

	if (asset->populate_from_gaussian_data(make_data({ make_splat(Vector3(4, 0, 0)) })) != OK) {
		FAIL("The asset must take the new splats.");
		return;
	}
	SceneTree::get_singleton()->process(0.0);
	CHECK_FALSE(scene.pick_z());
	CHECK(scene.pick_z(4));
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] A new splat_asset is picked in the same frame") {
	RAY_QUERY_SCENE(scene);
	GaussianSplatNode3D *node = scene.add({ make_splat(Vector3()) });
	CHECK(scene.pick_z());

	// No process step in between: the asset is registered with the director when it is set.
	node->set_splat_asset(make_asset({ make_splat(Vector3(4, 0, 0)) }));
	CHECK_FALSE(scene.pick_z());
	CHECK(scene.pick_z(4));
	CHECK(scene.result->get_collider() == node);

	// Changed splats of the same asset, likewise.
	const Ref<GaussianSplatAsset> asset = node->get_splat_asset();
	CHECK(asset->populate_from_gaussian_data(make_data({ make_splat(Vector3(0, 4, 0)) })) == OK);
	CHECK_FALSE(scene.pick_z(4));
	CHECK(scene.pick_z(0, 4));
}

// #2028: an asset whose arrays were set one by one, as a script does it. It stays open for setters while it is drawn.
inline PackedFloat32Array ramp(int p_size, float p_from, float p_step) {
	PackedFloat32Array values;
	for (int i = 0; i < p_size; i++) { values.push_back(p_from + p_step * i); }
	return values;
}

inline Ref<GaussianSplatAsset> make_open_asset() {
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	asset->set_asset_type(GaussianSplatAsset::ASSET_TYPE_DYNAMIC);
	asset->set_positions(ramp(12, 0.0f, 0.1f));
	asset->set_scales(ramp(12, 0.1f, 0.01f));
	asset->set_sh_dc_coefficients(ramp(12, 0.0f, 0.1f));
	asset->set_opacity_logits(ramp(4, 1.0f, 0.1f));
	return asset;
}

inline bool same_payload(const Ref<GaussianData> &p_a, const Ref<GaussianData> &p_b) {
	if (p_a.is_null() || p_b.is_null()) { return p_a == p_b; }
	if (p_a->get_count() != p_b->get_count() || p_a->get_2d_mode() != p_b->get_2d_mode()) { return false; }
	for (int i = 0; i < p_a->get_count(); i++) {
		const Gaussian a = p_a->get_gaussian(i), b = p_b->get_gaussian(i);
		if (memcmp(&a, &b, sizeof(Gaussian)) != 0 || p_a->get_spherical_harmonics(i) != p_b->get_spherical_harmonics(i)) { return false; }
	}
	return true;
}

// Two objects draw one asset. A picture is the signal that comes before every draw, then what the renderer is given.
struct SharedOpenAsset {
	Scene &scene;
	Ref<GaussianSplatAsset> asset = make_open_asset();
	uint64_t rebuilds = 0; // Of the director's copy, for the last picture.

	explicit SharedOpenAsset(Scene &p_scene) : scene(p_scene) {
		scene.add(asset);
		scene.add(asset, Transform3D(Basis(), Vector3(0, 5, 0)));
		picture();
	}
	uint64_t generation() const { return scene.director->test_instance_asset_generation_for_scenario(scene.world->get_scenario()); }
	Ref<GaussianData> picture(uint64_t p_since = 0) {
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		rebuilds = generation() - p_since;
		scene.director->test_publish_drawn_world(scene.world->get_scenario());
		return scene.director->test_get_drawn_asset(scene.world->get_scenario(), GaussianSplatSceneDirector::test_asset_records_key(asset->get_instance_id()));
	}
	Ref<GaussianData> expected() const {
		Ref<GaussianData> data;
		asset->populate_gaussian_data(data);
		return data;
	}
};

TEST_CASE("[GaussianSplatting][SceneDirector][SceneTree] Every array setter of a drawn asset shows in the next picture (#2028)") {
	RAY_QUERY_SCENE(scene);
	SharedOpenAsset shared(scene);
	struct Step {
		const char *name;
		void (*set)(GaussianSplatAsset &);
	};
	const Step steps[] = {
		{ "set_positions", [](GaussianSplatAsset &a) { a.set_positions(ramp(12, 1.0f, 0.2f)); } },
		{ "set_scales", [](GaussianSplatAsset &a) { a.set_scales(ramp(12, 0.2f, 0.02f)); } },
		{ "set_rotations", [](GaussianSplatAsset &a) { a.set_rotations(ramp(16, 0.1f, 0.05f)); } },
		{ "set_sh_dc_coefficients", [](GaussianSplatAsset &a) { a.set_sh_dc_coefficients(ramp(12, 0.5f, 0.1f)); } },
		{ "set_sh_first_order_coefficients", [](GaussianSplatAsset &a) { a.set_sh_first_order_coefficients(ramp(36, 0.1f, 0.01f)); } },
		{ "set_sh_high_order_coefficients", [](GaussianSplatAsset &a) { a.set_sh_high_order_coefficients(ramp(60, 0.1f, 0.01f)); } },
		{ "set_sh_component_terms", [](GaussianSplatAsset &a) { a.set_sh_component_terms(3, 0); } },
		{ "set_opacity_logits", [](GaussianSplatAsset &a) { a.set_opacity_logits(ramp(4, -1.0f, 0.2f)); } },
		{ "set_palette_ids", [](GaussianSplatAsset &a) { a.set_palette_ids({ 1, 2, 3, 4 }); } },
		{ "set_painterly_flags", [](GaussianSplatAsset &a) { a.set_painterly_flags({ 1, 2, 3, 4 }); } },
		{ "set_brush_override_ids", [](GaussianSplatAsset &a) { a.set_brush_override_ids({ 4, 3, 2, 1 }); } },
		{ "set_normals", [](GaussianSplatAsset &a) { a.set_normals(ramp(12, 0.1f, 0.1f)); } },
		{ "set_brush_axes", [](GaussianSplatAsset &a) { a.set_brush_axes(ramp(8, 0.1f, 0.1f)); } },
		{ "set_stroke_ages", [](GaussianSplatAsset &a) { a.set_stroke_ages(ramp(4, 0.1f, 0.1f)); } },
		{ "set_import_metadata", [](GaussianSplatAsset &a) { Dictionary m = a.get_import_metadata(); m["gaussian_2d_mode"] = true; a.set_import_metadata(m); } },
		{ "no harmonics", [](GaussianSplatAsset &a) { a.set_sh_dc_coefficients({}); } }, // set_colors() counts only without them.
		{ "set_colors", [](GaussianSplatAsset &a) { a.set_colors({ Color(1, 0, 0), Color(0, 1, 0), Color(0, 0, 1), Color(1, 1, 0) }); } },
		{ "set_splat_count", [](GaussianSplatAsset &a) { a.set_splat_count(6); } },
		{ "set_positions, more splats", [](GaussianSplatAsset &a) { a.set_positions(ramp(24, 0.0f, 0.1f)); } },
		{ "set_positions, fewer splats", [](GaussianSplatAsset &a) { a.set_positions(ramp(9, 0.0f, 0.1f)); } },
	};
	for (const Step &step : steps) {
		CAPTURE(String(step.name));
		const Ref<GaussianData> before = shared.picture();
		const uint64_t since = shared.generation();
		step.set(**shared.asset);
		const Ref<GaussianData> after = shared.picture(since);
		CHECK(shared.rebuilds == 1);
		CHECK_FALSE(same_payload(before, after));
		CHECK(same_payload(after, shared.expected()));
	}
}

TEST_CASE("[GaussianSplatting][SceneDirector][SceneTree] Several setters in one frame cost one rebuild and show no state in between (#2028)") {
	RAY_QUERY_SCENE(scene);
	SharedOpenAsset shared(scene);
	const Ref<GaussianData> before = shared.picture();
	uint64_t since = shared.generation();
	shared.asset->set_positions(ramp(30, 0.0f, 0.1f));
	shared.asset->set_scales(ramp(30, 0.1f, 0.01f));
	shared.asset->set_rotations(ramp(40, 0.1f, 0.01f));
	shared.asset->set_sh_dc_coefficients(ramp(30, 0.0f, 0.1f));
	shared.asset->set_opacity_logits(ramp(10, 1.0f, 0.1f));
	scene.director->test_publish_drawn_world(scene.world->get_scenario()); // Nothing half set reaches the renderer.
	CHECK(scene.director->test_get_drawn_asset(scene.world->get_scenario(), GaussianSplatSceneDirector::test_asset_records_key(shared.asset->get_instance_id())) == before);
	const Ref<GaussianData> after = shared.picture(since);
	CHECK(shared.rebuilds == 1);
	CHECK(same_payload(after, shared.expected()));

	since = shared.generation();
	CHECK(shared.picture(since) == after); // Nothing was set.
	CHECK(shared.rebuilds == 0);

	// No splats left, and then some again.
	shared.asset->set_positions({});
	CHECK(shared.picture().is_null());
	shared.asset->set_positions(ramp(12, 0.0f, 0.1f));
	CHECK(same_payload(shared.picture(), shared.expected()));

	// A ray in the same frame meets the splats as they are set now, and the picture does not pay again.
	shared.asset->set_scales(ramp(12, 0.1f, 0.0f));
	shared.asset->set_opacity_logits(ramp(4, 9.0f, 0.0f));
	shared.picture();
	CHECK_FALSE(scene.pick_z(4));
	since = shared.generation();
	shared.asset->set_positions({ 4, 0, 0, 4, 0, 0, 4, 0, 0, 4, 0, 0 });
	CHECK(scene.pick_z(4));
	CHECK(same_payload(shared.picture(since), shared.expected()));
	CHECK(shared.rebuilds == 1);
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] An index is built when a ray comes near, or by prepare_ray_query()") {
	RAY_QUERY_SCENE(scene);
	scene.add({ make_splat(Vector3()) });
	CHECK(scene.pick_z()); // Also drops what earlier cases left in the cache, so the count below only grows.
	const uint32_t built = scene.director->get_built_ray_index_count();
	CHECK(built >= 1);

	GaussianSplatNode3D *aside = scene.add({ make_splat(Vector3(6, 0, 0)), make_splat(Vector3(8, 0, 0), 1.0f, Vector3(0.1f, 0.5f, 0.1f)) });
	CHECK(scene.pick_z());
	CHECK(scene.director->get_built_ray_index_count() == built);
	CHECK(scene.pick_z(8, 0.55)); // Only the long axis reaches this far: the bounds must not cut it off.
	CHECK(scene.result->get_collider() == aside);
	CHECK(scene.director->get_built_ray_index_count() == built + 1);

	GaussianSplatNode3D *hidden = scene.add({ make_splat(Vector3(0, 6, 0)) });
	hidden->hide();
	scene.director->prepare_ray_query(scene.world);
	CHECK(scene.director->get_built_ray_index_count() == built + 2);
	hidden->show();
	CHECK(scene.pick_z(0, 6));
	CHECK(scene.result->get_collider() == hidden);
	CHECK(scene.director->get_built_ray_index_count() == built + 2);
}

TEST_CASE("[GaussianSplatting][RayQuery] The index cache follows the data's content revision") {
	GaussianSplatRayIndexCache cache;
	Ref<GaussianData> data = make_data({ make_splat(Vector3()) });
	const GaussianSplatRayIndex &before = cache.get_or_build(data);
	if (before.get_nodes().size() != 1) {
		FAIL("One splat makes one node, got ", before.get_nodes().size());
		return;
	}
	CHECK(before.get_nodes()[0].max[0] == doctest::Approx(0.333).epsilon(0.01));

	// Same object, same count, new content.
	data->set_gaussian(0, make_splat(Vector3(4, 0, 0)));
	const GaussianSplatRayIndex &after = cache.get_or_build(data);
	if (after.get_nodes().size() != 1) {
		FAIL("One splat makes one node, got ", after.get_nodes().size());
		return;
	}
	CHECK(after.get_nodes()[0].max[0] == doctest::Approx(4.333).epsilon(0.01));
	CHECK(cache.size() == 1);

	// The entry of freed data goes when the next index is built.
	data = make_data({ make_splat(Vector3()) });
	cache.get_or_build(data);
	CHECK(cache.size() == 1);
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] A removed object is not hit, and a freed collider reads as null") {
	RAY_QUERY_SCENE(scene);
	GaussianSplatNode3D *node = scene.add({ make_splat(Vector3()) });
	CHECK(scene.pick_z());
	Scene::free_node(node);
	CHECK(scene.result->get_collider() == nullptr);
	CHECK(scene.result->get_collider_id() != 0);
	CHECK_FALSE(scene.pick_z());

	GaussianSplatNode3D *detached = scene.add({ make_splat(Vector3()) });
	CHECK(scene.pick_z());
	scene.root->remove_child(detached);
	CHECK_FALSE(scene.pick_z());
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] partial is set only by a world region on the ray before the hit") {
	RAY_QUERY_SCENE(scene);
	scene.add({ make_splat(Vector3()) });
	Node3D *owner = memnew(Node3D);
	scene.root->add_child(owner);
	scene.nodes.push_back(owner->get_instance_id());

	const auto submit = [&](const Vector3 &p_chunk_center, const String &p_refusal = String()) {
		StaticChunk chunk;
		chunk.bounds = AABB(p_chunk_center - Vector3(1, 1, 1), Vector3(2, 2, 2));
		chunk.center = p_chunk_center;
		chunk.radius = 2.0f;
		chunk.indices.push_back(0);
		GaussianSplatSceneDirector::WorldSubmission submission;
		submission.owner_id = owner->get_instance_id();
		submission.scenario = scene.world->get_scenario();
		submission.gaussian_data = make_data({ make_splat(p_chunk_center) });
		submission.static_chunks.push_back(chunk);
		// The whole world spans the ray; only its chunks may decide.
		submission.bounds = AABB(Vector3(-50, -50, -50), Vector3(100, 100, 100));
		submission.hlod_reason = p_refusal;
		return scene.director->submit_world_submission(submission);
	};

	CHECK(submit(Vector3(0, 0, 5))); // In front of the object: still returned, but open.
	CHECK(scene.pick_z());
	CHECK(scene.result->is_partial());
	CHECK(scene.result->get_collider() != nullptr);

	CHECK(submit(Vector3(0, 0, -5))); // Behind it.
	CHECK(scene.pick_z());
	CHECK_FALSE(scene.result->is_partial());
	CHECK_FALSE(scene.pick_z(0.8)); // Past the object, through the chunk.
	CHECK(scene.result->is_partial());
	CHECK_FALSE(scene.pick(Vector3(0.8, 0, 10), Vector3(0.8, 0, -3))); // Ends before the chunk.
	CHECK_FALSE(scene.result->is_partial());

	CHECK(submit(Vector3(7, 0, 5))); // Beside the ray.
	CHECK(scene.pick_z());
	CHECK_FALSE(scene.result->is_partial());

	// A world that is not drawn leaves nothing open. One in an old file never is, so a script that waits for the complete answer
	// must not wait for it.
	for (const char *refusal : { gs_hlod_auto_route::FILE_BACKED_TREE_REASON, gs_hlod_auto_route::FILE_BACKED_WORLD_REASON }) {
		CAPTURE(String(refusal));
		CHECK(submit(Vector3(0, 0, 5), refusal));
		CHECK(scene.pick_z());
		CHECK_FALSE(scene.result->is_partial());
	}
	// Nor does one submitted without splats, which keeps its bounds: GaussianSplatWorld3D does that for a transform nothing can
	// place, whatever reason it names.
	const auto submit_empty = [&](const String &p_reason) {
		GaussianSplatSceneDirector::WorldSubmission submission;
		submission.owner_id = owner->get_instance_id();
		submission.scenario = scene.world->get_scenario();
		submission.transform = owner->get_global_transform();
		submission.bounds = AABB(Vector3(-50, -50, -50), Vector3(100, 100, 100));
		submission.hlod_reason = p_reason;
		return scene.director->submit_world_submission(submission);
	};
	CHECK(submit_empty("hlod_paged_materialize_over_ram_budget"));
	CHECK(scene.pick_z());
	CHECK_FALSE(scene.result->is_partial());
	for (const char *reason : { "hlod_world_transform_unsupported", "some_other_reason" }) {
		CAPTURE(String(reason));
		owner->set_scale(Vector3(1, 2, 1));
		CHECK(submit_empty(reason));
		CHECK(scene.pick_z());
		CHECK_FALSE(scene.result->is_partial());
		owner->set_scale(Vector3(1, 1, 1)); // Placeable again in the same frame: the world comes back, so it is open.
		CHECK(scene.pick_z());
		CHECK(scene.result->is_partial());
	}
	CHECK(submit(Vector3(0, 0, 5)));
	owner->set_scale(Vector3(1, 2, 1)); // Stretched in the same frame: the world goes.
	CHECK(scene.pick_z());
	CHECK_FALSE(scene.result->is_partial());
	owner->set_scale(Vector3(1, 1, 1));
	CHECK(scene.pick_z());
	CHECK(scene.result->is_partial());
	owner->set_visible(false);
	CHECK(scene.pick_z());
	CHECK_FALSE(scene.result->is_partial());
	scene.director->release_world_submission(owner->get_instance_id());
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] partial follows the HLOD leaves and the world node's transform") {
	RAY_QUERY_SCENE(scene);
	scene.add({ make_splat(Vector3(0, 0, -8)) });
	Node3D *owner = memnew(Node3D);
	scene.root->add_child(owner);
	scene.nodes.push_back(owner->get_instance_id());

	// A root over the whole ray with two leaves, at x = 0 and x = 6.
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	snapshot.instantiate();
	const double centers[3][3] = { { 3, 0, 0 }, { 0, 0, 0 }, { 6, 0, 0 } };
	const real_t extents[3] = { 5, 1, 1 };
	for (int i = 0; i < 3; i++) {
		GaussianSplatHlodRuntimeData::Node node;
		CHECK(gs_world_frame::PreciseCoord::from_doubles(centers[i], node.precise_center));
		node.topology.aabb_min = Vector3(-extents[i], -extents[i], -extents[i]);
		node.topology.aabb_max = Vector3(extents[i], extents[i], extents[i]);
		node.topology.first_child = i == 0 ? 1 : 0;
		node.topology.child_count = i == 0 ? 2 : 0;
		snapshot->nodes.push_back(node);
	}
	GaussianSplatSceneDirector::WorldSubmission submission;
	submission.owner_id = owner->get_instance_id();
	submission.scenario = scene.world->get_scenario();
	submission.gaussian_data = make_data({ make_splat(Vector3()) });
	submission.hlod_snapshot = snapshot;
	submission.bounds = AABB(Vector3(-50, -50, -50), Vector3(100, 100, 100));
	CHECK(scene.director->submit_world_submission(submission));

	CHECK(scene.pick_z());
	CHECK(scene.result->is_partial());
	scene.pick_z(3); // Inside the root's box, between the leaves.
	CHECK_FALSE(scene.result->is_partial());
	scene.pick_z(6);
	CHECK(scene.result->is_partial());

	owner->set_position(Vector3(3, 0, 0)); // Same frame.
	CHECK(scene.pick_z());
	CHECK_FALSE(scene.result->is_partial());
	scene.pick_z(3);
	CHECK(scene.result->is_partial());
	scene.director->release_world_submission(owner->get_instance_id());
}

TEST_CASE("[GaussianSplatting][RayQuery][SceneTree] The index finds what testing every splat finds") {
	RAY_QUERY_SCENE(scene);
	RandomPCG random(20261214);
	const auto unit = [&random]() { return real_t(random.randf() * 2.0 - 1.0); };
	Vector<Gaussian> splats;
	for (int i = 0; i < 3000; i++) {
		const Vector3 scale(Math::exp(unit() * 1.2f) * 0.08f, Math::exp(unit() * 1.2f) * 0.08f, Math::exp(unit() * 1.2f) * 0.08f);
		const Quaternion rotation = Quaternion(Vector3(unit(), unit(), unit() + 2).normalized(), unit() * 3);
		splats.push_back(make_splat(Vector3(unit(), unit(), unit()) * 3, 0.2f + 0.3f * Math::abs(float(unit())), scale, rotation));
	}
	const Ref<GaussianSplatAsset> asset = make_asset(splats);
	scene.add(asset);

	struct Passed {
		double t;
		double alpha;
		int splat;
		bool operator<(const Passed &p_other) const { return t < p_other.t; }
	};
	int hits = 0;
	int misses = 0;
	int wrong = 0;
	for (int ray = 0; ray < 300; ray++) {
		const Vector3 from = Vector3(unit(), unit(), unit()).normalized() * 12;
		const Vector3 to = Vector3(unit(), unit(), unit()) * 8 - from;
		// Reference: every splat by its inverse covariance, sorted by depth, then accumulated.
		Vector<Passed> passed;
		for (int i = 0; i < splats.size(); i++) {
			const Basis axes(splats[i].rotation);
			const Vector3 s = splats[i].scale;
			const Basis precision = axes * Basis::from_scale(Vector3(1 / (s.x * s.x), 1 / (s.y * s.y), 1 / (s.z * s.z))) * axes.transposed();
			const Vector3 direction = to - from;
			const Vector3 offset = from - splats[i].position;
			const double t = -double(offset.dot(precision.xform(direction))) / double(direction.dot(precision.xform(direction)));
			const Vector3 nearest = offset + direction * t;
			const double q = nearest.dot(precision.xform(nearest));
			const double alpha = splats[i].opacity * Math::exp(-0.5 * q);
			if (t >= 0 && t <= 1 && q <= 11.08252716 && alpha > 1.0 / 255.0) {
				passed.push_back({ t, alpha, i });
			}
		}
		passed.sort();
		double transmittance = 1.0;
		int expected = -1;
		double margin = 1.0; // Distance of the accumulated opacity from the threshold; a near tie proves nothing.
		for (const Passed &item : passed) {
			transmittance *= 1.0 - item.alpha;
			margin = MIN(margin, Math::abs(transmittance - 0.5));
			if (transmittance <= 0.5) {
				expected = item.splat;
				break;
			}
		}
		if (margin < 1e-3) {
			continue;
		}
		const bool hit = scene.pick(from, to);
		(expected >= 0 ? hits : misses)++;
		if (hit != (expected >= 0) || scene.result->get_splat_index() != expected) {
			wrong++;
		}
	}
	CHECK(wrong == 0);
	// Both outcomes must have occurred, or the comparison shows little.
	CHECK(hits > 50);
	CHECK(misses > 20);
}

#undef RAY_QUERY_SCENE

} // namespace TestGaussianSplatRayQuery

#endif // TESTS_ENABLED || TOOLS_ENABLED
