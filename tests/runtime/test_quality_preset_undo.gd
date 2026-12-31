extends SceneTree

# Run with --headless --path tests/runtime/hlod_main_view_project --script <absolute path to this file>.
# Only the disposable project runs the editor plugin and writes scenes.
const GsRuntimeReport := preload("gs_runtime_report.gd")
const ThrowawayProject := preload("throwaway_project.gd")
const MARK := "[PRESET_UNDO]"
const STEPS := ["initial", "performance", "one action", "undo", "redo", "reload redo", "undo again", "reload undo"]


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	quit(1)


func _run() -> void:
	var template: String = get_script().resource_path.get_base_dir().path_join("preset_editor_project")
	var project := OS.get_user_data_dir().path_join("preset_probe_%d" % OS.get_process_id())
	if DirAccess.dir_exists_absolute(project) or not ThrowawayProject.copy(ProjectSettings.globalize_path(template), project):
		_fail("Cannot create the temporary preset project")
		return
	var output := []
	var code := OS.execute(OS.get_executable_path(), ["--headless", "--editor", "--path", project, "--", "preset-probe"], output, true)
	ThrowawayProject.remove(project)
	var text: String = "" if output.is_empty() else output[0]
	var report := GsRuntimeReport.new("Quality Preset Undo")
	var missing := ["script respects the named preset", "merged custom"]
	for kind in ["button", "dropdown", "merged"]:
		for step in STEPS:
			missing.append(kind + " " + step)
	var failures := []
	for line in text.split("\n"):
		var at := line.find(MARK)
		if at < 0:
			continue
		var message := line.substr(at + MARK.length()).strip_edges()
		if message.begins_with("ok ") and message.substr(3) in missing:
			missing.erase(message.substr(3))
			report.ok()
		else:
			failures.append(message)
	for error in ["Inconsistent undo history", "Inconsistent redo history"]:
		if text.contains(error):
			failures.append(error)
	var metrics := {"missing": missing, "failures": failures, "editor_exit_code": code}
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(metrics)])
	if code != 0 or not failures.is_empty() or not missing.is_empty() or text.contains("SCRIPT ERROR"):
		_fail("Editor preset checks failed: %s" % text.right(2400))
		return
	report.emit_pass()
	quit(0)
