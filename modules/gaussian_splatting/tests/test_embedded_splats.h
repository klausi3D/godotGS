#pragma once

#include "test_import_source_guard.h"

#include "../core/gaussian_splat_asset.h"
#include "../io/gs_embedded_splats.h"
#ifdef TOOLS_ENABLED
#include "../editor/gaussian_world_file_plugin.h"
#endif

#include "scene/3d/node_3d.h"
#include "scene/resources/animation.h"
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

TEST_CASE("[GaussianSplatting][WorldIO] embedded splats: what an asset, an empty world and a scene hold besides their own data is searched") {
	const auto where = [](const Ref<Resource> &p_resource) {
		const gs_embedded_splats::Search search = gs_embedded_splats::find(p_resource);
		return search.places.size() == 1 && search.places[0].splats == 8u ? search.places[0].where : vformat("%d places", search.places.size());
	};
	const Ref<GaussianSplatWorld> world = ImportedWorld::build(0.0f);
	Dictionary with_world;
	with_world["world"] = world;
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	asset->set_import_metadata(with_world);
	CHECK(where(asset) == String("property 'import/metadata'"));
	asset->set_import_metadata(Dictionary());
	asset->set_meta("world", world);
	CHECK(where(asset) == String("property 'metadata/world'"));
	// A world with splats is one loss, its GaussianData is not a second one, and what else it holds is searched, too.
	const Ref<GaussianSplatWorld> outer = ImportedWorld::build(2.0f);
	CHECK(gs_embedded_splats::find(outer).places.size() == 1);
	outer->set_metadata(with_world);
	const gs_embedded_splats::Search nested = gs_embedded_splats::find(outer);
	CHECK((nested.places.size() == 2 && nested.places[0].holder == outer && nested.places[1].holder == world));
	Ref<GaussianSplatWorld> empty_world;
	empty_world.instantiate();
	empty_world->set_metadata(with_world);
	CHECK(where(empty_world) == String("property 'metadata'"));
	Ref<GaussianData> empty_data;
	empty_data.instantiate();
	empty_data->set_meta("world", world);
	CHECK(where(empty_data) == String("property 'metadata/world'"));
	Node3D *root = root_named("Level");
	Ref<PackedScene> scene;
	scene.instantiate();
	CHECK(scene->pack(root) == OK);
	memdelete(root);
	scene->set_meta("world", world);
	CHECK(where(scene) == String("property 'metadata/world'"));
}

