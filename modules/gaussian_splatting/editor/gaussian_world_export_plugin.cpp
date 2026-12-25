#include "gaussian_world_export_plugin.h"

#ifdef TOOLS_ENABLED

#include "../core/gaussian_splat_world.h"
#include "../core/gs_project_settings.h"
#include "../io/gaussian_splat_world_io.h"
#include "../lod/hlod_world_route_check.h"
#include "core/config/project_settings.h"
#include "core/io/config_file.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/os/os.h"

bool GaussianWorldExportPlugin::is_encrypted(const String &p_path, bool p_encrypt_pck, const String &p_include, const String &p_exclude) {
	if (!p_encrypt_pck) {
		return false;
	}
	const auto matches = [&](const String &p_filters) {
		for (const String &part : p_filters.split(",")) {
			const String filter = part.strip_edges();
			if (!filter.is_empty() && (p_path.matchn(filter) || p_path.trim_prefix("res://").matchn(filter))) {
				return true;
			}
		}
		return false;
	};
	return matches(p_include) && !matches(p_exclude);
}

String GaussianWorldExportPlugin::check_world(const String &p_path, bool p_encrypt_pck, const String &p_include, const String &p_exclude) {
	// The file the game reads: the imported one, or the source itself when it is not imported (importer "keep", or no .import).
	String stored = p_path;
	String refusal; // why an automatic import kept the old format
	if (FileAccess::exists(p_path + ".import")) {
		Ref<ConfigFile> config;
		config.instantiate();
		if (config->load(p_path + ".import") == OK && String(config->get_value("remap", "importer", "")) != "keep") {
			stored = config->get_value("remap", "path", "");
			const Variant metadata = config->get_value("remap", "metadata", Dictionary());
			if (metadata.get_type() == Variant::DICTIONARY) {
				refusal = Dictionary(metadata).get("paged_v4_refusal", "");
			}
			if (stored.is_empty()) {
				return vformat("%s has no valid import, so the exported game has no such world. Reimport it, fix what the import reports, and export again.", p_path);
			}
		}
	}
	Error err = OK;
	Ref<GaussianSplatWorld> world;
	if (stored.get_extension().to_lower() == "gsplatworld") {
		ResourceFormatLoaderGaussianSplatWorld loader;
		world = loader.load(stored, "", &err);
	} else {
		world = ResourceLoader::load(stored, "GaussianSplatWorld", ResourceFormatLoader::CACHE_MODE_IGNORE, &err);
	}
	if (world.is_null()) {
		return vformat("%s does not load (error %d), so the exported game has no such world. Reimport it, fix what the import reports, and export again.",
				p_path, int(err));
	}
	if (world->has_hlod_paged_source()) {
		if (is_encrypted(stored, p_encrypt_pck, p_include, p_exclude)) {
			return vformat("%s would be stored encrypted in the PCK, and the exported game refuses an encrypted paged world (v4_encrypted_pack_unsupported). "
						   "Add *.gsplatworld to the preset's encryption exclude filters and export again.",
					p_path);
		}
		return String();
	}
	const gs_hlod_world_route_check::Problem problem = gs_hlod_world_route_check::find(**world);
	if (problem == gs_hlod_world_route_check::Problem::NONE || !gs::settings::get_hlod_runtime_cut_enabled(ProjectSettings::get_singleton())) {
		return String();
	}
	if (!refusal.is_empty()) {
		// The usual advice, to import with Automatic, is what led here.
		return vformat("%s was imported in the old format, because a paged package was not possible or would have been worse (%s). The HLOD "
					   "route cannot draw it: the world disappears as soon as a splat object is visible in the same scene. Reimport it to "
					   "read what to do about the reason, and export again.",
				p_path, refusal);
	}
	gs_hlod_world_route_check::ImportNote note;
	note.imported = stored != p_path;
	return vformat("%s: %s Then export again.", p_path, gs_hlod_world_route_check::describe(problem, note));
}

// World files that a command line export of this process reported. The editor exports on the main thread.
static int refused_worlds = 0;

static bool is_command_line_export() {
	for (const String &argument : OS::get_singleton()->get_cmdline_args()) {
		if (argument == "--export-release" || argument == "--export-debug" || argument == "--export-pack" || argument == "--export-patch") {
			return true;
		}
	}
	return false;
}

void GaussianWorldExportPlugin::fail_command_line_export() {
	if (refused_worlds == 0 || OS::get_singleton()->get_exit_code() != EXIT_SUCCESS) {
		return;
	}
	ERR_PRINT(vformat("Gaussian Splat World: the export ends with exit code 1, because %d world file(s) cannot be drawn in the exported game. "
					  "The messages above name them. The export's files were written all the same.",
			refused_worlds));
	OS::get_singleton()->set_exit_code(EXIT_FAILURE);
}

void GaussianWorldExportPlugin::_export_file(const String &p_path, const String &p_type, const HashSet<String> &p_features) {
	(void)p_features;
	if (p_type != "GaussianSplatWorld" && p_path.get_extension().to_lower() != "gsplatworld") {
		return;
	}
	const Ref<EditorExportPreset> preset = get_export_preset();
	const String finding = preset.is_valid()
			? check_world(p_path, preset->get_enc_pck(), preset->get_enc_in_filter(), preset->get_enc_ex_filter())
			: check_world(p_path, false, String(), String());
	const Ref<EditorExportPlatform> platform = get_export_platform();
	if (finding.is_empty()) {
		return;
	}
	if (is_command_line_export()) { // Asked here, because Main::cleanup() clears the command line before the modules shut down.
		++refused_worlds;
	}
	if (platform.is_valid()) {
		platform->add_message(EditorExportPlatform::EXPORT_MESSAGE_ERROR, "Gaussian Splat World", finding);
	} else {
		ERR_PRINT("Gaussian Splat World: " + finding);
	}
}

#endif // TOOLS_ENABLED
