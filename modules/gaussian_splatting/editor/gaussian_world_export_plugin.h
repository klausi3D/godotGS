#pragma once

#ifdef TOOLS_ENABLED

#include "editor/export/editor_export_plugin.h"

// Export preflight (plan 2.3): reports every GaussianSplatWorld file of an export that the HLOD route cannot draw in the
// exported game, with what to do about it. An export plugin cannot stop an export, so each finding is an error message of
// the export: the dialog then says "Failed", and a command line export prints it.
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
};

#endif // TOOLS_ENABLED
