extends SceneTree

# Takes the pictures of GS-ROOM-1 and measures its level changes and frame times. It judges nothing: gs_room_1.py reads
# the pictures and record.json. Every reference picture is made in the same run by Godot itself: the same view with an
# ordinary mesh in the place of the splats, without the thing under test, or with the lamps gone.
#
# Run by gs_room_1.py with --plan <json>: out, worlds, shell (the room without its scan or plant), check (false: only the
# fixed pictures), changes, frames, walk_size.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const Room := preload("res://room.gd")
const SETTLE_MSEC := 300 # The picture must stand still for this long and for SETTLE_FRAMES frames.
const SETTLE_FRAMES := 5
const DEADLINE_MSEC := 180_000 # For one picture. Then the run fails; it never judges a picture that still moves.
const SMOOTH_FRAMES := 30 # Left out at the start of the walk.
const MIB := 1048576.0

var _plan := {}
var _record := {"schema": "gs-room-1/record/v1", "complete": false, "problem": "", "regions": {}, "worst_wait_msec": 0}
var _room: Room
var _mesh: Node3D # Stand-ins for the splats, for the reference pictures.


func _init() -> void:
	call_deferred("_run")


func _write() -> void:
	var file := FileAccess.open(_plan["out"].path_join("record.json"), FileAccess.WRITE)
	file.store_string(JSON.stringify(_record, "  "))


func _stop(problem: String) -> void:
	if _record["problem"].is_empty():
		_record["problem"] = problem
	push_error("GS-ROOM-1: " + problem)


func _run() -> void:
	var args := OS.get_cmdline_user_args()
	_plan = JSON.parse_string(FileAccess.get_file_as_string(args[args.find("--plan") + 1]))
	for folder in ["pictures", "references"]:
		DirAccess.make_dir_recursive_absolute(_plan["out"].path_join(folder))
	_record["adapter"] = RenderingServer.get_video_adapter_name()
	_record["render_thread"] = GsRuntimeReport.has_render_thread()
	_record["commit"] = Engine.get_version_info()["hash"]
	_room = load("res://room.tscn").instantiate()
	_room.playing = false
	_room.files = PackedStringArray(_plan["worlds"])
	get_root().add_child(_room)
	_record["size"] = [get_root().size.x, get_root().size.y]
	if _room.problem.is_empty():
		_mesh = Node3D.new()
		_mesh.visible = false
		_room.add_child(_mesh)
		if _plan.get("shadow_poses", false):
			await _shadow_poses()
		else:
			await _pictures()
			if _plan["check"] and _record["problem"].is_empty():
				await _references()
			if _plan["check"] and _record["problem"].is_empty():
				await _walk()
			if _record["problem"].is_empty():
				await _level_changes()
	_stop_if(not _room.problem.is_empty(), _room.problem)
	_record["complete"] = _record["problem"].is_empty()
	_write()
	quit(0 if _record["complete"] else 1)


func _stop_if(condition: bool, problem: String) -> void:
	if condition:
		_stop(problem)


# ---- Taking a picture ----


func _look(at: Vector3, yaw_degrees := 0.0, pitch_degrees := 0.0) -> void:
	_room.camera.position = at
	_room.camera.rotation_degrees = Vector3(pitch_degrees, yaw_degrees, 0.0)


func _lamps(energies: Array) -> void:
	for i in 2:
		_room.dim(i, energies[i])


func _hide_lamps(yes: bool) -> void:
	for lamp in _room.lamps:
		lamp.visible = not yes


func _drawn_splats() -> int:
	var renderer: Object = _room.world.get_renderer()
	return 0 if renderer == null else int(renderer.get_render_stats().get("world_drawn_splats", 0))


# The picture once it stands still. Splats stream in over several frames, so a fixed number of frames would be a guess.
func _picture() -> Image:
	var started := Time.get_ticks_msec()
	while _room.world.visible and _drawn_splats() == 0:
		await GsRuntimeReport.frame_drawn()
		if Time.get_ticks_msec() - started > DEADLINE_MSEC:
			_stop("no splats were drawn in %d s" % (DEADLINE_MSEC / 1000))
			break
	var last := PackedByteArray()
	var image: Image
	var equal := 0
	var since := 0
	await GsRuntimeReport.frame_drawn()
	while true:
		await GsRuntimeReport.frame_drawn()
		image = get_root().get_texture().get_image()
		image.convert(Image.FORMAT_RGB8)
		var bytes := image.get_data()
		if bytes != last:
			equal = 0
			since = Time.get_ticks_msec()
		equal += 1
		last = bytes
		var now := Time.get_ticks_msec()
		if now - started > DEADLINE_MSEC:
			_stop("a picture did not stand still in %d s" % (DEADLINE_MSEC / 1000))
			break
		if equal >= SETTLE_FRAMES and now - since >= SETTLE_MSEC:
			_record["worst_wait_msec"] = maxi(_record["worst_wait_msec"], now - started)
			break
	return image


