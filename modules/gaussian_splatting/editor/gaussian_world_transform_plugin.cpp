#include "gaussian_world_transform_plugin.h"

#ifdef TOOLS_ENABLED

#include "../nodes/gaussian_splat_world_3d.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/object/object.h"
#include "editor/editor_interface.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/file_system/editor_file_system.h"
#include "editor/gui/editor_file_dialog.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"

static GaussianSplatWorld3D *_get_world_node(ObjectID p_node_id) {
	return Object::cast_to<GaussianSplatWorld3D>(ObjectDB::get_instance(p_node_id));
}

bool GaussianWorldTransformInspectorPlugin::can_handle(Object *p_object) {
	return Object::cast_to<GaussianSplatWorld3D>(p_object) != nullptr;
}

void GaussianWorldTransformInspectorPlugin::parse_begin(Object *p_object) {
	const GaussianSplatWorld3D *node = Object::cast_to<GaussianSplatWorld3D>(p_object);
	if (!node) {
		return;
	}
	VBoxContainer *root = memnew(VBoxContainer);
	Button *button = memnew(Button);
	button->set_text(TTR("Bake Transform Into World..."));
	button->set_tooltip_text(TTR("Applies this node's transform to every splat, saves the result as a new world file and resets the node's "
								 "transform. Needed for a non-uniform scale, a shear or a reflection; the original world file is kept. A large world "
								 "takes minutes and needs disk space for a second copy; the editor does not respond meanwhile."));
	button->connect("pressed", callable_mp(this, &GaussianWorldTransformInspectorPlugin::_on_pressed).bind(node->get_instance_id()));
	root->add_child(button);
	add_custom_control(root);
}

String GaussianWorldTransformInspectorPlugin::proposed_path(const String &p_world_path) {
	const bool in_project = p_world_path.begins_with("res://") && !p_world_path.contains("::");
	const String base = in_project ? p_world_path.get_basename() + "_baked" : String("res://world_baked");
	String path = base + ".gsplatworld";
	for (int i = 2; FileAccess::exists(path); ++i) {
		path = vformat("%s_%d.gsplatworld", base, i);
	}
	return path;
}

void GaussianWorldTransformInspectorPlugin::_on_pressed(ObjectID p_node_id) {
	const GaussianSplatWorld3D *node = _get_world_node(p_node_id);
	EditorInterface *editor = EditorInterface::get_singleton();
	if (!node || !editor || !editor->get_base_control()) {
		return;
	}
	const Ref<GaussianSplatWorld> world = node->get_world();
	EditorFileDialog *dialog = memnew(EditorFileDialog);
	dialog->set_file_mode(EditorFileDialog::FILE_MODE_SAVE_FILE);
	dialog->set_access(EditorFileDialog::ACCESS_RESOURCES);
	dialog->set_title(TTR("Save World With Baked Transform"));
	dialog->add_filter("*.gsplatworld", TTR("Gaussian Splat World"));
	dialog->set_current_path(proposed_path(world.is_valid() ? world->get_path() : String()));
	dialog->connect("file_selected", callable_mp(this, &GaussianWorldTransformInspectorPlugin::_on_file_selected).bind(p_node_id), Object::CONNECT_DEFERRED);
	dialog->connect("file_selected", callable_mp(static_cast<Node *>(dialog), &Node::queue_free).unbind(1), Object::CONNECT_DEFERRED);
	dialog->connect("canceled", callable_mp(static_cast<Node *>(dialog), &Node::queue_free), Object::CONNECT_DEFERRED);
	editor->get_base_control()->add_child(dialog);
	dialog->popup_file_dialog();
}

void GaussianWorldTransformInspectorPlugin::_on_file_selected(const String &p_path, ObjectID p_node_id) {
	bake(p_node_id, p_path);
}

bool GaussianWorldTransformInspectorPlugin::bake(ObjectID p_node_id, const String &p_path) {
	EditorFileSystem *file_system = EditorFileSystem::get_singleton();
	Ref<GaussianSplatWorld> before;
	Transform3D transform;
	{
		const GaussianSplatWorld3D *node = _get_world_node(p_node_id);
		if (!node || !file_system) {
			return false;
		}
		before = node->get_world();
		transform = node->is_inside_tree() ? node->get_global_transform() : node->get_transform();
	}
	if (GaussianSplatWorld3D::create_transformed_world(before, transform, p_path, false).is_null()) {
		return false;
	}
	// Import the file before anything loads it. The editor reloads a loaded resource when its import arrives, that marks the
	// resource as edited (Resource::copy_from() through Object::set()), and saving the scene then saves the world over its
	// source file: a paged world has no payload to save, so an empty resource would replace it.
	file_system->update_file(p_path);
	Vector<String> files;
	files.push_back(p_path);
	file_system->reimport_files(files);
	const Ref<GaussianSplatWorld> after = ResourceLoader::load(p_path, "GaussianSplatWorld");
	GaussianSplatWorld3D *node = _get_world_node(p_node_id); // Resolved again: the import can close the scene.
	if (after.is_null() || !node) {
		ERR_PRINT(vformat("The baked world '%s' was written, but %s.", p_path, node ? "it could not be imported" : "its node is gone"));
		return false;
	}
	const StringName property = node->is_inside_tree() ? SNAME("global_transform") : SNAME("transform");
	EditorUndoRedoManager *undo_redo = EditorUndoRedoManager::get_singleton();
	if (!undo_redo) {
		return false;
	}
	undo_redo->create_action(TTR("Bake Transform Into World"), UndoRedo::MERGE_DISABLE, node);
	undo_redo->add_do_property(node, property, Transform3D());
	undo_redo->add_undo_property(node, SNAME("transform"), node->get_transform());
	for (int i = 0; i < node->get_child_count(); ++i) { // The children stay where they are.
		Node3D *child = Object::cast_to<Node3D>(node->get_child(i));
		if (child && !child->is_set_as_top_level()) {
			undo_redo->add_do_property(child, SNAME("transform"), transform * child->get_transform());
			undo_redo->add_undo_property(child, SNAME("transform"), child->get_transform());
		}
	}
	// After the transforms, so each world is submitted once and in its place.
	undo_redo->add_do_property(node, SNAME("world"), after);
	undo_redo->add_undo_property(node, SNAME("world"), before);
	undo_redo->commit_action();
	return true;
}

#endif // TOOLS_ENABLED
