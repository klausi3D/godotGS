extends SceneTree

# Opening a project with a new version of GodotGS must not cost a working world.
#
# Up to format version 7 the world importer wrote a streamable copy of every world. Since version 8 it writes a paged package.
# Version 9 bakes brighter distant levels, so a package of version 8 is out of date, too. Every new version imports every world
# again when the project is opened. Some sources cannot become a package. Such a world has to stay in the
# project, load in its scenes and draw. All three worlds of this project become packages by now; what happens to one that
# cannot is checked in test_world_import_out_of_core.h ("a source that cannot become a package keeps the old format").
#
# tests/fixtures/world_upgrade_v7/ and _v8/ each hold a project that an editor of that version made and imported, with its file
# cache and its file times (capture_world_upgrade.py). The scenario unpacks each of them, opens it with this binary as an editor
# and then draws every imported world here. No file has changed since the old import, so the new version alone must start the reimport.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const ThrowawayProject := preload("throwaway_project.gd")
const SCENARIO := "Old World Imports Survive An Upgrade"
const EDITOR_MARK := "[WORLD_UPGRADE]"
const FORMAT_OPTION := "hlod/world_format"
const AUTOMATIC := 2
const VIEW := Vector2i(256, 256)
const FIXTURE := "../fixtures/world_upgrade_v%d/project.tar.gz"
const OLD_VERSIONS := [7, 8]
const NEW_VERSION := 9
const WAIT_MSEC := 20_000
# What the new version does with a world, what its one message has to say, and the colour the world draws in.
const WORLDS := {
	"plain.gsplatworld": {"paged": true, "splats": 300, "says": [], "color": 2},
	"islands.gsplatworld": {"paged": true, "splats": 300, "says": ["1 of the 300 splats", "marked as islands"], "color": 0},
	"not_finite.gsplatworld": {"paged": true, "splats": 299, "says": ["1 of the 300 splats", "not finite numbers"], "color": 1},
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


# tar restores the file times, which ZIPReader does not. Windows has its own tar; the one of Git takes C: for a host name.
func _unpack(archive: String) -> bool:
	var tar := OS.get_environment("SystemRoot").path_join("System32/tar.exe") if OS.get_name() == "Windows" else "tar"
	var output := []
	return _check(OS.execute(tar, ["-xzf", archive, "-C", _project], output, true) == 0, "the old project could not be unpacked: %s" % [output])


# The times that the old editor recorded for a file and for its .import file.
func _cached_times(name: String) -> Array:
	for line in FileAccess.get_file_as_string(_project.path_join(".godot/editor/filesystem_cache10")).split("\n"):
		if line.begins_with(name + "::"):
			var fields := line.split("::")
			return [int(fields[3]), int(fields[4])]
	return []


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
	while steady < 5 and Time.get_ticks_msec() <= limit:
		await GsRuntimeReport.frame_drawn()
		pixel = get_root().get_texture().get_image().get_pixel(get_root().size.x / 2, get_root().size.y / 2)
		steady = steady + 1 if pixel[color] > 0.3 and pixel[color] > 2.0 * maxf(pixel[(color + 1) % 3], pixel[(color + 2) % 3]) else 0
	# The time of the last frame counts, too: five good frames that end after the limit are not in time.
	_check(steady == 5 and Time.get_ticks_msec() <= limit, "%s is not in the image within %d ms after the upgrade (middle pixel %s, %d good frames)" % [name, WAIT_MSEC, pixel, steady])
	node.queue_free()
	for i in range(4):
		await GsRuntimeReport.frame_drawn()


func _run() -> void:
	var template: String = get_script().resource_path.get_base_dir().path_join("world_upgrade_editor_project")
	if _check(RenderingServer.get_rendering_device() != null, "the scenario draws the worlds, so it needs a rendering device"):
		_add_view()
	for version: int in OLD_VERSIONS:
		_project = OS.get_user_data_dir().path_join("world_upgrade_%d_v%d" % [OS.get_process_id(), version])
		if _check(ThrowawayProject.copy(ProjectSettings.globalize_path(template), _project), "the editor project could not be copied") \
				and _unpack(ProjectSettings.globalize_path(get_script().resource_path.get_base_dir().path_join(FIXTURE % version).simplify_path())):
			await _upgrade(version)
		ThrowawayProject.remove(_project)
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({"failed": Array(_failures), "passed": _report.assertions})])
	if _failures.is_empty():
		_report.emit_pass()
		quit(0)
	else:
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, "; ".join(_failures)])
		quit(1)