TEST_CASE("[GaussianSplatting][WorldIO] embedded splats: values that a getter builds for the call are all searched") {
	// The arguments of each connection and the keys of each track are new arrays or dictionaries. Freed between two calls, the
	// second one may get the address of the first, and an address alone does not tell them apart.
	const Ref<GaussianSplatWorld> world = ImportedWorld::build(0.0f);
	{
		Node3D *root = root_named("Caller");
		const char *signals[] = { "child_entered_tree", "child_exiting_tree", "ready", "renamed", "tree_entered", "tree_exited", "tree_exiting", "visibility_changed" };
		// Methods that exist: connect() refuses the others. None of them is called.
		const char *methods[] = { "add_to_group", "remove_from_group", "set_meta", "set_name", "set_physics_process", "set_process", "set_process_input", "set_visible" };
		for (const char *signal : signals) {
			for (const char *method : methods) {
				const bool last = signal == signals[7] && method == methods[7];
				root->connect(signal, Callable(root, method).bind("argument", last ? Variant(world) : Variant(1)), Object::CONNECT_PERSIST);
			}
		}
		Ref<PackedScene> scene;
		scene.instantiate();
		CHECK(scene->pack(root) == OK);
		memdelete(root);
		if (scene->get_state()->get_connection_count() != 64) {
			FAIL("fixture: the scene stores ", scene->get_state()->get_connection_count(), " connections");
			return;
		}
		const gs_embedded_splats::Search search = gs_embedded_splats::find(scene);
		// Also when the one with the world is found by luck: the scene, two arguments for each connection, and what the world itself is.
		CHECK_MESSAGE(search.values == 1u + 64u * 2u + gs_embedded_splats::find(world).values, "searched ", search.values);
		CHECK((search.places.size() == 1 && search.places[0].where == "signal 'visibility_changed'"));
	}
	{
		Ref<Animation> animation;
		animation.instantiate();
		for (int i = 0; i < 6; ++i) {
			const int track = animation->add_track(Animation::TYPE_VALUE);
			animation->track_set_path(track, NodePath(vformat("Node%d:world", i)));
			animation->track_insert_key(track, 0.0, i == 5 ? Variant(world) : Variant(1));
		}
		Node3D *root = root_named("Player");
		root->set_meta("animation", animation);
		CHECK(found_at(root) == String("node 'Player', property 'metadata/animation'"));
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

TEST_CASE("[GaussianSplatting][WorldIO] embedded splats: a node warns before the save about a world that its scene cannot store") {
	const auto warns = [](const Ref<GaussianSplatWorld> &p_world) {
		GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
		node->set_world(p_world);
		const String warnings = String("\n").join(node->get_configuration_warnings());
		CHECK(node->has_world_without_file() == warnings.contains("Save World as File"));
		memdelete(node);
		return warnings.contains("has no file") && warnings.contains("8 splats");
	};
	const Ref<GaussianSplatWorld> world = ImportedWorld::build(0.0f);
	CHECK(warns(world));
	world->set_path_cache("res://level.tscn::GaussianSplatWorld_1"); // after its scene was saved
	CHECK(warns(world));
	world->set_path_cache("res://level_World.gsplatworld");
	CHECK_FALSE(warns(world));
	Ref<GaussianSplatWorld> empty;
	empty.instantiate();
	CHECK_FALSE(warns(empty));
	CHECK_FALSE(warns(Ref<GaussianSplatWorld>()));
}

TEST_CASE("[GaussianSplatting][WorldIO] embedded splats: a world that a script builds again at every start is marked with _skip_save_ and not reported") {
	const Ref<GaussianSplatWorld> world = ImportedWorld::build(0.0f);
	world->set_meta("_skip_save_", true);
	GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
	node->set_world(world);
	CHECK_FALSE(node->has_world_without_file());
	CHECK_FALSE(String("\n").join(node->get_configuration_warnings()).contains("has no file"));
	memdelete(node);
	for (const char *extension : { "tscn", "scn" }) {
		const String path = temp_path(String("built_by_script.") + extension);
		SilencedErrors errors;
		CHECK(ResourceSaver::save(scene_of({ world }), path) == OK);
		CHECK_MESSAGE(errors.take().is_empty(), "the script says that nothing is lost");
		CHECK_MESSAGE(loaded_splats(path, NodePath("World0")) == -1, "the scene stores no world at all");
		DirAccess::remove_absolute(path);
	}
}

#ifdef TOOLS_ENABLED
TEST_CASE("[GaussianSplatting][WorldIO] embedded splats: 'Save World as File' reaches the nodes that the scene stores, also in an instance with editable children") {
	const Ref<GaussianSplatWorld> world = ImportedWorld::build(0.0f);
	const auto add = [&](const char *p_name, Node *p_parent, Node *p_owner) {
		GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
		node->set_name(p_name);
		node->set_world(world);
		p_parent->add_child(node);
		node->set_owner(p_owner);
		return node;
	};
	Node3D *root = root_named("Level"), *instance = root_named("Harbour");
	root->add_child(instance);
	instance->set_owner(root);
	GaussianSplatWorld3D *own = add("Own", root, root), *inside = add("Inside", instance, instance);
	add("OfATool", root, nullptr); // Not stored: nobody owns it.
	Vector<GaussianSplatWorld3D *> nodes = GaussianWorldFileInspectorPlugin::nodes_with_world(root, world);
	CHECK((nodes.size() == 1 && nodes[0] == own));
	root->set_editable_instance(instance, true);
	nodes = GaussianWorldFileInspectorPlugin::nodes_with_world(root, world);
	CHECK((nodes.size() == 2 && nodes.has(own) && nodes.has(inside)));
	CHECK(GaussianWorldFileInspectorPlugin::nodes_with_world(root, ImportedWorld::build(1.0f)).is_empty());
	memdelete(root);
}

TEST_CASE("[GaussianSplatting][WorldIO] embedded splats: 'Save World as File' takes a free name and tells what the file does not store") {
	const String scene = temp_path("level.tscn");
	const String first = scene.get_basename() + "_Old_Town.gsplatworld", second = scene.get_basename() + "_Old_Town_2.gsplatworld";
	CHECK(GaussianWorldFileInspectorPlugin::proposed_path(scene, "Old:Town") == first);
	const Vector<uint8_t> foreign = { 1, 2, 3 };
	FileAccess::open(first, FileAccess::WRITE)->store_buffer(foreign);
	CHECK(GaussianWorldFileInspectorPlugin::proposed_path(scene, "Old:Town") == second);
	FileAccess::open(second + ".import", FileAccess::WRITE)->store_buffer(foreign); // The source is gone, its import settings are not.
	CHECK(GaussianWorldFileInspectorPlugin::proposed_path(scene, "Old:Town") == scene.get_basename() + "_Old_Town_3.gsplatworld");
	DirAccess::remove_absolute(first);
	DirAccess::remove_absolute(second + ".import");
	CHECK(GaussianWorldFileInspectorPlugin::proposed_path(String(), "World").begins_with("res://World"));

	const Ref<GaussianSplatWorld> world = ImportedWorld::build(0.0f);
	world->set_metadata(Dictionary()); // The world's own metadata is in the file.
	CHECK(GaussianWorldFileInspectorPlugin::not_stored(world).is_empty());
	world->set_name("Harbour");
	world->set_meta("author", "me");
	const String lost = GaussianWorldFileInspectorPlugin::not_stored(world);
	CHECK_MESSAGE((lost.contains("name") && lost.contains("metadata") && !lost.contains("script")), lost);
}
#endif // TOOLS_ENABLED

} // namespace TestEmbeddedSplats
