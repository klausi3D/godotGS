#ifdef TOOLS_ENABLED

#include "gaussian_world_file_offer.h"

#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_import_source_guard.h"

#include "core/config/engine.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/object/message_queue.h"
#include "core/os/thread.h"
#include "core/templates/hash_set.h"
#include "editor/editor_interface.h"
#include "editor/file_system/editor_file_system.h"
#include "editor/gui/progress_dialog.h"
#include "main/main.h"
#include "scene/gui/dialogs.h"
#include "servers/display_server.h"

namespace gs_world_file_offer {

namespace {

constexpr uint64_t NO_SAVE = UINT64_MAX;
uint64_t save_frame = NO_SAVE; // the frame in which the editor announced a save
enum class Answer { NONE,
	YES,
	NO };
Answer answer = Answer::NONE; // of the running save action
bool asking = false;
bool confirmed = false;

HashSet<ObjectID> &declined() {
	static HashSet<ObjectID> worlds;
	return worlds;
}

void on_declined_world_changed(ObjectID p_world) {
	declined().erase(p_world);
}

void on_confirmed() {
	confirmed = true;
}

// Not EditorNode::immediate_confirmation_dialog(): it never resets its flag, so after one "yes" every later call returns true.
bool ask_user(const String &p_text) {
	ConfirmationDialog *dialog = memnew(ConfirmationDialog);
	dialog->set_name("GaussianWorldFileQuestion");
	dialog->set_title(TTR("Splat Worlds Without a File"));
	dialog->set_text(p_text);
	dialog->set_ok_button_text(TTR("Save as Files"));
	dialog->set_cancel_button_text(TTR("Save Without Splats"));
	dialog->connect("confirmed", callable_mp_static(&on_confirmed));
	EditorInterface::get_singleton()->get_base_control()->add_child(dialog);
	confirmed = false;
	asking = true;
	dialog->popup_centered();
	while (dialog->is_visible() && !confirmed) {
		DisplayServer::get_singleton()->process_events();
		if (Main::iteration()) { break; } // The editor is told to quit.
	}
	asking = false;
	memdelete(dialog);
	return confirmed;
}

bool may_ask() {
	if (DisplayServer::get_singleton()->get_name() != "headless") { return true; }
#ifdef TESTS_ENABLED
	return EditorInterface::get_singleton()->get_base_control()->has_meta("gs_ask_in_headless"); // for the editor scenario, which presses the buttons itself
#else
	return false;
#endif
}

void on_scene_save(const Vector<gs_embedded_splats::Place> &p_places, const String &p_scene_path) {
	if (!Thread::is_main_thread()) { return; }
	const bool by_editor = save_frame == Engine::get_singleton()->get_process_frames();
	save_frame = NO_SAVE; // for this scene only, not for what a script saves after it
	if (!by_editor || asking || p_places.is_empty() || MessageQueue::get_singleton()->is_flushing() || !may_ask()) { return; }
	// Files belong next to a scene of the project that can be written, not next to a generated or imported one.
	if (!p_scene_path.begins_with("res://") || p_scene_path.begins_with("res://.godot/") || gs_import_source_guard::is_import_source(p_scene_path) ||
			(FileAccess::exists(p_scene_path) && FileAccess::get_read_only_attribute(p_scene_path))) {
		return;
	}
	give_files(p_places, p_scene_path, &ask_user);
}

String free_path(const String &p_scene_path, const gs_embedded_splats::Place &p_place) {
	const String node = p_place.where.get_slice("'", 1).get_file().validate_filename(); // "node '<path>', property ..."
	const String base = p_scene_path.get_basename() + "_" + (node.is_empty() ? String("world") : node);
	String path = base + ".gsplatworld";
	for (int number = 2; FileAccess::exists(path) || FileAccess::exists(path + ".import") || DirAccess::exists(path); ++number) {
		path = vformat("%s_%d.gsplatworld", base, number);
	}
	return path;
}

} // namespace

void give_files(const Vector<gs_embedded_splats::Place> &p_places, const String &p_scene_path, bool (*p_ask)(const String &p_text)) {
	Vector<gs_embedded_splats::Place> worlds;
	uint64_t splats = 0;
	String list;
	for (const gs_embedded_splats::Place &place : p_places) {
		if (!Object::cast_to<GaussianSplatWorld>(*place.holder) || declined().has(place.holder->get_instance_id())) { continue; }
		worlds.push_back(place);
		splats += place.splats;
		if (worlds.size() <= 10) { list += vformat("\n    %s: %d", place.where, place.splats); }
	}
	if (worlds.is_empty()) { return; }
	if (worlds.size() > 10) { list += "\n    ..."; }
	if (answer == Answer::NONE) {
		answer = p_ask(vformat(TTR("%s holds %d splat world(s) without a file, with %d splats:%s\n\nA scene file cannot hold splats, so they would be lost. Save "
								   "them as .gsplatworld files next to the scene?\n(The answer applies to all scenes of this save.)"),
						 p_scene_path.get_file(), worlds.size(), splats, list))
				? Answer::YES
				: Answer::NO;
	}
	bool written = false;
	for (const gs_embedded_splats::Place &place : worlds) {
		Ref<GaussianSplatWorld> world = place.holder;
		if (answer == Answer::NO) {
			declined().insert(world->get_instance_id());
			world->connect_changed(callable_mp_static(&on_declined_world_changed).bind(world->get_instance_id()), Object::CONNECT_ONE_SHOT);
			continue;
		}
		const String path = free_path(p_scene_path, place);
		const Error error = world->save_to_file(path);
		if (error != OK) {
			if (FileAccess::exists(path)) { DirAccess::remove_absolute(path); } // It did not exist before.
			ERR_PRINT_ED(vformat("The splat world of %s could not be written to '%s' (%s).", place.where, path, error_names[error]));
			continue;
		}
		world->set_path(path);
		written = true;
	}
	if (written && EditorFileSystem::get_singleton()) {
		callable_mp(EditorFileSystem::get_singleton(), &EditorFileSystem::scan_changes).call_deferred();
	}
}

void editor_saves() {
	save_frame = Engine::get_singleton()->get_process_frames();
}

void idle() {
	// The editor runs frames during a save as well, with its progress dialog shown.
	const ProgressDialog *progress = ProgressDialog::get_singleton();
	if (!asking && !(progress && progress->is_visible())) { answer = Answer::NONE; }
}

void install() {
	gs_embedded_splats::set_offer(&on_scene_save);
}

void uninstall() {
	gs_embedded_splats::set_offer(nullptr);
	declined().clear();
	answer = Answer::NONE;
}

} // namespace gs_world_file_offer

#endif // TOOLS_ENABLED
