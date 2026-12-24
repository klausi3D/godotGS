#pragma once

#ifdef TOOLS_ENABLED

#include "editor/inspector/editor_inspector.h"

// 'Bake Transform Into World...' in the inspector of a GaussianSplatWorld3D (deletion plan v2 step 2.4): writes the world
// with the node's transform applied to a new .gsplatworld file and puts that on the node, as one undoable action.
class GaussianWorldTransformInspectorPlugin : public EditorInspectorPlugin {
	GDCLASS(GaussianWorldTransformInspectorPlugin, EditorInspectorPlugin);

	void _on_pressed(ObjectID p_node_id);
	void _on_file_selected(const String &p_path, ObjectID p_node_id);

public:
	virtual bool can_handle(Object *p_object) override;
	virtual void parse_begin(Object *p_object) override;

	// The file name the dialog proposes: beside the source world, or in res:// for a world without a file.
	static String proposed_path(const String &p_world_path);
	// The action itself: bake, import the new file, put it on the node. False, with an error message, when the scene is left
	// unchanged.
	static bool bake(ObjectID p_node_id, const String &p_path);
};

#endif // TOOLS_ENABLED
