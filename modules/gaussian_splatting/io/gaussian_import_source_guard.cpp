#include "gaussian_import_source_guard.h"

#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_world.h"
#include "gaussian_splat_world_io.h"

#include "core/config/project_settings.h"
#include "core/io/config_file.h"
#include "core/io/file_access.h"
#include "core/io/resource_format_binary.h"
#include "core/io/resource_saver.h"

namespace gs_import_source_guard {

namespace {

bool is_world(const Ref<Resource> &p_resource) {
	return Object::cast_to<GaussianSplatWorld>(*p_resource) != nullptr;
}

bool is_splat_resource(const Ref<Resource> &p_resource) {
	return is_world(p_resource) || Object::cast_to<GaussianSplatAsset>(*p_resource) != nullptr;
}

// First in the list, so its message comes before any other saver is asked. The savers below decline the same paths, because
// ResourceSaver goes on to the next one after an error.
class RefusingSaver : public ResourceFormatSaver {
public:
	virtual Error save(const Ref<Resource> &p_resource, const String &p_path, uint32_t p_flags = 0) override {
		ERR_PRINT_ED(vformat("The change to '%s' was not saved: the resource is imported from this file, and saving it would replace the source. "
							 "The change is lost when the resource is loaded again. Save it as a new file, or change the source and import it again.",
				p_path));
		return ERR_FILE_NO_PERMISSION;
	}
	virtual bool recognize(const Ref<Resource> &p_resource) const override { return is_splat_resource(p_resource); }
	virtual bool recognize_path(const Ref<Resource> &p_resource, const String &p_path) const override { return protects(p_resource, p_path); }
};

class WorldSaver : public ResourceFormatSaverGaussianSplatWorld {
public:
	virtual bool recognize_path(const Ref<Resource> &p_resource, const String &p_path) const override {
		return ResourceFormatSaverGaussianSplatWorld::recognize_path(p_resource, p_path) && !protects(p_resource, p_path);
	}
};

class BinarySaver : public ResourceFormatSaverBinary {
public:
	virtual bool recognize_path(const Ref<Resource> &p_resource, const String &p_path) const override {
		return !(is_world(p_resource) && p_path.get_extension().to_lower() == "gsplatworld") && ResourceFormatSaverBinary::recognize_path(p_resource, p_path);
	}
};

Ref<ResourceFormatSaver> refusing_saver, world_saver, binary_saver, engine_binary_saver;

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

void clear_reload_mark(const String &p_path) {
#ifdef TOOLS_ENABLED
	const Ref<Resource> resource = ResourceCache::get_ref(p_path);
	if (resource.is_valid() && is_splat_resource(resource)) {
		resource->set_edited(false);
	}
#endif
}

} // namespace gs_import_source_guard
