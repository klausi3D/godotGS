extends SceneTree

# Opening a project with a new version of GodotGS must not cost a working world.
#
# Up to format version 7 the world importer wrote a streamable copy of every world. Version 8 writes a paged package and
# imports every world again when the project is opened. Some sources cannot become a package. Such a world has to stay in the
# project, load in its scenes and draw.
#
# The scenario writes worlds, starts this binary as an editor that imports them in the old format, gives their .import files
# the content that version 7 wrote, opens the project with another editor start, and then draws every imported world here.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const ThrowawayProject := preload("throwaway_project.gd")
const SCENARIO := "Old World Imports Survive An Upgrade"
const EDITOR_MARK := "[WORLD_UPGRADE]"
const FORMAT_OPTION := "hlod/world_format"
const AUTOMATIC := 2
const VIEW := Vector2i(256, 256)
const SPLATS := 1500
const RADIUS := 0.5
const WAIT_MSEC := 20_000
# What the new version does with a world, the reason it has to name, and the colour the world draws in.
const WORLDS := {
	"plain.gsplatworld": {"paged": true, "reason": "", "color": 2},
	"islands.gsplatworld": {"paged": false, "reason": "paged_v4_islands_unsupported", "color": 0},
	"not_finite.gsplatworld": {"paged": false, "reason": "paged_v4_bake_failed", "color": 1},
}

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


func _write_world(name: String, color: int) -> bool:
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	var sh := PackedFloat32Array()
	for i in range(SPLATS):
		var h := 1.0 - (2.0 * i + 1.0) / SPLATS
		var a := i * PI * (3.0 - sqrt(5.0))
		var q := sqrt(1.0 - h * h)
		positions.append((Vector3(q * cos(a), h, q * sin(a)) * RADIUS * 256.0).round() / 256.0)
		scales.append(Vector3.ONE * RADIUS * 0.08)
		rotations.append(Quaternion())
		opacities.append(0.98)
		for channel in range(3):
			sh.append(1.4 if channel == color else -1.4)
	if name == "not_finite.gsplatworld":
		scales[7] = Vector3(NAN, 0.01, 0.01)
	var data := GaussianData.new()
	data.resize(SPLATS)
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(sh)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if name == "islands.gsplatworld":
		var ids: Array[int] = []
		ids.resize(SPLATS)
		ids[7] = 1
		world.metadata = {"gs_ply_semantics": {"fields": 4, "island_ids": ids}}
	return world.save_to_file(_project.path_join(name)) == OK


# One editor start on the project. Returns what the plugin saw, and puts everything the editor printed into r_text.
func _editor(step: String, r_text: Array) -> Dictionary:
	var output := []
	var code := OS.execute(OS.get_executable_path(), ["--headless", "--editor", "--path", _project, "--", step], output, true)
	r_text.append("" if output.is_empty() else output[0])
	for line in r_text.back().split("\n"):
		var at: int = line.find(EDITOR_MARK)
		if at >= 0 and code == 0:
			var facts = JSON.parse_string(line.substr(at + EDITOR_MARK.length()))
			if facts is Dictionary:
				return facts
	_check(false, "the editor did not finish step '%s' (exit code %d): %s" % [step, code, r_text.back().right(2000)])
	return {}


func _import_file(name: String) -> ConfigFile:
	var config := ConfigFile.new()
	config.load(_project.path_join(name + ".import"))
	return config


func _imported_path(name: String) -> String:
	return _project.path_join(str(_import_file(name).get_value("remap", "path", "")).trim_prefix("res://"))


# What version 7 wrote: its number, its option with its default, and no version in the metadata.
func _make_import_file_old(name: String) -> void:
	var config := _import_file(name)
	config.set_value("remap", "importer_version", 7)
	var metadata: Dictionary = config.get_value("remap", "metadata", {})
	metadata.erase("importer_format_version")
	config.set_value("remap", "metadata", metadata)
	config.erase_section_key("params", FORMAT_OPTION)
	config.set_value("params", "hlod/output_format", 0)
	config.save(_project.path_join(name + ".import"))


func _add_view() -> void:
	get_root().size = VIEW
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	get_root().add_child(world_environment)
	var camera := Camera3D.new()
	camera.position = Vector3(0.0, 0.0, 2.0)
	camera.fov = 50.0
	get_root().add_child(camera)
	camera.make_current()


