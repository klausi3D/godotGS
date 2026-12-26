extends SceneTree

# A command line export that packs a world the exported game cannot draw ends with exit code 1, so that a build script sees it.
# The project has four worlds. The import of the first one fails and leaves an empty world, the second one is in the old format
# and not imported at all (importer "keep"), and the two after them are paged packages: a world that is fine must not take the
# failure back. Godot itself ends such an export with 0, because an export
# plugin can only report errors. An export from inside a running editor leaves the editor's exit code alone.
#
# The scenario runs headless. It copies world_export_project/ to user://, writes the worlds there, lets this binary import the
# project and exports it as a pack, which needs no export template. No GPU.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const ThrowawayProject := preload("throwaway_project.gd")
const SCENARIO := "World Export Fails Loudly"
const LAST_WORD := "the export ends with exit code 1, because 2 world file(s)"
const INSIDE := "[EXPORT_INSIDE]"
# The export takes the files in the order of their names.
const FAILED := "a_failed"
const OLD := "a_old"
const REFUSED := [FAILED, OLD]
const FINE := ["b_new", "c_new"]

var _report := GsRuntimeReport.new(SCENARIO)
var _project := ""
var _failures: PackedStringArray = []


func _init() -> void:
	call_deferred("_run")


func _check(ok: bool, what: String) -> bool:
	if ok:
		_report.ok()
	else:
		_failures.append(what)
	return ok


# Too far away for a tree: a splat at p_first. No package can be made of such a world.
func _world(seed_value: int, p_first := Vector3.ZERO) -> GaussianSplatWorld:
	const COUNT := 400
	var rng := RandomNumberGenerator.new()
	rng.seed = seed_value
	var data := GaussianData.new()
	data.resize(COUNT)
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	for i in COUNT:
		positions.append(Vector3(rng.randf_range(-1.0, 1.0), rng.randf_range(-1.0, 1.0), rng.randf_range(-1.0, 1.0)))
		scales.append(Vector3.ONE * 0.02)
		rotations.append(Quaternion.IDENTITY)
		opacities.append(0.9)
	positions[0] = p_first
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	return world


func _godot(arguments: PackedStringArray, r_text: Array) -> int:
	var output := []
	var code := OS.execute(OS.get_executable_path(), PackedStringArray(["--headless", "--path", _project]) + arguments, output, true)
	r_text.append("" if output.is_empty() else output[0])
	return code


func _import_value(name: String, section: String, key: String) -> Variant:
	var config := ConfigFile.new()
	config.load(_project.path_join(name + ".import"))
	return config.get_value(section, key, null)


func _run() -> void:
	var template: String = get_script().resource_path.get_base_dir().path_join("world_export_project")
	_project = OS.get_user_data_dir().path_join("world_export_%d" % OS.get_process_id())
	if _check(ThrowawayProject.copy(ProjectSettings.globalize_path(template), _project), "the project could not be copied"):
		_export()
	ThrowawayProject.remove(_project)
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({"failed": Array(_failures), "passed": _report.assertions})])
	if _failures.is_empty():
		_report.emit_pass()
		quit(0)
	else:
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, "; ".join(_failures)])
		quit(1)


func _export() -> void:
	for name: String in REFUSED + FINE:
		_check(_world(name.unicode_at(0), Vector3(1e30, 0.0, 0.0) if name == FAILED else Vector3.ZERO).save_to_file(_project.path_join(name + ".gsplatworld")) == OK, "premise: %s.gsplatworld is written" % name)
	var options := ConfigFile.new()
	options.set_value("remap", "importer", "keep")
	options.save(_project.path_join(OLD + ".gsplatworld.import"))

	var text := []
	var code := _godot(["--import"], text)
	_check(code == 0, "premise: the import ends with 0 (%d): %s" % [code, text.back().right(2000)])
	for name: String in REFUSED + FINE:
		var metadata: Dictionary = _import_value(name + ".gsplatworld", "remap", "metadata") if _import_value(name + ".gsplatworld", "remap", "metadata") is Dictionary else {}
		var format: String = {FAILED: "import_failed", OLD: ""}.get(name, "paged_v4")
		var found: String = metadata.get("output_format", metadata.get("hlod_skip_reason", ""))
		_check(found == format, "premise: %s.gsplatworld is imported as %s (%s)" % [name, format, found])
	if not _failures.is_empty():
		return

	var pack := _project.path_join("all.pck")
	code = _godot(["--export-pack", "Everything", pack], text)
	_check(code == 1, "an export with worlds that cannot be drawn ends with 1 (%d)" % code)
	for name: String in REFUSED:
		_check(text.back().contains("Gaussian Splat World: res://%s.gsplatworld" % name), "the export names %s: %s" % [name, text.back().right(2000)])
	_check(text.back().contains("paged_v4_bake_failed"), "the export says why the import failed: %s" % text.back().right(2000))
	for name: String in FINE:
		_check(not text.back().contains("Gaussian Splat World: res://%s.gsplatworld" % name), "the export does not report %s, which is fine" % name)
	_check(text.back().count(LAST_WORD) == 1, "the export says once why it ends with 1")
	_check(FileAccess.file_exists(pack), "the pack is written all the same")

	pack = _project.path_join("without.pck")
	code = _godot(["--export-pack", "Without the refused worlds", pack], text)
	_check(code == 0, "an export that excludes the worlds ends with 0 (%d): %s" % [code, text.back().right(2000)])
	_check(not text.back().contains("Gaussian Splat World:"), "an export that excludes the worlds reports nothing")
	_check(FileAccess.file_exists(pack), "the pack without the worlds is written")

	code = _godot(["--editor", "--", "export_inside"], text)
	var inside := {}
	for line: String in text.back().split("\n"):
		if line.contains(INSIDE):
			inside = JSON.parse_string(line.substr(line.find(INSIDE) + INSIDE.length()))
	var reported: Array = inside.get("errors", [])
	_check(reported.size() == 2 and str(reported).contains(FAILED + ".gsplatworld") and str(reported).contains(OLD + ".gsplatworld"), "premise: the export from inside the editor reports both worlds (%s): %s" % [inside, text.back().right(2000)])
	_check(code == 0 and not text.back().contains(LAST_WORD), "an export from inside the editor does not change the editor's exit code (%d)" % code)
