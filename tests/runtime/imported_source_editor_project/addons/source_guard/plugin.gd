@tool
extends EditorPlugin

# The editor half of tests/runtime/test_imported_source_overwrite.gd. A scene shows one splat resource of every imported
# kind; the plugin reimports, reloads, edits and saves the way a user or a tool script does and compares the bytes of the
# source files after every scene save. It prints one line per check and a last line with their number.

const MARK := "[SOURCE_GUARD]"
const REFUSAL := "is imported from this file"
const WATCHDOG_SEC := 200.0

# res:// path -> what it stands for.
const FILES := {
	"res://plain_to_v4.gsplatworld": "world, plain source, imported as V4",
	"res://v4_to_v4.gsplatworld": "world, V4 source, imported as V4",
	"res://streamable.gsplatworld": "world, imported as a streamable copy",
	"res://in_memory.gsplatworld": "world, streamable import loaded into memory",
	"res://cloud.ply": "PLY asset",
	"res://cloud.spz": "SPZ asset",
}

# The import option that chooses the format, and the value of every world that does not take the default.
const FORMAT_OPTION := "hlod/output_format"
const FORMATS := {
	"res://plain_to_v4.gsplatworld": 1, # Paged V4 Package
	"res://v4_to_v4.gsplatworld": 1,
}

# Assets that belong to the project itself: the editor saves a change into them.
const OWN: Array[String] = ["res://own.res", "res://own.tres"]


class ErrorLog extends Logger:
	var lines: PackedStringArray = []
	var mutex := Mutex.new()

	func _log_error(_function: String, _file: String, _line: int, code: String, rationale: String, _editor_notify: bool, _type: int, _backtraces: Array[ScriptBacktrace]) -> void:
		mutex.lock()
		lines.append(rationale if not rationale.is_empty() else code)
		mutex.unlock()

	func take() -> PackedStringArray:
		mutex.lock()
		var out := lines
		lines = PackedStringArray()
		mutex.unlock()
		return out


var _errors := ErrorLog.new()
var _checks := 0
var _bytes := {}
var _reimported: PackedStringArray = []
var _reloaded: PackedStringArray = []
var _press := "" # what the user presses in the question about worlds without a file: "yes", "no", or nothing expected
var _questions := 0


func _enter_tree() -> void:
	OS.add_logger(_errors)
	EditorInterface.get_resource_filesystem().resources_reimported.connect(func(paths: PackedStringArray) -> void: _reimported.append_array(paths))
	EditorInterface.get_resource_filesystem().resources_reload.connect(func(paths: PackedStringArray) -> void: _reloaded.append_array(paths))
	get_tree().create_timer(WATCHDOG_SEC).timeout.connect(func() -> void:
		print("%s FAIL the editor scenario did not finish within %d s" % [MARK, int(WATCHDOG_SEC)])
		get_tree().quit(1))
	_answer_questions.call_deferred()
	_run.call_deferred()


func _exit_tree() -> void:
	OS.remove_logger(_errors)


func _check(ok: bool, what: String) -> void:
	_checks += 1
	print("%s %s %s" % [MARK, "ok" if ok else "FAIL", what])


func _wait(frames: int) -> void:
	for i in range(frames):
		await get_tree().process_frame


func _data(seed_value: int) -> GaussianData:
	var rng := RandomNumberGenerator.new()
	rng.seed = seed_value
	var data := GaussianData.new()
	data.resize(400)
	var p := PackedVector3Array()
	var s := PackedVector3Array()
	var r: Array[Quaternion] = []
	var o := PackedFloat32Array()
	var sh := PackedFloat32Array()
	for i in range(400):
		p.append(Vector3(i % 20, i / 20, rng.randi_range(0, 7)) * 0.125)
		s.append(Vector3(0.05, 0.02, 0.01))
		r.append(Quaternion(Vector3(0, 0, 1), i * 0.1))
		o.append(0.9)
		sh.append_array([rng.randf(), rng.randf(), rng.randf()])
	data.set_positions(p)
	data.set_scales(s)
	data.set_rotations(r)
	data.set_opacities(o)
	data.set_spherical_harmonics(sh)
	return data


