extends SceneTree

# An import that failed because of a full disk or a busy file runs again at the next start of the editor, once for each start,
# until it works, but three times at most (test_world_import_out_of_core.h). One that failed because of the world itself does not: that would cost every start the time of the import.
#
# The scenario runs headless. It copies world_export_project/ to user://, writes three worlds there and starts this binary on
# the project four times with --import. A file in the place of the importer's temporary folder stands for the busy drive. No GPU.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const ThrowawayProject := preload("throwaway_project.gd")
const SCENARIO := "World Import Tries Again After A Full Disk"
const FINE := "fine"
const BLOCKED := "blocked"
const UNFIT := "unfit"
const WORLDS := [FINE, BLOCKED, UNFIT]
# Whether the drive is busy at each start, and what the worlds are afterwards. The import of a world that is not named in
# `runs` must not run.
const STARTS := [
	{"busy": true, "runs": [FINE, BLOCKED, UNFIT], "after": {FINE: "paged_v4", BLOCKED: "import_failed", UNFIT: "import_failed"}},
	{"busy": true, "runs": [BLOCKED], "after": {FINE: "paged_v4", BLOCKED: "import_failed", UNFIT: "import_failed"}},
	{"busy": false, "runs": [BLOCKED], "after": {FINE: "paged_v4", BLOCKED: "paged_v4", UNFIT: "import_failed"}},
	{"busy": false, "runs": [], "after": {FINE: "paged_v4", BLOCKED: "paged_v4", UNFIT: "import_failed"}},
]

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


# With a splat too far away for a tree no package can be made of the world.
func _world(too_far: bool) -> GaussianSplatWorld:
	const COUNT := 400
	var data := GaussianData.new()
	data.resize(COUNT)
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	for i in COUNT:
		positions.append(Vector3(i % 20, i / 20, 0.0) * 0.1)
		scales.append(Vector3.ONE * 0.02)
		rotations.append(Quaternion.IDENTITY)
		opacities.append(0.9)
	if too_far:
		positions[0] = Vector3(1e30, 0.0, 0.0)
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	return world


func _source(name: String) -> String:
	return name + ".gsplatworld"


func _import_file(name: String) -> String:
	return _project.path_join(_source(name) + ".import")


func _run() -> void:
	var template: String = get_script().resource_path.get_base_dir().path_join("world_export_project")
	_project = OS.get_user_data_dir().path_join("world_import_retry_%d" % OS.get_process_id())
	if _check(ThrowawayProject.copy(ProjectSettings.globalize_path(template), _project), "the project could not be copied"):
		_starts()
	ThrowawayProject.remove(_project)
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({"import_failed": Array(_failures), "passed": _report.assertions})])
	if _failures.is_empty():
		_report.emit_pass()
		quit(0)
	else:
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, "; ".join(_failures)])
		quit(1)


func _starts() -> void:
	var sources := {}
	for name: String in WORLDS:
		_check(_world(name == UNFIT).save_to_file(_project.path_join(_source(name))) == OK, "premise: %s is written" % name)
		sources[name] = FileAccess.get_file_as_bytes(_project.path_join(_source(name)))
	# Where the importer builds the package of the blocked world (gs_world_rewrite::StagingDir).
	var imported := _project.path_join(".godot/imported")
	var output := "%s-%s.gsplatworld" % [_source(BLOCKED), ("res://" + _source(BLOCKED)).md5_text()]
	var blocker := imported.path_join(".gsv4_" + output.md5_text().left(16))
	_check(DirAccess.make_dir_recursive_absolute(imported) == OK, "premise: the folder of the imported files is there")
	FileAccess.open(blocker, FileAccess.WRITE).store_string("busy")

	var times := {}
	for number in STARTS.size():
		var start: Dictionary = STARTS[number]
		if not start["busy"] and FileAccess.file_exists(blocker):
			DirAccess.remove_absolute(blocker)
		OS.delay_msec(1100) # the file times compare whole seconds
		var printed := []
		var code := OS.execute(OS.get_executable_path(), ["--headless", "--path", _project, "--import"], printed, true)
		var text: String = "" if printed.is_empty() else printed[0]
		_check(code == 0, "start %d ends with 0 (%d): %s" % [number, code, text.right(2000)])
		_check(FileAccess.file_exists(blocker) == start["busy"], "premise: start %d leaves the drive as it was" % number)
		for name: String in WORLDS:
			var config := ConfigFile.new()
			config.load(_import_file(name))
			var metadata = config.get_value("remap", "metadata", {})
			var format: String = metadata.get("output_format", metadata.get("hlod_skip_reason", "")) if metadata is Dictionary else ""
			_check(format == start["after"][name], "start %d: %s is %s (%s)" % [number, name, start["after"][name], format])
			_check(config.get_value("remap", "valid", true), "start %d: the import of %s is valid, so scenes keep the world" % [number, name])
			var time := FileAccess.get_modified_time(_import_file(name))
			_check((time != times.get(name, 0)) == (name in start["runs"]), "start %d: %s is %simported" % [number, name, "" if name in start["runs"] else "not "])
			times[name] = time
			var failed: bool = name in start["runs"] and format == "import_failed"
			var told := text.count("could not import res://" + _source(name))
			_check(told == (1 if failed else 0), "start %d: %d message(s) about %s: %s" % [number, told, name, text.right(2000)])
	for name: String in WORLDS:
		_check(FileAccess.get_file_as_bytes(_project.path_join(_source(name))) == sources[name], "the source of %s is unchanged" % name)
