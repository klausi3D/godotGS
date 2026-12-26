#pragma once

#include "test_macros.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_import_source_guard.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../io/gaussian_splat_world_io.h"
#include "../nodes/gaussian_splat_world_3d.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/core_globals.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_format_binary.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/os/os.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "scene/resources/image_texture.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/shader.h"

// io/gaussian_import_source_guard.h without an editor. The editor half, with the bytes of every imported kind of source, is
// the runtime scenario "Imported Splat Sources Survive Scene Save".
namespace TestImportSourceGuard {

// A world file with an .import file beside it, and the world that was loaded from it.
struct ImportedWorld {
	String path;
	Ref<GaussianSplatWorld> world;
	Vector<uint8_t> bytes;

	static Ref<GaussianSplatWorld> build(float p_x) {
		LocalVector<Gaussian> splats;
		splats.resize(8);
		for (uint32_t i = 0; i < splats.size(); ++i) {
			splats[i].position = Vector3(p_x + 0.25f * float(i), 0.0f, -2.0f);
			splats[i].scale = Vector3(0.125f, 0.125f, 0.125f);
			splats[i].opacity = 0.5f;
		}
		Ref<GaussianData> data;
		data.instantiate();
		data->set_gaussian_payload(splats, LocalVector<Vector3>(), 0u, 0u, false, false);
		Ref<GaussianSplatWorld> built;
		built.instantiate();
		built->set_gaussian_data(data);
		return built;
	}
	void write_import(const String &p_importer) const {
		Ref<ConfigFile> config;
		config.instantiate();
		config->set_value("remap", "importer", p_importer);
		config->save(path + ".import");
	}
	explicit ImportedWorld(bool p_paged) {
		path = ProjectSettings::get_singleton()->localize_path(OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_source_guard_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec()))));
		const Ref<GaussianSplatWorld> source = build(0.0f);
		if (p_paged ? (source->bake_hlod() != OK || source->save_hlod_paged(path) != OK) : source->save_to_file(path) != OK) { return; }
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = ERR_BUG;
		world = loader.load(path, "", &error);
		if (world.is_valid()) { world->set_path_cache(path); }
		write_import("gaussian_splat_world");
		bytes = FileAccess::get_file_as_bytes(path);
	}
	~ImportedWorld() {
		world.unref();
		DirAccess::remove_absolute(path);
		DirAccess::remove_absolute(path + ".import");
	}
	bool ready(bool p_paged) const { return world.is_valid() && world->has_hlod_paged_source() == p_paged && !bytes.is_empty(); }
	bool unchanged() const { return FileAccess::get_file_as_bytes(path) == bytes; }
};

// What another plugin might register: a saver for everything it is asked about.
class ForeignSaver : public ResourceFormatSaver {
public:
	int saves = 0;
	virtual Error save(const Ref<Resource> &, const String &, uint32_t) override {
		++saves;
		return OK;
	}
	virtual bool recognize(const Ref<Resource> &) const override { return true; }
	virtual bool recognize_path(const Ref<Resource> &, const String &) const override { return true; }
};

// Keeps errors out of the log and collects their text.
struct SilencedErrors : public ErrorHandlerList {
	String text;
	static void capture(void *p_userdata, const char *, const char *, int, const char *p_error, const char *p_message, bool, ErrorHandlerType) {
		static_cast<SilencedErrors *>(p_userdata)->text += String::utf8(p_error ? p_error : "") + String::utf8(p_message ? p_message : "") + "\n";
	}
	String take() {
		const String out = text;
		text = String();
		return out;
	}
	SilencedErrors() {
		errfunc = capture;
		userdata = this;
		add_error_handler(this);
		CoreGlobals::print_error_enabled = false;
	}
	~SilencedErrors() {
		CoreGlobals::print_error_enabled = true;
		remove_error_handler(this);
	}
};