func _world(seed_value: int, tree: bool) -> GaussianSplatWorld:
	var world := GaussianSplatWorld.new()
	world.gaussian_data = _data(seed_value)
	if tree:
		world.bake_hlod()
	return world


# The legacy SPZ v2 layout: 16-byte header, then gzip of position (3 x 24 bit), alpha, colour, scale and rotation blocks.
func _write_spz(path: String, count: int) -> void:
	var payload := PackedByteArray()
	for i in range(count):
		for v in [(i % 10) * 0.1, (i / 10) * 0.1, -1.0]:
			var fixed := int(round(v * 4096.0)) & 0xFFFFFF
			payload.append_array([fixed & 0xFF, (fixed >> 8) & 0xFF, (fixed >> 16) & 0xFF])
	for block in [[230], [200, 100, 50], [112, 112, 112], [128, 128, 128]]:
		for i in range(count):
			payload.append_array(block)
	var file := FileAccess.open(path, FileAccess.WRITE)
	file.store_32(0x5053474E)
	file.store_32(2)
	file.store_32(count)
	file.store_buffer(PackedByteArray([0, 12, 0, 0]))
	file.store_buffer(payload.compress(FileAccess.COMPRESSION_GZIP))
	file.close()


func _read(path: String) -> PackedByteArray:
	return FileAccess.get_file_as_bytes(path)


# Runs p_start and waits until the editor has imported every one of p_paths; the watchdog bounds the wait.
func _import(p_paths: Array, p_start: Callable) -> void:
	_reimported.clear()
	p_start.call()
	while p_paths.any(func(path: String) -> bool: return path not in _reimported):
		await _wait(1)
	while EditorInterface.get_resource_filesystem().is_scanning():
		await _wait(1)
	await _wait(5)


func _store(path: String, bytes: PackedByteArray) -> void:
	var file := FileAccess.open(path, FileAccess.WRITE)
	file.store_buffer(bytes)
	file.close()


func _asset(changed_by: String) -> GaussianSplatAsset:
	var asset := GaussianSplatAsset.new()
	asset.set("import/metadata", {"changed_by": changed_by})
	return asset


func _changed_by(asset: Resource) -> String:
	return "" if asset == null else str(asset.get("import/metadata").get("changed_by", ""))


# Another program writes p_bytes, and the editor looks at its files again, as it does when its window gets the focus back.
func _change_on_disk(path: String, bytes: PackedByteArray) -> void:
	OS.delay_msec(1100) # the file system compares whole seconds
	_store(path, bytes)
	_reloaded.clear()
	var file_system := EditorInterface.get_resource_filesystem()
	file_system.scan_sources()
	while path not in _reloaded or file_system.is_scanning():
		await _wait(1)
	await _wait(5)


# The user changes an asset that is not imported, then its file changes on disk. If the new file loads, it replaces the change.
# If not, nothing was reloaded, and the next scene save has to write what the user changed.
func _own_files() -> void:
	for path in OWN:
		_check(ResourceSaver.save(_asset("nobody"), path) == OK, "%s is saved" % path)
		EditorInterface.get_resource_filesystem().update_file(path)
		var asset: GaussianSplatAsset = load(path)
		var temporary := "user://from_another_tool." + path.get_extension()
		ResourceSaver.save(_asset("another tool"), temporary)
		var valid := _read(temporary)
		DirAccess.remove_absolute(temporary)

		asset.set("import/metadata", {"changed_by": "the user"})
		await _change_on_disk(path, valid)
		_check(_changed_by(asset) == "another tool", "%s: a file that loads replaces the change (%s)" % [path, _changed_by(asset)])
		var stamp := FileAccess.get_modified_time(path)
		OS.delay_msec(1100)
		EditorInterface.save_scene()
		await _wait(5)
		_check(FileAccess.get_modified_time(path) == stamp and _read(path) == valid, "%s: the scene save does not write an asset that was only reloaded" % path)

		asset.set("import/metadata", {"changed_by": "the user"})
		await _change_on_disk(path, "not a resource".to_utf8_buffer())
		_check(_changed_by(asset) == "the user", "%s: a file that does not load leaves the change in memory (%s)" % [path, _changed_by(asset)])
		EditorInterface.save_scene()
		await _wait(5)
		var saved := _changed_by(ResourceLoader.load(path, "", ResourceLoader.CACHE_MODE_IGNORE))
		_check(saved == "the user", "%s: the scene save writes the user's change after a reload that failed (%s, %d bytes)" % [path, saved, _read(path).size()])