func _save(folder: String, name: String) -> Image:
	if not _record["problem"].is_empty():
		return null
	var image := await _picture()
	image.save_png(_plan["out"].path_join(folder).path_join(name + ".png"))
	print("GS-ROOM-1: ", folder, "/", name)
	return image


# The part of the picture that a rectangle facing the camera covers, `inset` metres smaller on every side.
func _region(name: String, area: Rect2, z: float, inset: float) -> void:
	var inner := area.grow(-inset)
	var a := _room.camera.unproject_position(Vector3(inner.position.x, inner.end.y, z))
	var b := _room.camera.unproject_position(Vector3(inner.end.x, inner.position.y, z))
	var view := Rect2(Vector2.ZERO, Vector2(get_root().size))
	var on_screen := Rect2(a, b - a).intersection(view)
	_record["regions"][name] = [int(on_screen.position.x), int(on_screen.position.y), int(on_screen.end.x), int(on_screen.end.y)]


# ---- The views ----


func _hide_extras() -> void:
	_room.window.visible = false
	_room.pane.visible = false
	_room.particles.visible = false


func _show_all() -> void:
	_room.world.visible = true
	_mesh.visible = false
	_room.window.visible = true
	_room.pane.visible = true
	_room.particles.visible = true
	_room.character.visible = true
	_room.pose(2.2, 0.0, 0.6)
	_lamps([1.0, 1.0])
	_hide_lamps(false)
	_room.environment.background_color = Color(0.55, 0.65, 0.8)


func _overview() -> void:
	_look(Vector3(-0.4, 1.6, 3.6), -4.0, -8.0)


func _at_window() -> void:
	_look(Vector3(-0.6, 1.2, 2.1))


func _at_curtain() -> void:
	_look(Vector3(1.9, 1.15, 3.5))


func _at_wall(distance: float) -> void:
	_look(Vector3(-Room.HALF[0].x - 0.25 + distance, 1.4, 2.9), 90.0)


const POSES := {"front": [1.9, 0.0], "inside": [1.0, 90.0], "behind": [0.2, 0.0]}


# What a person sees on a walk: these pictures are for people and for `compare`, and the checks use them too.
func _pictures() -> void:
	_show_all()
	_overview()
	await _save("pictures", "room")
	_lamps([0.1, 0.1])
	await _save("pictures", "lamps_dimmed")
	_lamps([0.0, 0.0])
	await _save("pictures", "lamps_off")
	_at_wall(0.3)
	await _save("pictures", "wall_close")
	_lamps([1.0, 1.0])
	_room.character.visible = false
	_hide_extras()
	_at_window()
	_room.window.visible = true
	await _save("pictures", "glass_in_front")
	_room.window.visible = false
	_room.particles.visible = true
	await _save("pictures", "particles_in_front")
	_room.particles.visible = false
	_room.pane.visible = true
	_at_curtain()
	await _save("pictures", "glass_behind_curtain")
	_room.pane.visible = false
	_hide_lamps(true) # These are about what hides what. Shadows have their own picture.
	_room.character.visible = true
	for name: String in POSES:
		_room.pose(POSES[name][0], deg_to_rad(POSES[name][1]), 0.8)
		await _save("pictures", "character_" + name)
	_shadow_view()
	await _save("pictures", "character_shadow")


# One lamp at the left, strong enough to reach the right wall. His shadow falls on the floor and on that wall.
func _shadow_view() -> void:
	_hide_lamps(false)
	_room.lamps[0].visible = false
	_lamps([0.0, 16.0])
	_room.pose(2.4, deg_to_rad(90.0), 0.5)
	_look(Vector3(0.6, 1.7, 3.6), -60.0, -28.0)


func _shadow_receivers() -> void:
	_stand_in([[Vector3(0, -0.02, 0), Vector3(6, 0.04, 8), Color(0.49, 0.36, 0.24)], [Vector3(3.02, 1.4, 0), Vector3(0.04, 2.8, 8), Color(0.62, 0.58, 0.50)]])


