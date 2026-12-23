#pragma once

#include "test_import_source_guard.h"

#include "../core/gaussian_splat_asset.h"
#include "../io/gs_embedded_splats.h"
#ifdef TOOLS_ENABLED
#include "../editor/gaussian_world_file_offer.h"
#endif

#include "scene/3d/node_3d.h"
#include "scene/resources/atlas_texture.h"
#include "scene/resources/material.h"
#include "scene/resources/mesh.h"
#include "scene/resources/placeholder_textures.h"

// Splats without a file inside a scene or resource (#1795). The editor half is a step of the runtime scenario
// "Imported Splat Sources Survive Scene Save".
namespace TestEmbeddedSplats {

using TestImportSourceGuard::ImportedWorld;
using TestImportSourceGuard::SilencedErrors;

inline String temp_path(const String &p_name) {
	return OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_embedded_%d_%s", int64_t(OS::get_singleton()->get_ticks_usec()), p_name));
}

// Root "Level" with one GaussianSplatWorld3D per world, "World0", "World1", ...
inline Ref<PackedScene> scene_of(const Vector<Ref<GaussianSplatWorld>> &p_worlds) {
	Node3D *root = memnew(Node3D);
	root->set_name("Level");
	for (int i = 0; i < p_worlds.size(); ++i) {
		GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
		node->set_name(vformat("World%d", i));
		node->set_world(p_worlds[i]);
		root->add_child(node);
		node->set_owner(root);
	}
	Ref<PackedScene> scene;
	scene.instantiate();
	CHECK(scene->pack(root) == OK);
	memdelete(root);
	return scene;
}

// The splats of node p_node after loading the scene file again; -1 without a world.
inline int64_t loaded_splats(const String &p_scene, const NodePath &p_node) {
	const Ref<PackedScene> scene = ResourceLoader::load(p_scene, "", ResourceFormatLoader::CACHE_MODE_IGNORE);
	if (scene.is_null()) { return -1; }
	Node *root = scene->instantiate();
	const GaussianSplatWorld3D *node = Object::cast_to<GaussianSplatWorld3D>(root->get_node_or_null(p_node));
	const int64_t splats = node && node->get_world().is_valid() ? int64_t(node->get_world()->get_splat_count()) : -1;
	memdelete(root);
	return splats;
}

TEST_CASE("[GaussianSplatting][WorldIO] embedded splats: saving a scene that loses splats says so and names the node, one that loses none is silent") {
	const Ref<GaussianSplatWorld> world = ImportedWorld::build(0.0f);
	for (const char *extension : { "tscn", "scn" }) {
		const String path = temp_path(String("scene.") + extension);
		SilencedErrors errors;
		CHECK(ResourceSaver::save(scene_of({ world, world }), path) == OK);
		const String said = errors.take();
		CHECK_MESSAGE((said.contains(path) && said.contains("node 'World0', property 'world' (GaussianSplatWorld, 8 splats)") && said.contains("save_to_file()")), said);
		CHECK_MESSAGE(said.count("8 splats") == 1, "one world, named once: ", said);
		CHECK_MESSAGE(loaded_splats(path, NodePath("World0")) == 0, "if this holds the splats now, the message is wrong");
		DirAccess::remove_absolute(path);
	}
	// A GaussianData anywhere in what a node or a resource stores.
	Array list;
	list.push_back(7);
	Dictionary dictionary;
	dictionary["deep"] = list;
	list.push_back(world->get_gaussian_data());
	Ref<Resource> holder;
	holder.instantiate();
	holder->set_meta("numbers", dictionary);
	Node3D *root = memnew(Node3D);
	root->set_name("Level");
	root->set_meta("kept", holder);
	Ref<PackedScene> scene;
	scene.instantiate();
	CHECK(scene->pack(root) == OK);
	memdelete(root);
	const gs_embedded_splats::Search in_scene = gs_embedded_splats::find(scene);
	CHECK((in_scene.places.size() == 1 && in_scene.places[0].where == "node 'Level', property 'metadata/kept'" && in_scene.places[0].splats == 8u));
	for (const char *extension : { "tres", "res" }) {
		const String path = temp_path(String("holder.") + extension);
		SilencedErrors errors;
		CHECK(ResourceSaver::save(holder, path) == OK);
		const String said = errors.take();
		CHECK_MESSAGE(said.contains("property 'metadata/numbers' (GaussianData, 8 splats)"), said);
		DirAccess::remove_absolute(path);
	}
	CHECK(gs_embedded_splats::find(world->get_gaussian_data()).places.size() == 1);

	// Nothing is lost here: an asset stores its arrays, an empty world has none, a world with a file is a reference.
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	asset->set_splat_count(1);
	asset->set_positions({ 1.0f, 2.0f, 3.0f });
	Ref<GaussianSplatWorld> empty;
	empty.instantiate();
	ImportedWorld file(false);
	DirAccess::remove_absolute(file.path + ".import"); // The loader would look for the imported copy, which this fixture has not.
	const Ref<PackedScene> with_file = scene_of({ file.world, empty });
	const String path = temp_path("silent.tscn");
	{
		SilencedErrors errors;
		CHECK(ResourceSaver::save(with_file, path) == OK);
		CHECK_MESSAGE(errors.take().is_empty(), "a scene that loses nothing was reported");
	}
	CHECK(loaded_splats(path, NodePath("World0")) == 8);
	DirAccess::remove_absolute(path);
	CHECK(gs_embedded_splats::find(asset).places.is_empty());
	CHECK_MESSAGE(gs_embedded_splats::find(with_file, ResourceSaver::FLAG_BUNDLE_RESOURCES).places.size() == 1, "bundling stores the world itself");
}

TEST_CASE("[GaussianSplatting][WorldIO] embedded splats: bundling stores an instanced scene as well, so the splats in it are looked for") {
	const Ref<PackedScene> inner = scene_of({ ImportedWorld::build(0.0f) });
	inner->set_path("res://godotgs_embedded_inner.tscn", true); // only a name in the resource cache; no file is written
	Node3D *root = memnew(Node3D);
	root->set_name("Outer");
	Node *instance = inner->instantiate();
	instance->set_name("Harbour");
	root->add_child(instance);
	instance->set_owner(root);
	Ref<PackedScene> outer;
	outer.instantiate();
	CHECK(outer->pack(root) == OK);
	memdelete(root);
	if (outer->get_state()->get_node_count() != 2 || outer->get_state()->get_node_instance(1) != inner) {
		FAIL("fixture: the outer scene does not instance the inner one");
		return;
	}
	CHECK_MESSAGE(gs_embedded_splats::find(outer).places.is_empty(), "a reference to a scene file loses nothing here");
	const gs_embedded_splats::Search bundled = gs_embedded_splats::find(outer, ResourceSaver::FLAG_BUNDLE_RESOURCES);
	CHECK((bundled.places.size() == 1 && bundled.places[0].where == "node 'Harbour', instanced scene" && bundled.places[0].splats == 8u));
	inner->set_path(String());
}

inline Node3D *root_named(const char *p_name) {
	Node3D *root = memnew(Node3D);
	root->set_name(p_name);
	return root;
}

// Packs and frees p_root; the one place with 8 splats, or how many places there are.
inline String found_at(Node3D *p_root) {
	Ref<PackedScene> scene;
	scene.instantiate();
	CHECK(scene->pack(p_root) == OK);
	memdelete(p_root);
	const gs_embedded_splats::Search search = gs_embedded_splats::find(scene);
	return search.places.size() == 1 && search.places[0].splats == 8u ? search.places[0].where : vformat("%d places", search.places.size());
}

TEST_CASE("[GaussianSplatting][WorldIO] embedded splats: resources inside textures and signal arguments are searched") {
	const Ref<GaussianSplatWorld> world = ImportedWorld::build(0.0f);
	{
		Ref<PlaceholderTexture2D> inner;
		inner.instantiate();
		inner->set_meta("world", world);
		Ref<AtlasTexture> atlas;
		atlas.instantiate();
		atlas->set_atlas(inner);
		Node3D *root = root_named("Picture");
		root->set_meta("texture", atlas);
		CHECK(found_at(root) == String("node 'Picture', property 'metadata/texture'"));
	}
	{
		Node3D *root = root_named("Caller");
		root->connect("ready", Callable(root, "set_meta").bind("world", world), Object::CONNECT_PERSIST);
		CHECK(found_at(root) == String("signal 'ready'"));
	}
}

// A mesh surface needs a RenderingServer, which the [WorldIO] lane has not.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] embedded splats: the materials of mesh surfaces are searched") {
	Ref<StandardMaterial3D> material;
	material.instantiate();
	material->set_meta("world", ImportedWorld::build(0.0f));
	Array arrays;
	arrays.resize(Mesh::ARRAY_MAX);
	arrays[Mesh::ARRAY_VERTEX] = PackedVector3Array({ Vector3(0, 0, 0), Vector3(1, 0, 0), Vector3(0, 1, 0) });
	Ref<ArrayMesh> mesh;
	mesh.instantiate();
	mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
	mesh->surface_set_material(0, material);
	Node3D *root = root_named("Quay");
	root->set_meta("mesh", mesh);
	CHECK(found_at(root) == String("node 'Quay', property 'metadata/mesh'"));
}