# Presses a button of the question. It blocks the save that opened it, and the editor's frames go on meanwhile.
func _answer_questions() -> void:
	while true:
		await get_tree().process_frame
		var question := EditorInterface.get_base_control().find_child("GaussianWorldFileQuestion", true, false) as ConfirmationDialog
		if question == null or not question.visible:
			continue
		_questions += 1
		if _press == "yes":
			question.get_ok_button().pressed.emit()
		else:
			question.get_cancel_button().pressed.emit()


# Splat worlds without a file in a scene that the user saves: asked, refused, saved as files, and all scenes at once.
func _embedded_worlds() -> void:
	const LOST := "was saved without splats"
	var lost := func() -> int: return Array(_errors.take()).filter(func(line: String) -> bool: return line.contains(LOST)).size()
	var scenes: Array[Node] = []
	for scene_name in ["alpha", "beta"]:
		var root := Node3D.new()
		root.name = scene_name
		var packed := PackedScene.new()
		packed.pack(root)
		root.free()
		ResourceSaver.save(packed, "res://%s.tscn" % scene_name)
		EditorInterface.open_scene_from_path("res://%s.tscn" % scene_name)
		await _wait(10)
		root = EditorInterface.get_edited_scene_root()
		var node := GaussianSplatWorld3D.new()
		node.name = "Fresh"
		node.world = _world(41, false)
		root.add_child(node)
		node.owner = root
		scenes.append(root)
	var world: GaussianSplatWorld = scenes[1].get_node("Fresh").world

	_errors.take()
	EditorInterface.save_scene()
	await _wait(3)
	_check(lost.call() == 1 and _questions == 0 and world.resource_path.contains("::"), "a headless editor does not ask, it reports the loss once")

	EditorInterface.get_base_control().set_meta("gs_ask_in_headless", true)
	var by_script := PackedScene.new()
	by_script.pack(scenes[1])
	_check(ResourceSaver.save(by_script, "res://by_script.tscn") == OK and lost.call() == 1 and _questions == 0, "a script that saves a scene gets the message and no question")

	_press = "no"
	EditorInterface.save_scene()
	await _wait(3)
	_check(lost.call() == 1 and _questions == 1 and not FileAccess.file_exists("res://beta_Fresh.gsplatworld"), "refused: asked once (%d), reported, no file" % _questions)
	for i in range(3):
		EditorInterface.save_scene()
		await _wait(3)
	_check(lost.call() == 3 and _questions == 1, "refused: later saves report and do not ask again (%d)" % _questions)

	world.set_metadata({"changed": true})
	_press = "yes"
	_questions = 0
	for scene_name in ["alpha", "beta"]:
		EditorInterface.open_scene_from_path("res://%s.tscn" % scene_name)
		await _wait(5)
		EditorInterface.mark_scene_as_unsaved()
	EditorInterface.save_all_scenes()
	_check(_questions == 1, "saving all scenes asks once for both (%d)" % _questions)
	_check(lost.call() == 0, "nothing is lost after the worlds got files")
	await _wait(60)
	for scene_name in ["alpha", "beta"]:
		var file := "res://%s_Fresh.gsplatworld" % scene_name
		var again := (ResourceLoader.load("res://%s.tscn" % scene_name, "", ResourceLoader.CACHE_MODE_IGNORE) as PackedScene).instantiate()
		var loaded: GaussianSplatWorld = again.get_node("Fresh").world
		_check(loaded.resource_path == file and loaded.get_splat_count() == 400, "%s refers to %s with %d splats" % [scene_name, loaded.resource_path, loaded.get_splat_count()])
		again.free()
	EditorInterface.mark_scene_as_unsaved()
	EditorInterface.save_scene()
	await _wait(3)
	_check(lost.call() == 0 and _questions == 1, "the next save neither asks nor reports")
	EditorInterface.get_base_control().remove_meta("gs_ask_in_headless")
	EditorInterface.open_scene_from_path("res://level.tscn")
	await _wait(5)