func _shadow_poses() -> void:
	const LightShadow := preload("res://flight/light_shadow.gd")
	_hide_extras()
	_shadow_view()
	var camera := _room.camera.transform
	var atlas := root.positional_shadow_atlas_size
	_record["shadow_atlas"] = atlas
	_record["exposure"] = _room.environment.tonemap_exposure
	_record["method"] = RenderingServer.get_current_rendering_method()
	_record["shadow_poses"] = []
	for folder in ["pictures", "references"]:
		var splats: bool = folder == "pictures"
		_room.world.visible = splats
		if not splats:
			_shadow_receivers()
		_room.character.visible = true
		# Move the caster without ever switching shadows off between poses. Toggling for
		# every pair could itself refresh a shadow that otherwise did not follow him.
		for casting in [true, false]:
			_cast(casting)
			for frame in [480, 540, 600, 660]:
				LightShadow.shadow_pose(_room, frame)
				var name := "pose_%d_%s" % [frame, "on" if casting else "off"]
				await _save(folder, name)
				if not _record["problem"].is_empty():
					return
				var lamp := _room.lamps[1]
				var parts := _room.character.find_children("*", "MeshInstance3D", true, false)
				var mode := GeometryInstance3D.SHADOW_CASTING_SETTING_ON if casting else GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
				for part in parts:
					if not part.is_visible_in_tree() or part.mesh == null or part.cast_shadow != mode:
						_stop("Missing body part or wrong shadow mode in " + name)
						return
				if not (_room.camera.current and _room.camera.transform == camera and lamp.is_visible_in_tree()
						and lamp.position == Room.LAMPS[1] and lamp.light_energy == 16.0 and lamp.shadow_enabled
						and not _room.lamps[0].visible and _room.environment.tonemap_exposure == _record["exposure"]
						and root.positional_shadow_atlas_size == atlas and _mesh.is_visible_in_tree() != splats
						and _room.world.is_visible_in_tree() == splats and (not splats or _drawn_splats() > 0)):
					_stop("Shadow view changed in " + name)
					return
				_record["shadow_poses"].append({"folder": folder, "name": name, "parts": parts.size(),
						"z": _room.character.position.z, "energy": lamp.light_energy})
		# Removing the non-casting figure identifies his own pixels, including self-shadow.
		_room.character.visible = false
		await _save(folder, "empty")


# ---- The references ----


# A picture as a mesh: an opaque board behind everything transparent, exactly as large as the view.
func _photo(image: Image) -> MeshInstance3D:
	var distance := 40.0
	var node := MeshInstance3D.new()
	node.mesh = QuadMesh.new()
	node.mesh.size = Vector2(_room.camera.get_camera_projection().get_viewport_half_extents()) * 2.0 * distance / _room.camera.near
	var look := Room.material(Color.WHITE, false)
	look.albedo_texture = ImageTexture.create_from_image(image)
	look.texture_filter = BaseMaterial3D.TEXTURE_FILTER_NEAREST
	node.material_override = look
	_room.camera.add_child(node)
	node.position = Vector3(0.0, 0.0, -distance)
	return node


# `extra` over the splats must look as it does over a mesh with the same colours.
func _over_photo(name: String, extra: Node3D) -> void:
	extra.visible = false
	var without := await _save("references", name + "_without")
	if without == null:
		return
	var photo := _photo(without)
	# Everything but the board goes: a wall would stand in front of it.
	_room.world.visible = false
	var hidden: Array[Node] = _room.stage.get_children().filter(func(n: Node) -> bool: return n is VisualInstance3D and n.visible)
	for node in hidden:
		node.visible = false
	extra.visible = true
	await _save("references", name)
	extra.visible = false
	photo.queue_free()
	for node in hidden:
		node.visible = true
	_room.world.visible = true