TEST_CASE("[GaussianSplatting][WorldIO] embedded splats: the search ends on cycles, on deep nesting and on large arrays") {
	const Ref<GaussianSplatWorld> world = ImportedWorld::build(0.0f);
	Array cyclic;
	cyclic.push_back(cyclic);
	Ref<Resource> first, second;
	first.instantiate();
	second.instantiate();
	first->set_meta("next", second);
	second->set_meta("next", first);
	second->set_meta("list", cyclic);
	second->set_meta("world", world);
	const gs_embedded_splats::Search in_cycle = gs_embedded_splats::find(first);
	CHECK((in_cycle.places.size() == 1 && in_cycle.complete));
	CHECK(in_cycle.values < 100u);
	first->remove_meta("next");
	cyclic.clear();

	Array deep;
	deep.push_back(world);
	for (int i = 0; i < 1000; ++i) {
		Array outer;
		outer.push_back(deep);
		deep = outer;
	}
	Ref<Resource> holder;
	holder.instantiate();
	holder->set_meta("deep", deep);
	const gs_embedded_splats::Search in_depth = gs_embedded_splats::find(holder);
	CHECK((in_depth.places.is_empty() && !in_depth.complete));
	{
		SilencedErrors errors;
		gs_embedded_splats::report(in_depth, "res://deep.tres");
		CHECK_MESSAGE(errors.take().contains("res://deep.tres"), "a search that stopped must not look like one that found nothing");
	}
	// The same array stored many times is looked at once.
	Array numbers;
	numbers.resize(100000);
	numbers.fill(1);
	Array many;
	for (int i = 0; i < 10000; ++i) { many.push_back(numbers); }
	many.push_back(world);
	Ref<Resource> large;
	large.instantiate();
	large->set_meta("many", many);
	const gs_embedded_splats::Search in_large = gs_embedded_splats::find(large);
	CHECK((in_large.places.size() == 1 && in_large.complete && in_large.values < 200000u));
}

