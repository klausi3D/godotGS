#pragma once

#ifdef TOOLS_ENABLED

#include "editor/export/editor_export_plugin.h"

// Export preflight (plan 2.3): reports every GaussianSplatWorld file of an export that the HLOD route cannot draw in the
// exported game, with what to do about it. An export plugin cannot stop an export, so each finding is an error message of
// the export: the dialog then says "Failed", and a command line export prints it and ends with exit code 1.
class GaussianWorldExportPlugin : public EditorExportPlugin {
	GDCLASS(GaussianWorldExportPlugin, EditorExportPlugin);

protected:
	virtual void _export_file(const String &p_path, const String &p_type, const HashSet<String> &p_features) override;

public:
	virtual String get_name() const override { return "GaussianSplatWorldPreflight"; }

	// Whether the export stores p_path encrypted: EditorExportPlatform::_encrypt_and_store_data()'s filter rule.
	static bool is_encrypted(const String &p_path, bool p_encrypt_pck, const String &p_include, const String &p_exclude);
	// The finding for one world file of the project, empty when the route draws it.
	static String check_world(const String &p_path, bool p_encrypt_pck, const String &p_include, const String &p_exclude);
	// For the module's shutdown. EditorNode ends a command line export with 0 unless the platform itself failed, whatever
	// error messages there are, and sets that code when it quits. The process returns it only after the modules are down, so
	// this is the one place where a build script can still be told. Leaves a code other than 0 alone.
	static void fail_command_line_export();
};

#endif // TOOLS_ENABLED