func _references() -> void:
	# The same view again, after all the others.
	_show_all()
	_overview()
	await _save("references", "room_again")

	# A lamp dimmed to nothing against no lamp at all.
	_lamps([0.01, 0.01])
	await _save("references", "lamps_almost_off")
	_hide_lamps(true)
	await _save("references", "lamps_gone")

	# A closed wall looks the same whatever is behind it.
	_show_all()
	_hide_lamps(true)
	for distance in [0.3, 2.0]:
		_at_wall(distance)
		for color in [Color.BLACK, Color.WHITE]:
			_room.environment.background_color = color
			await _save("references", "wall_%s_%s" % ["close" if distance < 1.0 else "far", "black" if color == Color.BLACK else "white"])

	_show_all()
	_room.character.visible = false
	_hide_extras()
	_at_window()
	_region("glass_in_front", Room.WINDOW, Room.WINDOW_Z, 0.05)
	await _over_photo("glass_in_front", _room.window)
	await _over_photo("particles_in_front", _room.particles)

	# Glass behind the closed curtain: the curtain hides it.
	_at_curtain()
	_region("glass_behind_curtain", Rect2(1.0, 0.0, 1.6, 2.2).intersection(Room.PANE), Room.CURTAIN.end.z, 0.15)
	await _save("references", "glass_behind_curtain_without")
	_room.world.visible = false
	await _save("references", "glass_behind_nothing_without")
	_room.pane.visible = true
	await _save("references", "glass_behind_nothing")
	_room.pane.visible = false

	# The character at the curtain against the character at a board of the same size.
	_hide_lamps(true)
	_room.character.visible = false
	_room.world.visible = true
	await _save("references", "character_without")
	_room.world.visible = false
	_stand_in([[Room.CURTAIN.get_center(), Vector3(1.6, 2.2, 0.04), Color(0.16, 0.42, 0.14)]])
	await _save("references", "character_mesh_without")
	_room.character.visible = true
	for name: String in POSES:
		_room.pose(POSES[name][0], deg_to_rad(POSES[name][1]), 0.8)
		await _save("references", "character_mesh_" + name)

	# His shadow on splats against his shadow on meshes in the same place.
	_shadow_receivers()
	_shadow_view()
	await _save("references", "shadow_mesh")
	_cast(false)
	await _save("references", "shadow_mesh_without")
	_room.world.visible = true
	_mesh.visible = false
	await _save("references", "shadow_without")
	_cast(true)

	await _mesh_in_front()
	await _lamp_on_wall()
	await _without_exhibit()
	_show_all()


# A mesh a few centimetres in front of splats, seen at an angle: a rug on the splat floor, also with an orthographic camera, and the
# door in the splat wall (in _without_exhibit). The splats are behind the mesh everywhere, so it looks the same without them.
# Then the same rug 2 cm under the splat floor. Now the splats hide it, so the floor looks the same without the rug.
func _mesh_in_front() -> void:
	_show_all()
	_hide_lamps(true)
	_hide_extras()
	_room.character.visible = false
	_look(Vector3(0.6, 1.6, 3.6), 0.0, -35.0)
	for view in ["rug", "rug_orthographic"]:
		if view == "rug_orthographic":
			_room.camera.projection = Camera3D.PROJECTION_ORTHOGONAL
			_room.camera.size = 1.8
			_look(Vector3(0.6, 1.0, 3.2), 0.0, -35.0) # Its lowest rays start behind it, and must not start behind the front wall.
		_room.world.visible = true
		_stand_in([[Vector3(0.6, 0.01, 2.0), Vector3(0.9, 0.02, 0.9), Color(0.75, 0.15, 0.5)]])
		await _save("references", view + "_with_splats")
		_room.world.visible = false
		await _save("references", view + "_alone")
		_mesh.visible = false
		await _save("references", view + "_none")
		_stand_in([[Vector3(0.6, -0.03, 2.0), Vector3(0.9, 0.02, 0.9), Color(0.75, 0.15, 0.5)]])
		await _save("references", view + "_under_alone")
		_room.world.visible = true
		await _save("references", view + "_under_with_splats")
		_mesh.visible = false
		await _save("references", view + "_under_none")
	_room.camera.projection = Camera3D.PROJECTION_PERSPECTIVE
	_show_all()


func _cast(on: bool) -> void:
	for node in _room.character.find_children("*", "MeshInstance3D", true, false):
		node.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_ON if on else GeometryInstance3D.SHADOW_CASTING_SETTING_OFF


func _stand_in(boxes: Array) -> void:
	for node in _mesh.get_children():
		_mesh.remove_child(node)
		node.queue_free()
	for b in boxes:
		# It glows with its own colour, as splats do with the captured one. Lamp light comes on top.
		var look := Room.material(b[2])
		look.roughness = 1.0
		look.metallic_specular = 0.0
		look.emission_enabled = true
		look.emission = b[2]
		Room.box(_mesh, b[0], b[1], look)
	_mesh.visible = true


