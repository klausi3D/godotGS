@tool
extends EditorPlugin

# The editor half of tests/runtime/test_world_upgrade.gd. One editor start is one step, named by the command line:
#   -- make   write the worlds, let this editor import them and save a scene with all of them. Only capture_world_upgrade.py
#             runs this, with an editor of an old importer version.
#   -- open   only open the project and that scene, as a user does
# Then it prints one line of JSON with what a user of the project has now, and the editor quits.

const MARK := "[WORLD_UPGRADE]"
const SCENE := "res://level.tscn"
const WATCHDOG_SEC := 120.0
const SPLATS := 300
const RADIUS := 0.5
const COLORS := {"plain.gsplatworld": 2, "islands.gsplatworld": 0, "not_finite.gsplatworld": 1}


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


# A ball of one colour.
func _write_world(path: String, color: int) -> void:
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
		scales.append(Vector3.ONE * RADIUS * 0.15)
		rotations.append(Quaternion())
		opacities.append(0.98)
		for channel in range(3):
			sh.append(1.4 if channel == color else -1.4)
	if path.contains("not_finite"):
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
	if path.contains("islands"):
		var ids: Array[int] = []
		ids.resize(SPLATS)
		ids[7] = 1
		world.metadata = {"gs_ply_semantics": {"fields": 4, "island_ids": ids}}
	world.save_to_file(path)


func _make_project() -> void:
	for name in COLORS:
		_write_world("res://" + name, COLORS[name])
	EditorInterface.get_resource_filesystem().scan()
	await _settled()
	var root := Node3D.new()
	root.name = "Level"
	for path in _worlds():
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
	if "make" in OS.get_cmdline_user_args():
		await _make_project()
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