TEST_CASE("[GaussianSplatting][WorldIO] import source guard: an imported world is never saved over its source; a kept file and a new world are") {
	for (const bool paged : { false, true }) {
		ImportedWorld file(paged);
		if (!file.ready(paged)) {
			FAIL("fixture, paged ", paged);
			return;
		}
		const SilencedErrors silenced;
		CHECK(gs_import_source_guard::protects(file.world, file.path));
		CHECK(ResourceSaver::save(file.world, file.path) == ERR_FILE_NO_PERMISSION);
		CHECK_MESSAGE(file.unchanged(), "paged ", paged);
		// With the importer "keep" the file belongs to the resource. A paged world still has nothing to save.
		file.write_import("keep");
		CHECK_FALSE(gs_import_source_guard::protects(file.world, file.path));
		if (paged) {
			CHECK(ResourceSaver::save(file.world, file.path) != OK);
			CHECK_MESSAGE(file.unchanged(), "a failed save of a paged world wrote the file");
		}
		file.world.unref(); // It reads its splats from the file, and Windows does not replace an open one.
		const Ref<GaussianSplatWorld> in_memory = ImportedWorld::build(1.0f);
		in_memory->set_path_cache(file.path);
		CHECK(ResourceSaver::save(in_memory, file.path) == OK);
		CHECK_FALSE(file.unchanged());
		file.bytes = FileAccess::get_file_as_bytes(file.path);
		// A world that was built, not loaded, replaces the source on purpose (scripts/bake_gsplatworld.gd).
		file.write_import("gaussian_splat_world");
		CHECK(ResourceSaver::save(in_memory, file.path) == ERR_FILE_NO_PERMISSION);
		CHECK(file.unchanged());
		CHECK(ResourceSaver::save(ImportedWorld::build(3.0f), file.path) == OK);
		CHECK_FALSE(file.unchanged());
	}
}

TEST_CASE("[GaussianSplatting][WorldIO] import source guard: unregistering gives the engine its binary saver back, and registering again protects again") {
	ImportedWorld file(true);
	if (!file.ready(true)) {
		FAIL("fixture");
		return;
	}
	const String other = file.path + ".res";
	const auto binary_works = [&](const char *p_when) {
		Ref<Resource> resource;
		resource.instantiate();
		resource->set_name(p_when);
		CHECK_MESSAGE(ResourceSaver::save(resource, other) == OK, p_when);
		const Ref<Resource> loaded = ResourceLoader::load(other, "", ResourceFormatLoader::CACHE_MODE_IGNORE);
		CHECK_MESSAGE((loaded.is_valid() && loaded->get_name() == String(p_when)), p_when);
		DirAccess::remove_absolute(other);
	};
	const SilencedErrors silenced;
	ResourceFormatSaverBinary *const ours = ResourceFormatSaverBinary::singleton;
	binary_works("registered");
	gs_import_source_guard::install(); // A second call changes nothing.
	CHECK(ResourceFormatSaverBinary::singleton == ours);

	gs_import_source_guard::uninstall();
	gs_import_source_guard::uninstall();
	CHECK(ResourceFormatSaverBinary::singleton != nullptr);
	CHECK(ResourceFormatSaverBinary::singleton != ours);
	binary_works("unregistered");
	// The engine's saver is in the list again. It takes no world, because GaussianSplatWorld does not offer it its extension.
	CHECK(ResourceSaver::save(file.world, file.path) == ERR_FILE_UNRECOGNIZED);
	CHECK(file.unchanged());

	gs_import_source_guard::install();
	binary_works("registered again");
	Ref<FileAccess> writer = FileAccess::open(file.path, FileAccess::WRITE);
	if (writer.is_null()) {
		FAIL("the source could not be put back");
		return;
	}
	writer->store_buffer(file.bytes.ptr(), file.bytes.size());
	writer.unref();
	CHECK(ResourceSaver::save(file.world, file.path) == ERR_FILE_NO_PERMISSION);
	CHECK(file.unchanged());
}