# The view of "glass_in_front_without" in the same room without its scan or plant. Proves that it is in the other pictures.
func _without_exhibit() -> void:
	var full := _room.files[0]
	_room.files[0] = Room.baked(_plan["shell"])
	if _room.files[0].is_empty():
		_stop("cannot bake the room without the scan")
		return
	_room.enter(0)
	_show_all()
	_room.character.visible = false
	_hide_extras()
	_at_window()
	await _save("references", "exhibit_without")
	# The door for `mesh_in_front`. Here, because a scan fills its whole box, and from this view the box stands in front of a part of the door.
	_hide_lamps(true)
	_overview()
	_region("door", Rect2(Room.DOOR.x - 0.475, Room.DOOR.y - 1.05, 0.95, 2.1), Room.DOOR.z + 0.03, 0.05)
	await _save("references", "door_with_splats")
	_room.world.visible = false
	await _save("references", "door_alone")
	_room.files[0] = full
	_room.enter(0)
	_show_all()
	await _picture()


# A lamp near a splat wall against the same lamp near a mesh wall of the same colour.
func _lamp_on_wall() -> void:
	_room.character.visible = false
	_room.environment.ambient_light_energy = 0.0
	_hide_lamps(true)
	for bulb in _room.bulbs:
		bulb.visible = false
	# Straight at the wall where the second lamp is brightest.
	_look(Vector3(-1.7, Room.LAMPS[1].y, Room.LAMPS[1].z), 90.0)
	var unlit := await _save("references", "wall_unlit")
	if unlit == null:
		return
	_lamps([0.0, 1.0])
	_room.lamps[1].visible = true
	await _save("references", "wall_lit")
	var middle := Color(0, 0, 0)
	for y in 80:
		for x in 80:
			middle += unlit.get_pixel(unlit.get_width() / 2 - 40 + x, unlit.get_height() / 2 - 40 + y) / 6400.0
	_room.world.visible = false
	_stand_in([[Vector3(-3.01, 1.4, 0), Vector3(0.02, 2.8, 8), middle]])
	await _save("references", "wall_mesh_lit")
	_hide_lamps(true)
	await _save("references", "wall_mesh_unlit")
	_room.environment.ambient_light_energy = 0.12
	for bulb in _room.bulbs:
		bulb.visible = true


# ---- Time and memory ----


# A walk through the room, frame by frame. Every frame moves the same step, so two runs draw the same pictures.
func _walk() -> void:
	_show_all()
	get_root().size = Vector2i(_plan["walk_size"][0], _plan["walk_size"][1])
	var times := []
	var last := 0
	for i in range(SMOOTH_FRAMES + int(_plan["frames"])):
		var t := float(i) / 120.0
		_look(Vector3(1.6 * sin(0.9 * t), 1.6, 1.2 + 2.0 * cos(0.7 * t)), 25.0 * sin(1.1 * t), -6.0)
		_room.pose(1.0 + 1.5 * sin(t), 0.0, sin(5.0 * t))
		await process_frame
		var now := Time.get_ticks_usec()
		if i > SMOOTH_FRAMES:
			times.append((now - last) / 1000.0)
		last = now
	_record["walk"] = {"size": _plan["walk_size"], "frame_msec": times}
	get_root().size = Vector2i(_record["size"][0], _record["size"][1])


func _memory() -> float:
	return RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_VIDEO_MEM_USED) / MIB


# Out of the door and back again. Two changes make one round.
func _level_changes() -> void:
	_show_all()
	_overview()
	await _picture()
	var out := {"memory_mib": [_memory()], "longest_frame_msec": []}
	for change in int(_plan["changes"]):
		_mesh.visible = false
		var last := Time.get_ticks_usec()
		var longest := 0.0
		_room.enter(1 - _room.level)
		if _room.level == 1:
			_look(Vector3(0.0, 1.6, 4.5), 0.0, -20.0)
		else:
			_show_all()
			_overview()
		for i in 10:
			await process_frame
			var now := Time.get_ticks_usec()
			longest = maxf(longest, (now - last) / 1000.0)
			last = now
		if change == 0:
			await _save("pictures", "yard")
		else:
			await _picture()
		if not _record["problem"].is_empty():
			return
		out["longest_frame_msec"].append(longest)
		if _room.level == 0:
			out["memory_mib"].append(_memory())
	_record["level_changes"] = out
	if _plan["check"]:
		await _save("references", "room_after_changes")