func _upgrade(version: int) -> void:
	var failed_before := _failures.size()
	var text := []
	var old_files := {}
	for name in WORLDS:
		var config := _import_file(name)
		_check(config.get_value("remap", "importer_version", 0) == version, "premise: version %d imported %s" % [version, name])
		if version == 7:
			_check(config.get_value("params", "hlod/output_format", -1) == 0, "premise: version 7 imported %s with its default" % name)
			_check(not config.has_section_key("params", FORMAT_OPTION), "premise: version 7 does not know %s" % FORMAT_OPTION)
		else:
			_check(config.get_value("params", FORMAT_OPTION, -1) == AUTOMATIC, "premise: version %d imported %s with its default" % [version, name])
		var on_disk := [FileAccess.get_modified_time(_project.path_join(name)), FileAccess.get_modified_time(_project.path_join(name + ".import"))]
		_check(_cached_times(name) == on_disk, "premise: %s has not changed since the old import (%s in the cache, %s on disk)" % [name, _cached_times(name), on_disk])
		old_files[name] = FileAccess.get_file_as_bytes(_imported_path(name))
		_check(not old_files[name].is_empty(), "premise: version %d left an imported file for %s" % [version, name])
	if _failures.size() > failed_before:
		return

	var after := _editor("open", text)
	var imported := {}
	for name in WORLDS:
		var expected: Dictionary = WORLDS[name]
		var fact: Dictionary = after.get(name, {})
		_check(fact.get("in_scene", false) and fact["splats"] == expected["splats"], "%s is in its scene after the upgrade from version %d (%s)" % [name, version, fact])
		_check(fact.get("paged", false) == expected["paged"], "%s is %sa paged package after the upgrade (%s)" % [name, "" if expected["paged"] else "not ", fact])
		var config := _import_file(name)
		_check(config.get_value("remap", "valid", true) and config.get_value("remap", "importer_version", 0) == NEW_VERSION, "the import of %s by version %d was made again, is valid and of version %d (%s)" % [name, version, NEW_VERSION, config.get_value("remap", "importer_version", 0)])
		var metadata: Dictionary = config.get_value("remap", "metadata", {})
		_check(metadata.get("importer_format_version", 0) == NEW_VERSION and not metadata.get("kept_previous_import", true), "%s has a new file, not the one of version %d" % [name, version])
		_check(config.get_value("params", FORMAT_OPTION, -1) == AUTOMATIC, "%s has the option value Automatic (%s)" % [name, config.get_value("params", FORMAT_OPTION, -1)])
		if not expected["says"].is_empty():
			var told := Array(text.back().split("\n")).filter(func(line: String) -> bool: return line.contains(name) and expected["says"].all(func(part: String) -> bool: return line.contains(part)))
			_check(told.size() == 1, "one message about %s says %s (%d)" % [name, expected["says"], told.size()])
		if not expected["paged"]:
			_check(FileAccess.get_file_as_bytes(_imported_path(name)) == old_files[name], "%s has the file that version %d wrote" % [name, version])
		imported[name] = FileAccess.get_modified_time(_project.path_join(name + ".import"))

	OS.delay_msec(1100) # the file system compares whole seconds
	var again := _editor("open", text)
	for name in WORLDS:
		_check(again.get(name, {}).get("in_scene", false), "%s is in its scene at the next start" % name)
		_check(FileAccess.get_modified_time(_project.path_join(name + ".import")) == imported[name], "%s is not imported again at the next start" % name)

	if RenderingServer.get_rendering_device() == null:
		return # reported by _run()
	for name in WORLDS:
		await _draws(name, WORLDS[name]["color"])