TEST_CASE("[GaussianSplatting][WorldIO] import source guard: savers of other plugins keep working, before and after this module's") {
	ImportedWorld file(true);
	if (!file.ready(true)) {
		FAIL("fixture");
		return;
	}
	const SilencedErrors silenced;
	Ref<Resource> foreign_resource;
	foreign_resource.instantiate();
	for (const bool in_front : { true, false }) {
		Ref<ForeignSaver> foreign;
		foreign = Ref<ForeignSaver>(memnew(ForeignSaver));
		ResourceSaver::add_resource_format_saver(foreign, in_front);
		CHECK(ResourceSaver::save(foreign_resource, "user://nothing.foreign") == OK);
		CHECK(foreign->saves == 1);
		// ResourceSaver asks every saver until one succeeds, so a foreign one that claims .gsplatworld files gets the save this
		// module refuses. That cannot be prevented from here; this pins that it is the foreign saver, not the engine's.
		CHECK(ResourceSaver::save(file.world, file.path) == OK);
		CHECK(foreign->saves == 2);
		CHECK_MESSAGE(file.unchanged(), "in front ", in_front);
		// The module can leave and come back while it is there.
		gs_import_source_guard::uninstall();
		gs_import_source_guard::install();
		ResourceSaver::remove_resource_format_saver(foreign);
		CHECK(ResourceSaver::save(file.world, file.path) == ERR_FILE_NO_PERMISSION);
		CHECK_MESSAGE(file.unchanged(), "in front ", in_front);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO] import source guard: no world is saved without its splats, as .tres, .res or .gsplatworld, and what the message names works") {
	for (const bool paged : { false, true }) {
		ImportedWorld file(paged);
		if (!file.ready(paged)) {
			FAIL("fixture, paged ", paged);
			return;
		}
		SilencedErrors errors;
		const String base = file.path.get_basename() + "_copy";
		for (const char *extension : { "tres", "res", "gsplatworld" }) {
			const String copy = base + "." + extension;
			if (!paged && String(extension) == "gsplatworld") { continue; } // the world's own saver reads a streamed payload
			errors.take();
			CHECK_MESSAGE(ResourceSaver::save(file.world, copy) == ERR_UNAVAILABLE, extension, " paged ", paged);
			CHECK_FALSE_MESSAGE(FileAccess::exists(copy), extension, " paged ", paged);
			const String said = errors.take();
			CHECK_MESSAGE((said.contains(copy) && said.contains("save_to_file()") && said.contains("save_hlod_paged()")), said);
			DirAccess::remove_absolute(copy);
		}
		const String copy = base + ".gsplatworld";
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = OK;
		if (paged) { // "cannot write a paged world either; copy its .gsplatworld file"
			CHECK(file.world->save_to_file(copy) != OK);
			CHECK(file.world->save_hlod_paged(copy) != OK);
			CHECK_FALSE(FileAccess::exists(copy));
			CHECK(DirAccess::copy_absolute(file.path, copy) == OK);
		} else {
			CHECK(file.world->save_to_file(copy) == OK);
			const Ref<GaussianSplatWorld> plain = loader.load(copy, "", &error);
			CHECK((plain.is_valid() && plain->get_splat_count() == 8u));
			DirAccess::remove_absolute(copy);
			CHECK(file.world->materialize_resident_gaussian_data() == OK);
			CHECK(file.world->bake_hlod() == OK);
			CHECK(file.world->save_hlod_paged(copy) == OK);
		}
		const Ref<GaussianSplatWorld> package = loader.load(copy, "", &error);
		CHECK((package.is_valid() && package->has_hlod_paged_source() && package->get_splat_count() == 8u));
		DirAccess::remove_absolute(copy);
	}
	// A world in memory would lose its splats as well: neither format stores those of a GaussianData.
	const Ref<GaussianSplatWorld> in_memory = ImportedWorld::build(0.0f);
	Ref<GaussianSplatWorld> without_splats;
	without_splats.instantiate();
	for (const char *extension : { "tres", "res" }) {
		SilencedErrors errors;
		const String copy = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_in_memory_%d.%s", int64_t(OS::get_singleton()->get_ticks_usec()), extension));
		CHECK_MESSAGE(ResourceSaver::save(in_memory, copy) == ERR_UNAVAILABLE, extension);
		CHECK_FALSE_MESSAGE(FileAccess::exists(copy), extension);
		const String said = errors.take();
		CHECK_MESSAGE((said.contains("save_to_file()") && !said.contains("materialize_resident_gaussian_data()")), said);
		CHECK_MESSAGE(ResourceSaver::save(without_splats, copy) == OK, "a world without splats loses nothing");
		DirAccess::remove_absolute(copy);
	}
}

