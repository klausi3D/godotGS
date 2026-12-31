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
const ThrowawayProject := preload("throwaway_project.gd")
const SCENARIO := "Imported Splat Sources Survive Scene Save"
const MARK := "[SOURCE_GUARD]"
const MIN_CHECKS := 100 # A plugin that stops early must not pass; the exact number is compared with the plugin's own count.

var _report := GsRuntimeReport.new(SCENARIO)


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	quit(1)


func _run() -> void:
	var template: String = get_script().resource_path.get_base_dir().path_join("imported_source_editor_project")
	var project := OS.get_user_data_dir().path_join("imported_source_guard_%d" % OS.get_process_id())
	if not ThrowawayProject.copy(ProjectSettings.globalize_path(template), project):
		_fail("the editor project could not be copied from %s to %s" % [template, project])
		return
	var output := []
	var code := OS.execute(OS.get_executable_path(), ["--headless", "--editor", "--path", project], output, true)
	ThrowawayProject.remove(project)
	var text: String = "" if output.is_empty() else output[0]
	var passed := 0
	var failed: PackedStringArray = []
	var pending_undo: Array[String] = []
	for kind in ["GaussianSplatNode3D", "GaussianSplatWorld3D"]:
		pending_undo.append(kind + " undo restores inheritance")
		pending_undo.append(kind + " undo keeps a sibling override")
		pending_undo.append(kind + " undo keeps an explicit equal colour")
		pending_undo.append("region undo round trip " + kind)
	var minimum := MIN_CHECKS + pending_undo.size()
	var announced := -1
	for line in text.split("\n"):
		var at := line.find(MARK)
		if at < 0:
			continue
		var said := line.substr(at + MARK.length()).strip_edges()
		if said.begins_with("ok "):
			pending_undo.erase(said.substr(3))
			passed += 1
			_report.ok()
		elif said.begins_with("FAIL "):
			failed.append(said.substr(5))
		elif said.begins_with("done "):
			announced = int(said.substr(5))
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({"passed": passed, "failed": Array(failed), "announced": announced, "editor_exit_code": code})])
	if not failed.is_empty():
		_fail("%d of %d checks failed: %s" % [failed.size(), failed.size() + passed, "; ".join(failed)])
	elif text.contains("SCRIPT ERROR"): # It ends one function of the plugin, whose other checks then never run.
		_fail("the editor plugin has an error: %s" % text.substr(text.find("SCRIPT ERROR"), 600))
	elif not pending_undo.is_empty():
		_fail("missing inspector undo checks: %s" % [pending_undo])
	elif code != 0 or announced != passed or passed < minimum:
		_fail("the editor did not finish the scenario (exit code %d, %d checks seen, %d announced): %s" % [code, passed, announced, text.right(3000)])
	else:
		_report.emit_pass()
		quit(0)
