@tool
extends EditorPlugin

# The editor half of tests/runtime/test_world_upgrade.gd. One editor start is one step, named by the command line:
#   -- old    import every world in the old format and save a scene with all of them
#   -- open   only open the project and that scene, as a user does
# Then it prints one line of JSON with what a user of the project has now, and the editor quits.

const MARK := "[WORLD_UPGRADE]"
const FORMAT_OPTION := "hlod/world_format"
const SCENE := "res://level.tscn"
const WATCHDOG_SEC := 120.0


func _enter_tree() -> void:
	get_tree().create_timer(WATCHDOG_SEC).timeout.connect(func() -> void: get_tree().quit(1))
	_run.call_deferred()


func _settled() -> void:
	var file_system := EditorInterface.get_resource_filesystem()
	for i in range(20):
		await get_tree().process_frame
	while file_system.is_scanning() or file_system.is_importing():
		await get_tree().process_frame
	for i in range(5):
		await get_tree().process_frame


func _worlds() -> PackedStringArray:
	var worlds: PackedStringArray = []
	for name in DirAccess.get_files_at("res://"):
		if name.get_extension() == "gsplatworld":
			worlds.append("res://" + name)
	return worlds


func _import_in_old_format() -> void:
	var worlds := _worlds()
	for path in worlds:
		var config := ConfigFile.new()
		config.load(path + ".import")
		config.set_value("params", FORMAT_OPTION, 0) # Streamable Copy
		config.save(path + ".import")
	EditorInterface.get_resource_filesystem().reimport_files(worlds)
	await _settled()
	var root := Node3D.new()
	root.name = "Level"
	for path in worlds:
		var node := GaussianSplatWorld3D.new()
		node.name = path.get_file().get_basename()
		node.world = load(path)
		root.add_child(node)
		node.owner = root
	var packed := PackedScene.new()
	packed.pack(root)
	ResourceSaver.save(packed, SCENE)
	root.free()


func _run() -> void:
	await _settled()
	if "old" in OS.get_cmdline_user_args():
		await _import_in_old_format()
	EditorInterface.open_scene_from_path(SCENE)
	await _settled()
	var root := EditorInterface.get_edited_scene_root()
	var facts := {}
	for path in _worlds():
		var node: GaussianSplatWorld3D = root.get_node_or_null(path.get_file().get_basename()) if root != null else null
		var world: GaussianSplatWorld = node.world if node != null else null
		facts[path.get_file()] = {
			"in_scene": world != null and world.resource_path == path,
			"splats": world.get_splat_count() if world != null else -1,
			"paged": world != null and world.has_hlod_paged_source(),
		}
	print("%s %s" % [MARK, JSON.stringify(facts)])
	get_tree().quit(0)