TEST_CASE("[GaussianSplatting][WorldIO] import source guard: scenes and resources that refer to a paged or streamed world are saved as before") {
	for (const bool paged : { false, true }) {
		ImportedWorld file(paged);
		if (!file.ready(paged)) {
			FAIL("fixture, paged ", paged);
			return;
		}
		GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
		node->set_world(file.world);
		Ref<PackedScene> scene;
		scene.instantiate();
		CHECK(scene->pack(node) == OK);
		memdelete(node);
		Ref<Resource> holder;
		holder.instantiate();
		holder->set_meta("world", file.world);
		const Ref<Resource> saved[] = { scene, scene, holder, holder };
		const char *extensions[] = { "tscn", "scn", "tres", "res" };
		for (int i = 0; i < 4; ++i) {
			const String path = file.path.get_basename() + "_refers." + extensions[i];
			CHECK_MESSAGE(ResourceSaver::save(saved[i], path) == OK, extensions[i], " paged ", paged);
			// By path and not by content: the reference names the world's file.
			List<String> dependencies;
			ResourceLoader::get_dependencies(path, &dependencies);
			bool named = false;
			for (const String &dependency : dependencies) { named = named || dependency.contains(file.path.get_file()); }
			CHECK_MESSAGE(named, extensions[i], " paged ", paged);
			DirAccess::remove_absolute(path);
		}
	}
}

TEST_CASE("[GaussianSplatting][WorldIO] import source guard: the replaced savers offer the engine's file extensions in the engine's order") {
	const auto first = [](const Ref<Resource> &p_resource) {
		List<String> extensions;
		ResourceSaver::get_recognized_extensions(p_resource, &extensions);
		return extensions.is_empty() ? String() : extensions.front()->get();
	};
	Ref<Resource> resource;
	resource.instantiate();
	Ref<Shader> shader;
	shader.instantiate();
	Ref<ImageTexture> texture;
	texture.instantiate();
	Ref<PackedScene> scene;
	scene.instantiate();
	CHECK(first(resource) == String("tres"));
	CHECK(first(shader) == String("gdshader"));
	CHECK(first(texture) == String("tres"));
	CHECK(first(scene) == String("tscn"));
	// Listing the shader's extension does not claim it: the shader saver still writes the code, not a text resource.
	shader->set_code("shader_type spatial;\n");
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_guard_%d.gdshader", int64_t(OS::get_singleton()->get_ticks_usec())));
	CHECK(ResourceSaver::save(shader, path) == OK);
	CHECK(FileAccess::get_file_as_string(path) == shader->get_code());
	DirAccess::remove_absolute(path);
}