func _write(path: String, bytes: PackedByteArray) -> void:
	_store(path, bytes)
	_bytes[path] = bytes


# Saves the scene and compares every source file. `refused`: the paths whose change the user must be told about.
func _save(what: String, refused: Array = []) -> void:
	_errors.take()
	EditorInterface.save_scene()
	await _wait(5)
	var said := _errors.take()
	for path in _bytes:
		var now := _read(path)
		_check(now == _bytes[path], "%s: %s is byte-identical after the scene save (%d bytes before, %d after)" % [what, FILES.get(path, path), _bytes[path].size(), now.size()])
		if now != _bytes[path]: # Put it back, so that each step is judged on its own.
			_store(path, _bytes[path])
		var told := 0
		for line in said:
			if line.contains(REFUSAL) and line.contains(path):
				told += 1
		var expected := 1 if path in refused else 0
		_check(told == expected, "%s: %s: %d message(s) that a change cannot be saved, expected %d" % [what, FILES.get(path, path), told, expected])


func _write_sources() -> void:
	_world(1, false).save_to_file("res://plain_to_v4.gsplatworld")
	_world(2, true).save_hlod_paged("res://v4_to_v4.gsplatworld")
	_world(3, false).save_to_file("res://streamable.gsplatworld")
	_world(4, false).save_to_file("res://in_memory.gsplatworld")
	_data(5).save_to_file("res://cloud.ply")
	_write_spz("res://cloud.spz", 100)


