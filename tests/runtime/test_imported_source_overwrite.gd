extends SceneTree

# Saving a scene must never write over the source file of an imported splat resource.
#
# The editor saves every cached resource that is marked as edited to its own path, and for an imported resource that path is
# the source file. A reimport marked a loaded world as edited; a paged world has no splats in memory, so the next scene save
# replaced the source with an empty resource (28,912 bytes before, 232 after).
#
# The scenario runs headless. It copies imported_source_editor_project/ to user://, starts this binary as an editor on the
# copy and reads the checks the plugin there prints (addons/source_guard/plugin.gd). No GPU.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Imported Splat Sources Survive Scene Save"
const MARK := "[SOURCE_GUARD]"
const MIN_CHECKS := 100 # A plugin that stops early must not pass; the exact number is compared with the plugin's own count.

var _report := GsRuntimeReport.new(SCENARIO)


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	quit(1)


func _copy(from: String, to: String) -> bool:
	if DirAccess.make_dir_recursive_absolute(to) != OK:
		return false
	for name in DirAccess.get_directories_at(from):
		if not name.begins_with(".") and not _copy(from.path_join(name), to.path_join(name)):
			return false
	for name in DirAccess.get_files_at(from):
		if DirAccess.copy_absolute(from.path_join(name), to.path_join(name)) != OK:
			return false
	return true


func _remove(path: String) -> void:
	for name in DirAccess.get_directories_at(path):
		_remove(path.path_join(name))
	var directory := DirAccess.open(path)
	if directory != null:
		directory.include_hidden = true
		for name in directory.get_directories():
			_remove(path.path_join(name))
		for name in directory.get_files():
			directory.remove(name)
	DirAccess.remove_absolute(path)


func _run() -> void:
	var template: String = get_script().resource_path.get_base_dir().path_join("imported_source_editor_project")
	var project := OS.get_user_data_dir().path_join("imported_source_guard_%d" % OS.get_process_id())
	if not _copy(ProjectSettings.globalize_path(template), project):
		_fail("the editor project could not be copied from %s to %s" % [template, project])
		return
	var output := []
	var code := OS.execute(OS.get_executable_path(), ["--headless", "--editor", "--path", project], output, true)
	_remove(project)
	var text: String = "" if output.is_empty() else output[0]
	var passed := 0
	var failed: PackedStringArray = []
	var announced := -1
	for line in text.split("\n"):
		var at := line.find(MARK)
		if at < 0:
			continue
		var said := line.substr(at + MARK.length()).strip_edges()
		if said.begins_with("ok "):
			passed += 1
			_report.ok()
		elif said.begins_with("FAIL "):
			failed.append(said.substr(5))
		elif said.begins_with("done "):
			announced = int(said.substr(5))
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({"passed": passed, "failed": Array(failed), "announced": announced, "editor_exit_code": code})])
	if not failed.is_empty():
		_fail("%d of %d checks failed: %s" % [failed.size(), failed.size() + passed, "; ".join(failed)])
	elif code != 0 or announced != passed or passed < MIN_CHECKS:
		_fail("the editor did not finish the scenario (exit code %d, %d checks seen, %d announced): %s" % [code, passed, announced, text.right(3000)])
	else:
		_report.emit_pass()
		quit(0)
