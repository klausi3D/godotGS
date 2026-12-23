#pragma once

#ifdef TOOLS_ENABLED

#include "editor/inspector/editor_inspector.h"

class GaussianSplatWorld;
class GaussianSplatWorld3D;

// 'Save World as File' in the inspector of a GaussianSplatWorld3D whose world has splats but no file (#1795): writes it to
// <scene>_<node>.gsplatworld next to the scene, imports that and puts it on the node, as one undoable action. The scene cannot
// store the splats itself.
class GaussianWorldFileInspectorPlugin : public EditorInspectorPlugin {
	GDCLASS(GaussianWorldFileInspectorPlugin, EditorInspectorPlugin);

	void _on_pressed(ObjectID p_node_id);

public:
	virtual bool can_handle(Object *p_object) override;
	virtual void parse_begin(Object *p_object) override;

	// A name that no file has yet; in res:// for a scene without a file.
	static String proposed_path(const String &p_scene_path, const String &p_node_name);
	// What p_world has and a .gsplatworld file does not store, for the message; empty if nothing is lost.
	static String not_stored(const Ref<GaussianSplatWorld> &p_world);
	// The nodes that p_root's scene stores with p_world: its own, and those inside an instance with "Editable Children".
	static Vector<GaussianSplatWorld3D *> nodes_with_world(Node *p_root, const Ref<GaussianSplatWorld> &p_world);
	// The action itself. False, with an error message, when the scene is left unchanged.
	static bool save_as_file(ObjectID p_node_id);
};

#endif // TOOLS_ENABLED