func _run() -> void:
	await _wait(20)
	var file_system := EditorInterface.get_resource_filesystem()
	while file_system.is_scanning():
		await _wait(1)
	_write_sources()
	await _import(FILES.keys(), file_system.scan)
	for path in FORMATS:
		var config := ConfigFile.new()
		config.load(path + ".import")
		_check(config.has_section_key("params", FORMAT_OPTION), "%s has the import option %s" % [path, FORMAT_OPTION])
		config.set_value("params", FORMAT_OPTION, FORMATS[path])
		config.save(path + ".import")
		await _import([path], file_system.reimport_files.bind(PackedStringArray([path])))

	var root := Node3D.new()
	root.name = "Level"
	for path in FILES:
		var resource: Resource = load(path)
		_check(resource != null and FileAccess.file_exists(path + ".import"), "%s is imported" % FILES[path])
		if resource == null:
			continue
		var node: Node3D
		if resource is GaussianSplatWorld:
			node = GaussianSplatWorld3D.new()
			node.world = resource
		else:
			node = GaussianSplatNode3D.new()
			node.splat_asset = resource
		node.name = path.get_file().get_basename() + "_" + path.get_extension()
		root.add_child(node)
		node.owner = root
	var packed := PackedScene.new()
	packed.pack(root)
	ResourceSaver.save(packed, "res://level.tscn")
	root.free()
	EditorInterface.open_scene_from_path("res://level.tscn")
	await _wait(20)
	_check(EditorInterface.get_edited_scene_root() != null and EditorInterface.get_edited_scene_root().get_child_count() == FILES.size(), "the scene shows every kind")
	var memory: GaussianSplatWorld = load("res://in_memory.gsplatworld")
	_check(memory.materialize_resident_gaussian_data() == OK and memory.has_resident_gaussian_data(), "one world is in memory")
	_check(load("res://plain_to_v4.gsplatworld").has_hlod_paged_source() and load("res://v4_to_v4.gsplatworld").has_hlod_paged_source(), "two worlds are paged")
	_check(load("res://streamable.gsplatworld").has_chunk_payload_source(), "one world is streamed from its file")
	for path in FILES:
		_bytes[path] = _read(path)
	# Loading a payload into memory by a script counts as a change of that world, so its message is expected here.
	await _save("the first save", ["res://in_memory.gsplatworld"])
	await _save("no change")

	await _import(FILES.keys(), file_system.reimport_files.bind(PackedStringArray(FILES.keys())))
	await _save("after a reimport")

	for path in FILES:
		ResourceLoader.load(path, "", ResourceLoader.CACHE_MODE_REPLACE)
	await _save("after a reload")

	# What a user does: export the world again from another tool while the scene is open.
	OS.delay_msec(1100) # the file system compares whole seconds
	_world(11, false).save_to_file("res://plain_to_v4.gsplatworld")
	_world(13, false).save_to_file("res://streamable.gsplatworld")
	_data(15).save_to_file("res://cloud.ply")
	var exported := ["res://plain_to_v4.gsplatworld", "res://streamable.gsplatworld", "res://cloud.ply"]
	for path in exported:
		_check(_read(path) != _bytes[path], "%s was exported again" % FILES[path])
		_bytes[path] = _read(path)
	await _import(exported, file_system.scan)
	await _save("after the source changed on disk")

	# A file that was loaded before its first import, as a tool script that writes a world and shows it does.
	var late := "res://late.gsplatworld"
	_world(21, true).save_hlod_paged(late)
	var first := EditorInterface.get_edited_scene_root().get_child(0)
	var shown: GaussianSplatWorld = first.world
	first.world = ResourceLoader.load(late, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_REPLACE)
	_bytes[late] = _read(late)
	await _import([late], file_system.scan)
	_check(FileAccess.file_exists(late + ".import"), "the late file is imported")
	await _save("loaded before its first import")
	first.world = shown

	# Real changes: the file stays, and the user is told once per change.
	for path in FILES:
		var resource: Resource = load(path)
		if resource is GaussianSplatWorld:
			resource.metadata = {"changed_by": "a script"}
		else:
			resource.set("import/metadata", {"changed_by": "a script"})
	await _save("after a script set a property", FILES.keys())
	await _save("the next save")
	var worlds: Array = FILES.keys().filter(func(path: String) -> bool: return path.ends_with(".gsplatworld"))
	for path in worlds:
		load(path).set_metadata({"changed_by": "a script again"})
	await _save("after a script called a setter", worlds)

	# A reimport that fails reloads nothing, so a change made before it is still there and still reported.
	var broken := "res://plain_to_v4.gsplatworld"
	var intact: PackedByteArray = _bytes[broken]
	load(broken).metadata = {"changed_by": "a script before a failed reimport"}
	_write(broken, "not a world".to_utf8_buffer())
	await _import([broken], file_system.reimport_files.bind(PackedStringArray([broken])))
	_check(load(broken).metadata.has("changed_by"), "a failed reimport leaves the loaded world as it was")
	await _save("after a failed reimport", [broken])
	_write(broken, intact)
	await _import([broken], file_system.reimport_files.bind(PackedStringArray([broken])))
	await _save("after the reimport works again")
	await _own_files()
	await _embedded_worlds()

	for path in FILES:
		var error := ResourceSaver.save(load(path), path)
		_check(error != OK and _read(path) == _bytes[path], "ResourceSaver.save() over the source of %s is refused (error %d)" % [FILES[path], error])

	# Not refused: a world that was built, not imported. scripts/bake_gsplatworld.gd bakes over its last output like this.
	var rebuilt := ResourceSaver.save(_world(31, false), "res://plain_to_v4.gsplatworld")
	_check(rebuilt == OK and _read("res://plain_to_v4.gsplatworld") != _bytes["res://plain_to_v4.gsplatworld"], "a newly built world replaces a source file on purpose (error %d)" % rebuilt)
	# A paged world has no splats in memory to save. That is an error, and no file with an empty world.
	var copy := ResourceSaver.save(load("res://v4_to_v4.gsplatworld"), "res://copy_of_paged.gsplatworld")
	_check(copy != OK and not FileAccess.file_exists("res://copy_of_paged.gsplatworld"), "saving a paged world elsewhere fails without writing an empty one (error %d)" % copy)

	print("%s done %d" % [MARK, _checks])
	get_tree().quit(0)
