#include "gaussian_world_file_plugin.h"

#ifdef TOOLS_ENABLED

#include "../nodes/gaussian_splat_world_3d.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "editor/editor_interface.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/file_system/editor_file_system.h"
#include "scene/gui/button.h"

static GaussianSplatWorld3D *_get_world_node(ObjectID p_node_id) {
	return Object::cast_to<GaussianSplatWorld3D>(ObjectDB::get_instance(p_node_id));
}

static void _collect_nodes_with_world(Node *p_node, const Node *p_root, const Ref<GaussianSplatWorld> &p_world, Vector<GaussianSplatWorld3D *> &r_nodes) {
	const Node *owner = p_node->get_owner();
	if (p_node != p_root && owner != p_root && !(owner && p_root->is_editable_instance(owner))) {
		return; // As SceneState::pack(): not in this scene, and neither is what is below it.
	}
	GaussianSplatWorld3D *node = Object::cast_to<GaussianSplatWorld3D>(p_node);
	if (node && node->get_world() == p_world) { r_nodes.push_back(node); }
	for (int i = 0; i < p_node->get_child_count(); ++i) {
		_collect_nodes_with_world(p_node->get_child(i), p_root, p_world, r_nodes);
	}
}

Vector<GaussianSplatWorld3D *> GaussianWorldFileInspectorPlugin::nodes_with_world(Node *p_root, const Ref<GaussianSplatWorld> &p_world) {
	Vector<GaussianSplatWorld3D *> nodes;
	_collect_nodes_with_world(p_root, p_root, p_world, nodes);
	return nodes;
}

bool GaussianWorldFileInspectorPlugin::can_handle(Object *p_object) {
	return Object::cast_to<GaussianSplatWorld3D>(p_object) != nullptr;
}

void GaussianWorldFileInspectorPlugin::parse_begin(Object *p_object) {
	const GaussianSplatWorld3D *node = Object::cast_to<GaussianSplatWorld3D>(p_object);
	if (!node || !node->has_world_without_file()) {
		return;
	}
	Button *button = memnew(Button);
	button->set_text(TTR("Save World as File"));
	button->set_tooltip_text(TTR("The world of this node has no file, and a scene cannot store its splats. Writes it to a new .gsplatworld file next to "
								 "the scene and uses that."));
	button->connect("pressed", callable_mp(this, &GaussianWorldFileInspectorPlugin::_on_pressed).bind(node->get_instance_id()));
	add_custom_control(button);
}

void GaussianWorldFileInspectorPlugin::_on_pressed(ObjectID p_node_id) {
	save_as_file(p_node_id);
}

String GaussianWorldFileInspectorPlugin::proposed_path(const String &p_scene_path, const String &p_node_name) {
	const String node = p_node_name.validate_filename();
	const String base = p_scene_path.is_empty() ? "res://" + node : p_scene_path.get_basename() + "_" + node;
	String path = base + ".gsplatworld";
	for (int i = 2; FileAccess::exists(path) || FileAccess::exists(path + ".import") || DirAccess::exists(path); ++i) {
		path = vformat("%s_%d.gsplatworld", base, i);
	}
	return path;
}

String GaussianWorldFileInspectorPlugin::not_stored(const Ref<GaussianSplatWorld> &p_world) {
	PackedStringArray lost;
	if (!p_world->get_name().is_empty()) { lost.push_back(TTR("its resource name")); }
	if (!Ref<Script>(p_world->get_script()).is_null()) { lost.push_back(TTR("its script and exported values")); }
	List<StringName> metadata;
	p_world->get_meta_list(&metadata);
	if (!metadata.is_empty()) { lost.push_back(TTR("the metadata of the resource object")); }
	return String(", ").join(lost);
}

bool GaussianWorldFileInspectorPlugin::save_as_file(ObjectID p_node_id) {
	EditorFileSystem *file_system = EditorFileSystem::get_singleton();
	EditorUndoRedoManager *undo_redo = EditorUndoRedoManager::get_singleton();
	EditorInterface *editor = EditorInterface::get_singleton();
	Ref<GaussianSplatWorld> before;
	String path;
	{
		GaussianSplatWorld3D *node = _get_world_node(p_node_id);
		if (!node || !editor || !editor->get_edited_scene_root() || !file_system || !undo_redo || !node->has_world_without_file()) {
			return false;
		}
		before = node->get_world();
		if (!nodes_with_world(editor->get_edited_scene_root(), before).has(node)) { // Before the write: every click would leave a file.
			ERR_PRINT_ED("This node is not stored in the open scene, so its world cannot be saved from here. Open the scene that it belongs to, or enable "
						 "'Editable Children' on its instance.");
			return false;
		}
		path = proposed_path(editor->get_edited_scene_root()->get_scene_file_path(), node->get_name());
	}
	const Error error = before->save_to_file(path);
	if (error != OK) {
		if (FileAccess::exists(path)) { DirAccess::remove_absolute(path); } // It did not exist before.
		ERR_PRINT_ED(vformat("The splat world could not be written to '%s' (%s). The scene is unchanged.", path, error_names[error]));
		return false;
	}
	// Import the file before anything loads it, so that the node gets what the scene will load from now on.
	file_system->update_file(path);
	file_system->reimport_files({ path });
	const Ref<GaussianSplatWorld> after = ResourceLoader::load(path, "GaussianSplatWorld");
	// Resolved again: the import can close or reload the scene.
	GaussianSplatWorld3D *node = _get_world_node(p_node_id);
	Node *root = editor->get_edited_scene_root();
	Vector<GaussianSplatWorld3D *> nodes;
	if (node && root) { nodes = nodes_with_world(root, before); }
	if (after.is_null() || after->get_splat_count() != before->get_splat_count() || nodes.is_empty()) {
		ERR_PRINT_ED(vformat("The splat world was written to '%s', but %s. The scene is unchanged.", path,
				nodes.is_empty() ? "its node is gone" : "it could not be imported"));
		return false;
	}
	undo_redo->create_action(TTR("Save World as File"), UndoRedo::MERGE_DISABLE, node);
	for (GaussianSplatWorld3D *with_world : nodes) {
		undo_redo->add_do_property(with_world, SNAME("world"), after);
		undo_redo->add_undo_property(with_world, SNAME("world"), before);
		undo_redo->add_do_method(with_world, SNAME("notify_property_list_changed")); // The inspector's button goes and comes back.
		undo_redo->add_undo_method(with_world, SNAME("notify_property_list_changed"));
	}
	undo_redo->commit_action();
	const String lost = not_stored(before);
	if (!lost.is_empty()) {
		WARN_PRINT_ED(vformat("'%s' does not hold everything the world had: a .gsplatworld file does not store %s. Undo brings the old world back.", path, lost));
	}
	return true;
}

#endif // TOOLS_ENABLED
