@tool
extends EditorPlugin

# The editor half of tests/runtime/test_imported_source_overwrite.gd. A scene shows one splat resource of every imported
# kind; the plugin reimports, reloads, edits and saves the way a user or a tool script does and compares the bytes of the
# source files after every scene save. It prints one line per check and a last line with their number.

const MARK := "[SOURCE_GUARD]"
const REFUSAL := "is imported from this file"
const REFUSED := "res://refused.gsplatworld"
const WATCHDOG_SEC := 200.0

# res:// path -> what it stands for.
const FILES := {
	"res://plain_to_v4.gsplatworld": "world, plain source, imported as V4 (the default)",
	"res://v4_to_v4.gsplatworld": "world, V4 source, imported as V4",
	"res://refused.gsplatworld": "world whose import fails",
	"res://cloud.ply": "PLY asset",
	"res://cloud.spz": "SPZ asset",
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


func _enter_tree() -> void:
	OS.add_logger(_errors)
	EditorInterface.get_resource_filesystem().resources_reimported.connect(func(paths: PackedStringArray) -> void: _reimported.append_array(paths))
	EditorInterface.get_resource_filesystem().resources_reload.connect(func(paths: PackedStringArray) -> void: _reloaded.append_array(paths))
	get_tree().create_timer(WATCHDOG_SEC).timeout.connect(func() -> void:
		print("%s FAIL the editor scenario did not finish within %d s" % [MARK, int(WATCHDOG_SEC)])
		get_tree().quit(1))
	_run.call_deferred()


func _exit_tree() -> void:
	OS.remove_logger(_errors)


func _check(ok: bool, what: String) -> void:
	_checks += 1
	print("%s %s %s" % [MARK, "ok" if ok else "FAIL", what])


func _wait(frames: int) -> void:
	for i in range(frames):
		await get_tree().process_frame


# With a splat too far away for a tree no package can be made of the data.
func _data(seed_value: int, too_far := false) -> GaussianData:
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
	if too_far:
		p[0] = Vector3(1e30, 0, 0)
	data.set_positions(p)
	data.set_scales(s)
	data.set_rotations(r)
	data.set_opacities(o)
	data.set_spherical_harmonics(sh)
	return data


func _world(seed_value: int, tree: bool, too_far := false) -> GaussianSplatWorld:
	var world := GaussianSplatWorld.new()
	world.gaussian_data = _data(seed_value, too_far)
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


# The empty world of a failed import: nothing writes it, and the repaired source shows in the open scene without another step.
func _repair() -> void:
	var node: GaussianSplatWorld3D = EditorInterface.get_edited_scene_root().get_node("refused_gsplatworld")
	var world := node.world
	_check(world.get_splat_count() == 0 and world.metadata.has("gs_import_failure"), "the node shows the empty world")
	for target in [REFUSED, "res://copy_of_refused.gsplatworld"]:
		var before := _read(target) if FileAccess.file_exists(target) else PackedByteArray()
		_check(world.save_to_file(target) != OK and world.save_hlod_paged(target) != OK and ResourceSaver.save(world, target) != OK, "the empty world is not written to %s" % target)
		_check((_read(target) if FileAccess.file_exists(target) else PackedByteArray()) == before, "%s is as before" % target)
	for target in ["res://copy_of_refused.tres", "res://copy_of_refused.res"]:
		_check(ResourceSaver.save(world, target) != OK and not FileAccess.file_exists(target), "the empty world is not written to %s" % target)

	var scene := _read("res://level.tscn")
	var broken: PackedByteArray = _bytes[REFUSED]
	OS.delay_msec(1100) # the file system compares whole seconds
	_world(14, false).save_to_file(REFUSED)
	_bytes[REFUSED] = _read(REFUSED)
	await _import([REFUSED], EditorInterface.get_resource_filesystem().scan)
	_check(node.world == world and world.get_splat_count() == 400 and world.has_hlod_paged_source(), "the repaired world is in the open scene (%d splats)" % world.get_splat_count())
	_check(_read("res://level.tscn") == scene, "the scene file is untouched")
	await _save("after the repair")
	OS.delay_msec(1100)
	_write(REFUSED, broken)
	await _import([REFUSED], EditorInterface.get_resource_filesystem().scan)
	_check(world.get_splat_count() == 0, "the world is empty again")


# A splat world without a file in a scene: every save reports the loss, and one click in the inspector ends it.
func _embedded_worlds() -> void:
	const LOST := "was saved without splats"
	var lost := func() -> int: return Array(_errors.take()).filter(func(line: String) -> bool: return line.contains(LOST)).size()
	var root := Node3D.new()
	root.name = "Harbour"
	var empty := PackedScene.new()
	empty.pack(root)
	root.free()
	ResourceSaver.save(empty, "res://harbour.tscn")
	EditorInterface.open_scene_from_path("res://harbour.tscn")
	await _wait(10)
	root = EditorInterface.get_edited_scene_root()
	var world := _world(41, false)
	for node_name in ["Quay", "Mirror"]:
		var node := GaussianSplatWorld3D.new()
		node.name = node_name
		node.world = world
		root.add_child(node)
		node.owner = root
	var quay: GaussianSplatWorld3D = root.get_node("Quay")
	var mirror: GaussianSplatWorld3D = root.get_node("Mirror")

	_errors.take()
	for what in ["save_scene()", "a second time"]:
		EditorInterface.save_scene()
		await _wait(3)
		_check(lost.call() == 1 and quay.world == world, "%s reports the loss once and leaves the world in memory" % what)
	var by_script := PackedScene.new()
	by_script.pack(root)
	_check(ResourceSaver.save(by_script, "res://by_script.tscn") == OK and lost.call() == 1, "a script that saves a scene gets the same report")

	world.set_meta("author", "the user")
	_check(await _press_save_as_file(quay), "the inspector of the node has the button")
	var file := "res://harbour_Quay.gsplatworld"
	_check(quay.world.resource_path == file and mirror.world == quay.world and quay.world.get_splat_count() == 400, "both nodes with the world use %s (%s)" % [file, quay.world.resource_path])
	_check(FileAccess.file_exists(file + ".import"), "the file is imported")
	_check(Array(_errors.take()).any(func(line: String) -> bool: return line.contains("does not store") and line.contains("metadata")), "the user is told that the file does not store the resource's metadata")
	_check(not await _press_save_as_file(quay), "a world with a file has no button")
	var history := get_undo_redo().get_history_undo_redo(get_undo_redo().get_object_history_id(quay))
	history.undo()
	_check(quay.world == world and mirror.world == world, "undo brings the world without a file back")
	history.redo()
	_check(quay.world.resource_path == file and mirror.world == quay.world, "redo uses the file again")

	var bytes := _read(file)
	var stamp := FileAccess.get_modified_time(file)
	OS.delay_msec(1100)
	_errors.take()
	EditorInterface.save_scene()
	await _wait(5)
	var said := _errors.take()
	_check(Array(said).all(func(line: String) -> bool: return not line.contains(LOST) and not line.contains(REFUSAL)), "the next save has nothing to report (%s)" % [said])
	_check(_read(file) == bytes and FileAccess.get_modified_time(file) == stamp, "the next save does not write the world again")
	var again := (ResourceLoader.load("res://harbour.tscn", "", ResourceLoader.CACHE_MODE_IGNORE) as PackedScene).instantiate()
	for node_name in ["Quay", "Mirror"]:
		var loaded: GaussianSplatWorld = again.get_node(node_name).world
		_check(loaded.resource_path == file and loaded.get_splat_count() == 400, "%s in the saved scene has %d splats from %s" % [node_name, loaded.get_splat_count(), loaded.resource_path])
	again.free()
	EditorInterface.open_scene_from_path("res://level.tscn")
	await _wait(5)


func _press_save_as_file(node: Node) -> bool:
	EditorInterface.edit_node(node)
	await _wait(10)
	for button in EditorInterface.get_inspector().find_children("*", "Button", true, false):
		if button.text == "Save World as File":
			button.pressed.emit()
			await _wait(10)
			return true
	return false


# #1857: emit through the actual EditorProperty so EditorInspector creates the undo action and calls the module's hook.
func _edit_region(inspector: EditorInspector, node: Node, field: StringName, owned: bool) -> bool:
	for control in inspector.find_children("*", "EditorProperty", true, false):
		var prop := control as EditorProperty
		if prop.get_edited_object() != node or prop.get_edited_property() != field:
			continue
		if node.property_can_revert(field) != owned or node.get(field) != Color.RED:
			return false
		prop.emit_changed(field, Color.BLUE)
		var manager := get_undo_redo()
		var history := manager.get_history_undo_redo(manager.get_object_history_id(node))
		if not history or node.get(field) != Color.BLUE or not node.property_can_revert(field):
			return false
		if not history.undo() or node.get(field) != Color.RED or node.property_can_revert(field) != owned:
			return false
		if not history.redo() or node.get(field) != Color.BLUE or not node.property_can_revert(field):
			return false
		return history.undo() and node.get(field) == Color.RED and node.property_can_revert(field) == owned
	return false


func _region_undo(node: Node) -> void:
	var manifest := {"regions": [{"id": 1, "name": "red"}, {"id": 2, "name": "green"}, {"id": 3, "name": "blue"}]}
	if node is GaussianSplatNode3D:
		var asset := GaussianSplatAsset.new()
		asset.set_import_metadata(manifest)
		node.splat_asset = asset
	else:
		var world := GaussianSplatWorld.new()
		world.metadata = manifest
		node.set("world", world)
	node.name = "Sample"
	node.set("tint", Color.RED)
	node.set("regions/blue/opacity", 0.25) # A sibling override must survive.
	node.set("regions/green/tint", Color.RED) # Explicit, even though it matches the node.
	var inspector := EditorInspector.new()
	add_child(inspector)
	inspector.edit(node)
	var kind := node.get_class()
	_check(_edit_region(inspector, node, "regions/red/tint", false), kind + " undo restores inheritance")
	_check(_edit_region(inspector, node, "regions/blue/tint", false), kind + " undo keeps a sibling override")
	_check(_edit_region(inspector, node, "regions/green/tint", true), kind + " undo keeps an explicit equal colour")
	inspector.edit(null)
	inspector.free()
	node.set("tint", Color.YELLOW)
	var scene := PackedScene.new()
	var path := "res://region_%s.tscn" % kind
	var saved := scene.pack(node) == OK and ResourceSaver.save(scene, path) == OK
	node.free()
	var loaded: PackedScene = ResourceLoader.load(path, "PackedScene", ResourceLoader.CACHE_MODE_IGNORE) if saved else null
	var copy: Node = loaded.instantiate() if loaded else null
	_check(copy != null and copy.get("regions/red/tint") == Color.YELLOW and not copy.property_can_revert("regions/red/tint")
			and copy.get("regions/blue/tint") == Color.YELLOW and copy.get("regions/blue/opacity") == 0.25
			and copy.get("regions/green/tint") == Color.RED
			and copy.property_can_revert("regions/green/tint"), "region undo round trip " + kind)
	if copy:
		copy.free()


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
	_world(3, false, true).save_to_file("res://refused.gsplatworld")
	_data(5).save_to_file("res://cloud.ply")
	_write_spz("res://cloud.spz", 100)


func _run() -> void:
	await _wait(20)
	var file_system := EditorInterface.get_resource_filesystem()
	while file_system.is_scanning():
		await _wait(1)
	_write_sources()
	await _import(FILES.keys(), file_system.scan)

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
	_check(load("res://plain_to_v4.gsplatworld").has_hlod_paged_source() and load("res://v4_to_v4.gsplatworld").has_hlod_paged_source(), "two worlds are paged")
	_check(load(REFUSED).get_splat_count() == 0 and load(REFUSED).metadata.has("gs_import_failure"), "one world is empty and says why")
	for path in FILES:
		_bytes[path] = _read(path)
	await _save("the first save")
	await _save("no change")

	await _import(FILES.keys(), file_system.reimport_files.bind(PackedStringArray(FILES.keys())))
	await _save("after a reimport")

	for path in FILES:
		ResourceLoader.load(path, "", ResourceLoader.CACHE_MODE_REPLACE)
	await _save("after a reload")

	# What a user does: export the world again from another tool while the scene is open.
	OS.delay_msec(1100) # the file system compares whole seconds
	_world(11, false).save_to_file("res://plain_to_v4.gsplatworld")
	_world(13, false, true).save_to_file(REFUSED)
	_data(15).save_to_file("res://cloud.ply")
	var exported := ["res://plain_to_v4.gsplatworld", REFUSED, "res://cloud.ply"]
	for path in exported:
		_check(_read(path) != _bytes[path], "%s was exported again" % FILES[path])
		_bytes[path] = _read(path)
	await _import(exported, file_system.scan)
	await _save("after the source changed on disk")

	await _repair()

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

	# The large files are not there yet, only their Git LFS pointers. The open scene keeps its world, and the real file brings it back.
	var broken := "res://plain_to_v4.gsplatworld"
	var intact: PackedByteArray = _bytes[broken]
	var in_scene: GaussianSplatWorld = EditorInterface.get_edited_scene_root().get_node("plain_to_v4_gsplatworld").world
	_write(broken, "version https://git-lfs.github.com/spec/v1\noid sha256:0\nsize 1\n".to_utf8_buffer())
	await _import([broken], file_system.reimport_files.bind(PackedStringArray([broken])))
	_check(in_scene.get_splat_count() == 0 and "LFS" in str(in_scene.metadata.get("gs_import_failure", {})), "a Git LFS pointer gives an empty world that says so")
	await _save("while the source is a Git LFS pointer")
	_write(broken, intact)
	await _import([broken], file_system.reimport_files.bind(PackedStringArray([broken])))
	_check(in_scene.get_splat_count() == 400 and load(broken) == in_scene, "the fetched file brings the world back")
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

	_region_undo(GaussianSplatNode3D.new())
	_region_undo(GaussianSplatWorld3D.new())
	print("%s done %d" % [MARK, _checks])
	get_tree().quit(0)