#ifdef TOOLS_ENABLED
TEST_CASE("[GaussianSplatting][WorldIO] import source guard: folding an inspector section is not reported as a lost change") {
	ImportedWorld file(true);
	if (!file.ready(true)) {
		FAIL("fixture");
		return;
	}
	file.world->set_edited(false);
	file.world->editor_set_section_unfold("stats", true);
	CHECK(file.world->is_edited()); // which is why the next scene save saves it
	SilencedErrors errors;
	CHECK(ResourceSaver::save(file.world, file.path) == ERR_FILE_NO_PERMISSION);
	const String said = errors.take();
	CHECK_MESSAGE((said.contains(file.path) && said.contains("If you changed it, the change is lost")), said);
}

TEST_CASE("[GaussianSplatting][WorldIO] import source guard: a reimport takes the mark of the reload back, a failed one keeps the mark of the user") {
	ImportedWorld file(false);
	if (!file.ready(false)) {
		FAIL("fixture");
		return;
	}
	file.world->set_path_cache(String());
	file.world->set_path(file.path, true); // in the resource cache, as a loaded resource of the project is
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error error = ERR_BUG;
	const Ref<GaussianSplatWorld> imported_again = loader.load(file.path, "", &error);
	if (imported_again.is_null()) {
		FAIL("the file does not load again");
		return;
	}
	const PackedStringArray paths = { file.path, file.path }; // twice, as a reimport with dependencies can list it
	for (const bool changed_by_user : { false, true }) {
		for (const bool reloaded : { false, true }) {
			file.world->set_edited(changed_by_user);
			gs_import_source_guard::before_reload(paths);
			if (reloaded) { file.world->copy_from(imported_again); } // Resource::reload_from_file(), which takes res:// paths only
			CHECK_MESSAGE(file.world->is_edited() == reloaded, "the reload marks the resource; without one nothing does");
			gs_import_source_guard::after_reload(paths);
			CHECK_MESSAGE(file.world->is_edited() == (changed_by_user && !reloaded), "changed ", changed_by_user, ", reloaded ", reloaded);
		}
	}
	file.world->set_path(String());
}

// Stands in for EditorNode::_resources_changed(), which is connected before the editor plugin. A null `on_disk` is a file that
// does not load: Resource::reload_from_file() then returns without copying.
struct EditorReload {
	static inline Ref<GaussianSplatAsset> asset, on_disk;
	static inline int calls = 0;
	static void run(const PackedStringArray &) {
		++calls;
		if (on_disk.is_valid()) { asset->copy_from(on_disk); }
	}
};

