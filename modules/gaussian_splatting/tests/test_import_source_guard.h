#pragma once

#include "test_macros.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_import_source_guard.h"
#include "../io/gaussian_splat_world_io.h"

#include "core/config/project_settings.h"
#include "core/core_globals.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_format_binary.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/os/os.h"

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

struct SilencedErrors {
	SilencedErrors() { CoreGlobals::print_error_enabled = false; }
	~SilencedErrors() { CoreGlobals::print_error_enabled = true; }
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
	// The engine's saver is in the list again and does what it did before this module changed it: it empties the file.
	CHECK(ResourceSaver::save(file.world, file.path) == OK);
	CHECK_FALSE(file.unchanged());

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

} // namespace TestImportSourceGuard
