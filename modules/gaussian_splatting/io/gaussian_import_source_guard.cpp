#include "gaussian_import_source_guard.h"

#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_world.h"
#include "../lod/hlod_world_route_check.h"
#include "gaussian_splat_world_io.h"
#include "gs_embedded_splats.h"

#include "core/config/project_settings.h"
#include "core/io/config_file.h"
#include "core/io/file_access.h"
#include "core/io/resource_format_binary.h"
#include "core/io/resource_saver.h"
#include "core/templates/hash_set.h"
#include "scene/resources/resource_format_text.h"

namespace gs_import_source_guard {

namespace {

bool is_world(const Ref<Resource> &p_resource) {
	return Object::cast_to<GaussianSplatWorld>(*p_resource) != nullptr;
}

bool is_splat_resource(const Ref<Resource> &p_resource) {
	return is_world(p_resource) || Object::cast_to<GaussianSplatAsset>(*p_resource) != nullptr;
}

String refusal(const Ref<Resource> &p_resource, const String &p_path) {
	const GaussianSplatWorld *world = Object::cast_to<GaussianSplatWorld>(*p_resource);
	if (world && gs_hlod_world_route_check::import_failure(*world).failed) {
		return vformat("'%s' was not saved: this world is empty, because its import failed. Repair the source and import it again.", p_path);
	}
	if (protects(p_resource, p_path)) {
		const char *keep = !world ? "To keep it, save the asset as a new .res file; or change the source"
				: world->has_hlod_paged_source() ? "To keep it, change the source"
												 : "To keep it, write the world to a new file with save_to_file(); or change the source";
		// Conditional: the editor also marks a resource as edited when a section of the inspector is folded.
		return vformat("'%s' was not saved: the resource is imported from this file, and saving it would replace the source. If you changed "
					   "it, the change is lost when it is loaded again. %s and import it again.",
				p_path, keep);
	}
	if (world->has_hlod_paged_source()) {
		return vformat("'%s' was not saved: this world is paged, so its splats are only in its .gsplatworld file, and the saved world would be "
					   "empty. save_to_file() and save_hlod_paged() cannot write a paged world either; copy its .gsplatworld file.",
				p_path);
	}
	return vformat("'%s' was not saved: this format cannot hold splats, and the saved world would be empty. Use save_to_file() with a "
				   ".gsplatworld path, or bake_hlod() and save_hlod_paged() for a paged package%s.",
			p_path, world->has_resident_gaussian_data() ? "" : ", after materialize_resident_gaussian_data()");
}

// First in the list, so its message comes before any other saver is asked. The savers below decline the same saves, because
// ResourceSaver goes on to the next one after an error.
class RefusingSaver : public ResourceFormatSaver {
public:
	virtual Error save(const Ref<Resource> &p_resource, const String &p_path, uint32_t p_flags = 0) override {
		ERR_PRINT_ED(refusal(p_resource, p_path));
		return protects(p_resource, p_path) ? ERR_FILE_NO_PERMISSION : ERR_UNAVAILABLE;
	}
	virtual bool recognize(const Ref<Resource> &p_resource) const override { return is_splat_resource(p_resource); }
	virtual bool recognize_path(const Ref<Resource> &p_resource, const String &p_path) const override {
		return protects(p_resource, p_path) || loses_splats(p_resource, p_path);
	}
};

class WorldSaver : public ResourceFormatSaverGaussianSplatWorld {
public:
	virtual bool recognize_path(const Ref<Resource> &p_resource, const String &p_path) const override {
		return ResourceFormatSaverGaussianSplatWorld::recognize_path(p_resource, p_path) && !protects(p_resource, p_path) && !loses_splats(p_resource, p_path);
	}
};

// A scene or resource that holds splats without a file is saved all the same, or its other changes would be lost.
template <typename EngineSaver>
Error save_and_report(EngineSaver *p_saver, const Ref<Resource> &p_resource, const String &p_path, uint32_t p_flags) {
	const gs_embedded_splats::Search lost = gs_embedded_splats::find(p_resource, p_flags);
	const Error error = p_saver->EngineSaver::save(p_resource, p_path, p_flags);
	if (error == OK) { gs_embedded_splats::report(lost, p_path); }
	return error;
}

class TextSaver : public ResourceFormatSaverText {
public:
	virtual Error save(const Ref<Resource> &p_resource, const String &p_path, uint32_t p_flags = 0) override {
		return save_and_report<ResourceFormatSaverText>(this, p_resource, p_path, p_flags);
	}
	virtual void get_recognized_extensions(const Ref<Resource> &p_resource, List<String> *p_extensions) const override {
		// The engine's text saver is registered before its shader savers, so theirs come first in this list, and the editor
		// proposes the first one when a resource is saved under a new name. This one stands in front of them.
		if (p_resource->get_class_name() == SNAME("Shader")) { p_extensions->push_back("gdshader"); }
		if (p_resource->get_class_name() == SNAME("ShaderInclude")) { p_extensions->push_back("gdshaderinc"); }
		ResourceFormatSaverText::get_recognized_extensions(p_resource, p_extensions);
	}
	virtual bool recognize_path(const Ref<Resource> &p_resource, const String &p_path) const override {
		List<String> extensions;
		ResourceFormatSaverText::get_recognized_extensions(p_resource, &extensions);
		return extensions.find(p_path.get_extension().to_lower()) != nullptr && !loses_splats(p_resource, p_path);
	}
};

class BinarySaver : public ResourceFormatSaverBinary {
public:
	virtual Error save(const Ref<Resource> &p_resource, const String &p_path, uint32_t p_flags = 0) override {
		return save_and_report<ResourceFormatSaverBinary>(this, p_resource, p_path, p_flags);
	}
	virtual bool recognize_path(const Ref<Resource> &p_resource, const String &p_path) const override {
		return !(is_world(p_resource) && p_path.get_extension().to_lower() == "gsplatworld") && !loses_splats(p_resource, p_path) &&
				ResourceFormatSaverBinary::recognize_path(p_resource, p_path);
	}
};

Ref<ResourceFormatSaver> refusing_saver, world_saver, text_saver, engine_text_saver, binary_saver, engine_binary_saver;

// The resources that were marked as edited when their reload began. Main thread.
HashSet<String> &edited_before_reload() {
	static HashSet<String> paths;
	return paths;
}

Ref<Resource> cached_splat_resource(const String &p_path) {
	const Ref<Resource> resource = ResourceCache::get_ref(p_path);
	return resource.is_valid() && is_splat_resource(resource) ? resource : Ref<Resource>();
}

} // namespace

void install() {
	if (world_saver.is_valid()) {
		return;
	}
	engine_binary_saver = Ref<ResourceFormatSaver>(ResourceFormatSaverBinary::singleton);
	if (engine_binary_saver.is_valid()) {
		ResourceSaver::remove_resource_format_saver(engine_binary_saver);
		binary_saver = Ref<ResourceFormatSaver>(memnew(BinarySaver)); // Its constructor makes it the binary singleton.
		ResourceSaver::add_resource_format_saver(binary_saver);
	}
	engine_text_saver = Ref<ResourceFormatSaver>(ResourceFormatSaverText::singleton);
	if (engine_text_saver.is_valid()) {
		ResourceSaver::remove_resource_format_saver(engine_text_saver);
		text_saver = Ref<ResourceFormatSaver>(memnew(TextSaver));
		ResourceSaver::add_resource_format_saver(text_saver, true); // Where the engine has it: before the binary saver.
	}
	world_saver = Ref<ResourceFormatSaver>(memnew(WorldSaver));
	ResourceSaver::add_resource_format_saver(world_saver, true);
	refusing_saver = Ref<ResourceFormatSaver>(memnew(RefusingSaver));
	ResourceSaver::add_resource_format_saver(refusing_saver, true);
}

void uninstall() {
	if (world_saver.is_null()) {
		return;
	}
	ResourceSaver::remove_resource_format_saver(refusing_saver);
	ResourceSaver::remove_resource_format_saver(world_saver);
	refusing_saver.unref();
	world_saver.unref();
	if (binary_saver.is_valid()) {
		ResourceSaver::remove_resource_format_saver(binary_saver);
		ResourceSaver::add_resource_format_saver(engine_binary_saver); // The engine removes and frees its own saver.
		ResourceFormatSaverBinary::singleton = static_cast<ResourceFormatSaverBinary *>(engine_binary_saver.ptr());
		binary_saver.unref();
	}
	engine_binary_saver.unref();
	if (text_saver.is_valid()) {
		ResourceSaver::remove_resource_format_saver(text_saver);
		ResourceSaver::add_resource_format_saver(engine_text_saver, true);
		ResourceFormatSaverText::singleton = static_cast<ResourceFormatSaverText *>(engine_text_saver.ptr());
		text_saver.unref();
	}
	engine_text_saver.unref();
}

bool is_import_source(const String &p_path) {
	const String import_file = p_path + ".import";
	if (p_path.is_empty() || !FileAccess::exists(import_file)) {
		return false;
	}
	Ref<ConfigFile> config;
	config.instantiate();
	if (config->load(import_file) != OK) {
		return true; // Unreadable: rather refuse a save than lose a source.
	}
	const String importer = config->get_value("remap", "importer", "");
	return importer != "keep" && importer != "skip";
}

bool protects(const Ref<Resource> &p_resource, const String &p_path) {
	if (p_resource.is_null() || !is_splat_resource(p_resource)) {
		return false;
	}
	const String path = ProjectSettings::get_singleton()->localize_path(p_path);
	return p_resource->get_path() == path && is_import_source(path);
}

bool loses_splats(const Ref<Resource> &p_resource, const String &p_path) {
	const GaussianSplatWorld *world = Object::cast_to<GaussianSplatWorld>(*p_resource);
	if (world && gs_hlod_world_route_check::import_failure(*world).failed) {
		return true; // It has none itself, but the file it would replace may.
	}
	if (!world || world->get_splat_count() == 0u) {
		return false;
	}
	const String extension = p_path.get_extension().to_lower();
	return extension == "tres" || extension == "res" || (extension == "gsplatworld" && world->has_hlod_paged_source());
}

#ifdef TOOLS_ENABLED
void before_reload(const PackedStringArray &p_paths) {
	for (const String &path : p_paths) {
		const Ref<Resource> resource = cached_splat_resource(path);
		if (resource.is_valid() && resource->is_edited()) {
			edited_before_reload().insert(path);
			resource->set_edited(false); // So that a mark afterwards says that the reload took place.
		}
	}
}

void after_reload(const PackedStringArray &p_paths) {
	HashSet<String> done; // A path can be listed twice: a reimport adds the dependencies of a file.
	for (const String &path : p_paths) {
		if (done.has(path)) { continue; }
		done.insert(path);
		const bool edited_before = edited_before_reload().erase(path);
		const Ref<Resource> resource = cached_splat_resource(path);
		if (resource.is_valid()) {
			resource->set_edited(edited_before && !resource->is_edited());
		}
	}
}

void connect_first(Object *p_object, const StringName &p_signal, const Callable &p_callable) {
	// Signals call their connections in the order they were made. The others keep their order among themselves.
	List<Object::Connection> others;
	p_object->get_signal_connection_list(p_signal, &others);
	for (List<Object::Connection>::Element *E = others.front(); E;) {
		List<Object::Connection>::Element *next = E->next();
		if (E->get().callable.is_valid()) {
			p_object->disconnect(p_signal, E->get().callable);
		} else {
			others.erase(E); // Its object is gone: it is never called, and it could not be connected again.
		}
		E = next;
	}
	p_object->connect(p_signal, p_callable);
	for (const Object::Connection &other : others) {
		p_object->connect(p_signal, other.callable, other.flags);
	}
}
#endif

} // namespace gs_import_source_guard