#ifdef TOOLS_ENABLED
struct Question {
	static inline int asked = 0;
	static inline bool yes = false;
	static inline String text;
	static bool ask(const String &p_text) {
		++asked;
		text = p_text;
		return yes;
	}
	// What the savers do with the plugin's offer, for a save the editor started.
	static void offer(const Vector<gs_embedded_splats::Place> &p_places, const String &p_path) { gs_world_file_offer::give_files(p_places, p_path, &ask); }
	Question() {
		gs_world_file_offer::uninstall();
		gs_embedded_splats::set_offer(&offer);
		asked = 0;
	}
	~Question() { gs_world_file_offer::uninstall(); }
};

TEST_CASE("[GaussianSplatting][WorldIO] embedded splats: a yes writes each world to a file next to the scene and the scene refers to it") {
	const Question question;
	Question::yes = true;
	const String path = temp_path("level.tscn");
	const String taken = path.get_basename() + "_World0.gsplatworld";
	const Vector<uint8_t> foreign = { 1, 2, 3 };
	FileAccess::open(taken, FileAccess::WRITE)->store_buffer(foreign);
	const Ref<GaussianSplatWorld> worlds[] = { ImportedWorld::build(0.0f), ImportedWorld::build(4.0f) };
	const Ref<PackedScene> scene = scene_of({ worlds[0], worlds[1] });
	SilencedErrors errors;
	CHECK(ResourceSaver::save(scene, path) == OK);
	CHECK_MESSAGE(errors.take().is_empty(), "nothing was lost, so nothing is reported");
	CHECK(Question::asked == 1);
	CHECK_MESSAGE((Question::text.contains("2 splat world") && Question::text.contains("16 splats") && Question::text.contains("World1")), Question::text);
	CHECK(worlds[0]->get_path() == path.get_basename() + "_World0_2.gsplatworld");
	CHECK(worlds[1]->get_path() == path.get_basename() + "_World1.gsplatworld");
	CHECK_MESSAGE(FileAccess::get_file_as_bytes(taken) == foreign, "an existing file was overwritten");
	CHECK(loaded_splats(path, NodePath("World0")) == 8);
	CHECK(loaded_splats(path, NodePath("World1")) == 8);
	gs_world_file_offer::idle();
	CHECK(ResourceSaver::save(scene, path) == OK);
	CHECK_MESSAGE(Question::asked == 1, "a world that has a file is not asked about");
	for (const Ref<GaussianSplatWorld> &world : worlds) {
		DirAccess::remove_absolute(world->get_path());
		world->set_path(String());
	}
	DirAccess::remove_absolute(taken);
	DirAccess::remove_absolute(path);
}