# Draws the file that the editor imported, alone, and waits for its colour in the middle of the image.
func _draws(name: String, color: int) -> void:
	var path := _imported_path(name)
	var world: GaussianSplatWorld = ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) if FileAccess.file_exists(path) else null
	if not _check(world != null, "%s has no imported file that loads (%s)" % [name, path]):
		return
	var node := GaussianSplatWorld3D.new()
	node.world = world
	get_root().add_child(node)
	var limit := Time.get_ticks_msec() + WAIT_MSEC
	var pixel := Color.BLACK
	var steady := 0
	while steady < 5 and Time.get_ticks_msec() < limit:
		await GsRuntimeReport.frame_drawn()
		pixel = get_root().get_texture().get_image().get_pixel(get_root().size.x / 2, get_root().size.y / 2)
		steady = steady + 1 if pixel[color] > 0.3 and pixel[color] > 2.0 * maxf(pixel[(color + 1) % 3], pixel[(color + 2) % 3]) else 0
	_check(steady == 5, "%s is not in the image after the upgrade (middle pixel %s)" % [name, pixel])
	node.queue_free()
	for i in range(4):
		await GsRuntimeReport.frame_drawn()


func _run() -> void:
	var template: String = get_script().resource_path.get_base_dir().path_join("world_upgrade_editor_project")
	_project = OS.get_user_data_dir().path_join("world_upgrade_%d" % OS.get_process_id())
	if _check(ThrowawayProject.copy(ProjectSettings.globalize_path(template), _project), "the editor project could not be copied"):
		await _upgrade()
	ThrowawayProject.remove(_project)
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({"failed": Array(_failures), "passed": _report.assertions})])
	if _failures.is_empty():
		_report.emit_pass()
		quit(0)
	else:
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, "; ".join(_failures)])
		quit(1)


func _upgrade() -> void:
	for name in WORLDS:
		if not _check(_write_world(name, WORLDS[name]["color"]), "%s could not be written" % name):
			return
	var text := []
	var before := _editor("old", text)
	var old_files := {}
	for name in WORLDS:
		var fact: Dictionary = before.get(name, {})
		if not _check(fact.get("in_scene", false) and fact["splats"] == SPLATS and not fact["paged"], "premise: %s is in the project in the old format (%s)" % [name, fact]):
			return
		old_files[name] = FileAccess.get_file_as_bytes(_imported_path(name))
		_make_import_file_old(name)

	var after := _editor("open", text)
	var imported := {}
	for name in WORLDS:
		var expected: Dictionary = WORLDS[name]
		var fact: Dictionary = after.get(name, {})
		_check(fact.get("in_scene", false) and fact["splats"] == SPLATS, "%s is in its scene after the upgrade (%s)" % [name, fact])
		_check(fact.get("paged", false) == expected["paged"], "%s is %sa paged package after the upgrade (%s)" % [name, "" if expected["paged"] else "not ", fact])
		var config := _import_file(name)
		_check(config.get_value("remap", "valid", true) and config.get_value("remap", "importer_version", 0) == 8, "the import of %s is valid and of version 8" % name)
		_check(config.get_value("params", FORMAT_OPTION, -1) == AUTOMATIC, "%s has the option value Automatic (%s)" % [name, config.get_value("params", FORMAT_OPTION, -1)])
		if not expected["paged"]:
			_check(FileAccess.get_file_as_bytes(_imported_path(name)) == old_files[name], "%s has the file that version 7 wrote" % name)
			var told := Array(text.back().split("\n")).filter(func(line: String) -> bool: return line.contains(name) and line.contains(expected["reason"]) and line.contains("Streamable Copy"))
			_check(told.size() == 1, "one message names %s, the reason %s and the format it has now (%d)" % [name, expected["reason"], told.size()])
		imported[name] = FileAccess.get_modified_time(_project.path_join(name + ".import"))

	OS.delay_msec(1100) # the file system compares whole seconds
	var again := _editor("open", text)
	for name in WORLDS:
		_check(again.get(name, {}).get("in_scene", false), "%s is in its scene at the next start" % name)
		_check(FileAccess.get_modified_time(_project.path_join(name + ".import")) == imported[name], "%s is not imported again at the next start" % name)

	if not _check(RenderingServer.get_rendering_device() != null, "the scenario draws the worlds, so it needs a rendering device"):
		return
	_add_view()
	for name in WORLDS:
		await _draws(name, WORLDS[name]["color"])