TEST_CASE("[GaussianSplatting][WorldIO] import source guard: a changed file that does not load leaves the user's change marked for the next save, one that loads replaces it") {
	const auto metadata = [](const char *p_by) {
		Dictionary out;
		out["changed_by"] = p_by;
		return out;
	};
	const String path = "res://godotgs_not_imported.tres"; // only a name in the resource cache; no file is written
	Ref<GaussianSplatAsset> on_disk;
	on_disk.instantiate();
	on_disk->set_import_metadata(metadata("another tool"));
	EditorReload::asset.instantiate();
	EditorReload::asset->set_path(path, true);
	Ref<RefCounted> file_system;
	file_system.instantiate();
	file_system->add_user_signal(MethodInfo("resources_reload", PropertyInfo(Variant::PACKED_STRING_ARRAY, "resources")));
	file_system->connect("resources_reload", callable_mp_static(&EditorReload::run));
	gs_import_source_guard::connect_first(*file_system, "resources_reload", callable_mp_static(&gs_import_source_guard::before_reload));
	file_system->connect("resources_reload", callable_mp_static(&gs_import_source_guard::after_reload));
	for (const bool changed_by_user : { false, true }) {
		for (const bool loads : { false, true }) {
			EditorReload::asset->set_import_metadata(metadata("the user"));
			EditorReload::asset->set_edited(changed_by_user);
			EditorReload::on_disk = loads ? on_disk : Ref<GaussianSplatAsset>();
			EditorReload::calls = 0;
			file_system->emit_signal("resources_reload", PackedStringArray({ path }));
			CHECK_MESSAGE(EditorReload::calls == 1, "the editor's own handler still runs, once");
			CHECK_MESSAGE(EditorReload::asset->is_edited() == (changed_by_user && !loads), "changed ", changed_by_user, ", loads ", loads);
			CHECK_MESSAGE(String(EditorReload::asset->get_import_metadata()["changed_by"]) == String(loads ? "another tool" : "the user"), "changed ", changed_by_user, ", loads ", loads);
		}
	}
	EditorReload::asset->set_path(String());
	EditorReload::asset.unref();
	EditorReload::on_disk.unref();
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] import source guard: a node marks an imported world for a change, not for its own checks and loads") {
	SceneTree *tree = SceneTree::get_singleton();
	if (!tree || !tree->get_root()) {
		FAIL("SceneTree root required");
		return;
	}
	struct EditorHint {
		const bool before = Engine::get_singleton()->is_editor_hint();
		EditorHint() { Engine::get_singleton()->set_editor_hint(true); }
		~EditorHint() { Engine::get_singleton()->set_editor_hint(before); }
	} hint;
	GaussianSplatSceneDirector *owned = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	const auto add_node = [&](const Ref<GaussianSplatWorld> &p_world, const Vector3 &p_scale) {
		GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
		node->set_auto_apply_on_ready(false);
		node->set_world(p_world);
		node->set_scale(p_scale);
		tree->get_root()->add_child(node);
		return node;
	};
	const auto free_node = [&](GaussianSplatWorld3D *p_node) {
		tree->get_root()->remove_child(p_node);
		memdelete(p_node);
	};
	{ // The per-frame check of the automatic tree's source.
		ImportedWorld file(false);
		const Ref<GaussianSplatWorld> world = ImportedWorld::build(0.0f);
		world->set_path_cache(file.path);
		GaussianSplatWorld3D *node = add_node(world, Vector3(1, 1, 1));
		node->apply_world();
		CHECK(node->get_hlod_auto_tree_world_for_testing().is_valid());
		world->set_edited(false);
		world->set_metadata(Dictionary());
		CHECK_MESSAGE(world->is_edited(), "a call of a setter is a change");
		world->set_gaussian_data(ImportedWorld::build(2.0f)->get_gaussian_data()); // what a reimport does
		world->set_edited(false); // and the editor plugin after it
		node->check_hlod_auto_tree_source_for_testing();
		CHECK_FALSE_MESSAGE(world->is_edited(), "the node's own check marked the world");
		free_node(node);
		tree->process(0.0);
	}
	for (const bool edited_before : { false, true }) { // A paged world that one node loads into memory while another shows it.
		ImportedWorld file(true);
		if (!file.ready(true)) {
			FAIL("fixture");
			break;
		}
		GaussianSplatWorld3D *other = add_node(file.world, Vector3(1, 1, 1));
		GaussianSplatWorld3D *loading = add_node(file.world, Vector3(1, 1, 1));
		file.world->set_edited(edited_before);
		const SilencedErrors silenced;
		loading->apply_world();
		{ // The renderer moves this node off the HLOD route, so it loads the payload.
			GaussianSplatSceneDirector::WorldSubmission submission;
			if (!GaussianSplatSceneDirector::get_singleton()->get_world_submission(loading->get_instance_id(), &submission) ||
					!submission.hlod_demotion_callback.is_valid()) {
				FAIL("the paged world did not take the HLOD route");
			} else {
				submission.hlod_demotion_callback.call("unsupported_view_or_material");
			}
		}
		CHECK_MESSAGE(file.world->has_resident_gaussian_data(), "the node did not load the payload");
		CHECK_MESSAGE(file.world->is_edited() == edited_before, "edited before ", edited_before);
		free_node(loading);
		free_node(other);
		tree->process(0.0);
	}
	if (owned) { memdelete(owned); }
}
#endif // TOOLS_ENABLED

} // namespace TestImportSourceGuard