TEST_CASE("[GaussianSplatting][WorldIO] embedded splats: one question per save action, none after a no until the world changes, and a write that fails changes nothing") {
	const Question question;
	Question::yes = false;
	const Ref<GaussianSplatWorld> world = ImportedWorld::build(0.0f), other = ImportedWorld::build(4.0f);
	const Ref<PackedScene> scene = scene_of({ world }), second = scene_of({ other });
	const String path = temp_path("declined.tscn"), second_path = temp_path("second.tscn");
	SilencedErrors errors;
	const auto save = [&](const Ref<PackedScene> &p_scene, const String &p_path) {
		errors.text = String();
		CHECK(ResourceSaver::save(p_scene, p_path) == OK);
		return errors.take().contains("8 splats");
	};
	CHECK_MESSAGE(save(scene, path), "after a no the message stays");
	CHECK(save(second, second_path)); // The same action: "Save All Scenes".
	CHECK_MESSAGE(Question::asked == 1, "asked again within one save action");
	CHECK(world->is_built_in());
	gs_world_file_offer::idle();
	for (int i = 0; i < 3; ++i) {
		CHECK(save(scene, path));
		gs_world_file_offer::idle();
	}
	CHECK_MESSAGE(Question::asked == 1, "asked again about a world that did not change");
	world->set_metadata(Dictionary());
	CHECK(save(second, second_path));
	gs_world_file_offer::idle();
	CHECK_MESSAGE(Question::asked == 1, "another world changed, not this one");
	CHECK(save(scene, path));
	gs_world_file_offer::idle();
	CHECK_MESSAGE(Question::asked == 2, "the world changed, so the answer may be another one");

	// The folder does not exist: no file, the world stays in the scene, and the message says what is lost.
	world->set_metadata(Dictionary());
	Question::yes = true;
	const String nowhere = temp_path("missing_folder").path_join("level.tscn");
	errors.text = String();
	const gs_embedded_splats::Search left = gs_embedded_splats::before_save(scene, nowhere, 0);
	CHECK(Question::asked == 3);
	CHECK((left.places.size() == 1 && world->is_built_in() && world->get_splat_count() == 8u));
	CHECK(errors.take().contains("could not be written"));
	CHECK_FALSE(DirAccess::exists(nowhere.get_base_dir()));
	DirAccess::remove_absolute(path);
	DirAccess::remove_absolute(second_path);
}
#endif // TOOLS_ENABLED

} // namespace TestEmbeddedSplats
