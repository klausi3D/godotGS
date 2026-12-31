extends "test_splat_world_collision.gd"

# From the repository root, use an absolute path for this script.
# godot --headless --fixed-fps 60 --path tests/runtime/splat_collision_project --script <this file> -- godot
# godot --headless --fixed-fps 60 --path tests/runtime/splat_collision_jolt_project --script <this file> -- jolt
# Append "missing" to take away one synthetic tile and restore it only after
# load_failed. The engine prints the expected file error. The retry takes about 5 s.

const BACKENDS := {"godot": "GodotPhysicsDirectSpaceState3D", "jolt": "JoltPhysicsDirectSpaceState3D"}
const PLAYER_X := 4.137
const OTHER_X := 92.183
const CAMERA_X := 52.147
const TARGET_X := 68.127
const LANE_Z := 1.831
const ACROSS := 8.243

var _terrain: GaussianSplatCollision3D
var _camera: Camera3D
var _player: CharacterBody3D
var _other: CharacterBody3D
var _events: Array[String] = []
var _failures: Array[Dictionary] = []
var _missing := false


func _scenario() -> String:
	return "Splat Spawn and Teleport"


func _run() -> void:
	_watchdog.start(_watch)
	var args := OS.get_cmdline_user_args()
	if not _check(args.size() in [1, 2] and BACKENDS.has(args[0]) and (args.size() == 1 or args[1] == "missing"),
			"Expected -- godot or -- jolt, optionally followed by missing"):
		_finish()
		return
	_missing = args.size() == 2
	_metrics["missing"] = _missing
	await physics_frame
	var space := root.get_world_3d().direct_space_state
	_metrics["space"] = space.get_class() if space != null else ""
	if _check(_metrics["space"] == BACKENDS[args[0]], "Wrong physics backend"):
		await _exercise()
		_check(_completed == (["spawn", "border", "teleport", "camera"] as Array[String]), "Incomplete route", {"completed": _completed})
	# Detach the collision node and join its workers before removing the
	# generated files, including on an early failure.
	for node in [_terrain, _player, _other, _camera]:
		if node != null:
			node.queue_free()
	await physics_frame
	_metrics["completed"] = _completed
	_metrics["signals"] = _events
	_metrics["failures"] = _failures.size()
	_finish()


func _spot(x: float) -> Vector3:
	return Vector3(x, _ground(x) + 0.15, LANE_Z)


func _hit(x: float) -> bool:
	var p := _spot(x)
	var ray := PhysicsRayQueryParameters3D.create(p + Vector3.UP, p + Vector3.DOWN, 1)
	var hit := root.get_world_3d().direct_space_state.intersect_ray(ray)
	if hit.is_empty():
		return false
	if hit.collider == _terrain and absf(hit.position.y - _ground(x)) < VOXEL:
		return true
	return _check(false, "Foreign collider or wrong height", {"x": x})


func _exercise() -> void:
	_part = "bake"
	var world := _make_world(WORLD_END)
	if not _check(world != null, "Could not reload paged world"):
		return
	var directory := _new_directory("spawn_%d" % Time.get_ticks_usec())
	var result := GaussianSplatCollisionBaker.bake_world(world, directory, GaussianSplatCollisionSettings.new())
	if not _check(result.error == OK, "World bake failed", {"error": result.error_message}):
		return
	var baked := ResourceLoader.load(directory.path_join("collision.res"), "", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatCollisionWorld
	if not _check(baked != null and baked.matches(world) and is_equal_approx(baked.tile_size, TILE), "Wrong world or tile size"):
		return
	_camera = Camera3D.new()
	_camera.position = _spot(CAMERA_X) + Vector3.UP
	root.add_child(_camera)
	_camera.make_current()
	_terrain = _add_collision(baked, world, Transform3D.IDENTITY)
	_terrain.load_radius = 3.0
	_terrain.follower_unsupported.connect(_on_support.bind(false))
	_terrain.follower_supported.connect(_on_support.bind(true))
	_terrain.load_failed.connect(func(error: Error, message: String) -> void: _failures.append({"error": error, "message": message}))
	_part = "spawn"
	_player = await _spawn_at(PLAYER_X)
	_other = await _spawn_at(OTHER_X)
	if _player == null or _other == null:
		return
	# Release the last spawn reservation. Only the two followers now want tiles.
	if not _release_region():
		return
	await physics_frame
	if not await _land():
		return
	if not _check(_events.is_empty() and _failures.is_empty() and not _hit(ACROSS) and _camera_is_remote(), "Unexpected loading at spawn"):
		return
	_completed.append("spawn")
	if not await _border():
		return
	if not await _teleport(directory):
		return
	_part = "camera"
	# A cold ray under the camera is meaningful only if that spot has a floor.
	if not _check(_camera_is_remote() and not _hit(PLAYER_X), "Camera loaded collision or old spawn did not unload"):
		return
	var deadline := Time.get_ticks_msec() + DEADLINE_MSEC
	var ready: Error = await _wait_for_region(_terrain, AABB(_spot(CAMERA_X), Vector3.ZERO).grow(1.2))
	await physics_frame
	_check(ready == OK and _hit(CAMERA_X) and Time.get_ticks_msec() < deadline, "Camera control has no floor after explicit preparation")
	_check(_events == (["lost", "ready"] as Array[String]) and _failures.size() == int(_missing), "Unaccounted load or support transition")
	_completed.append("camera")


func _spawn_at(x: float) -> CharacterBody3D:
	var p := _spot(x)
	var box := AABB(p, Vector3.ZERO).grow(1.2)
	var deadline := Time.get_ticks_msec() + DEADLINE_MSEC
	if not _check(not _hit(x) and _terrain.prepare_region(box) == ERR_BUSY, "Spawn was not cold", {"x": x}):
		return null
	await physics_frame
	var ready: Error = await _wait_for_region(_terrain, box)
	await physics_frame
	if not _check(ready == OK and _hit(x) and Time.get_ticks_msec() < deadline, "Spawn has no prepared floor", {"x": x}):
		return null
	var actor := _add_walker(Transform3D(Basis.IDENTITY, p))
	_terrain.add_follower(actor)
	return actor


func _release_region() -> bool:
	# prepare_region keeps its last request pinned. Move it off the world.
	return _check(_terrain.prepare_region(AABB(Vector3(-100, 0, 0), Vector3.ONE)) == OK, "Could not release region")


func _camera_is_remote() -> bool:
	return root.get_camera_3d() == _camera and _camera.position == _spot(CAMERA_X) + Vector3.UP and not _hit(CAMERA_X)


func _other_supported() -> bool:
	return _terrain.is_follower_supported(_other) and _other.is_on_floor() and _hit(OTHER_X)


func _land() -> bool:
	# Half a second of gravity on already prepared terrain, not a loading wait.
	for tick in roundi(0.5 * Engine.physics_ticks_per_second):
		if not _terrain.is_follower_supported(_player) or not _terrain.is_follower_supported(_other):
			return _check(false, "Actor moved before its tiles were ready")
		_walk(_player, Vector3.ZERO)
		_walk(_other, Vector3.ZERO)
		await physics_frame
	return _check(_player.is_on_floor() and _other_supported() and _hit(_player.position.x), "Both actors must land")


func _wait_across() -> bool:
	# A cold ray turning into a hit must come from the follower, before any
	# explicit request could bring in the next tile.
	var deadline := Time.get_ticks_msec() + DEADLINE_MSEC
	while not _hit(ACROSS) and Time.get_ticks_msec() < deadline:
		await physics_frame
	if not _check(Time.get_ticks_msec() < deadline and _hit(ACROSS), "No neighbouring tile before deadline"):
		return false
	# A floor at y=0 can occupy two vertical cells. Its top surface alone
	# can answer a ray even while the lower cell or a later part is missing.
	# Wait for every intersecting tile on both sides of the border.
	var box := AABB(_spot(ACROSS), Vector3.ZERO).grow(1.2)
	var ready := _terrain.prepare_region(box)
	_metrics["border_initial_status"] = ready
	while ready == ERR_BUSY and Time.get_ticks_msec() < deadline:
		await physics_frame
		ready = _terrain.prepare_region(box)
	if not _check(ready == OK and _hit(ACROSS) and _other_supported() and _terrain.is_follower_supported(_player)
			and Time.get_ticks_msec() < deadline, "Incomplete floor across tile boundary", {"status": ready}):
		return false
	return _release_region()


func _border() -> bool:
	_part = "border"
	var x := _player.position.x
	var neighbour_ready := false
	for tick in roundi(1.6 * Engine.physics_ticks_per_second):
		if x > 6.0 and not neighbour_ready:
			if not await _wait_across():
				return false
			neighbour_ready = true
		_walk(_player, Vector3.RIGHT)
		await physics_frame
		if not _player.is_on_floor() or not _other_supported() or not _terrain.is_follower_supported(_player):
			return _check(false, "Lost support across tile boundary", {"position": _player.position})
		x = _player.position.x
	_metrics["after_border_x"] = x
	if not _check(neighbour_ready and x > TILE + 2.0 and _events.is_empty() and _failures.is_empty() and _camera_is_remote(),
			"Did not cross the boundary under continuous support"):
		return false
	_completed.append("border")
	return true


func _on_support(actor: Node3D, supported: bool) -> void:
	_check(actor == _player and _part == "teleport" and _terrain.is_follower_supported(actor) == supported,
			"Unexpected follower or inconsistent support signal")
	_events.append("ready" if supported else "lost")


func _teleport(directory: String) -> bool:
	_part = "teleport"
	var path := directory.path_join("tile_8_0_0.res")
	var parked := path + ".held"
	if not _check(not _hit(TARGET_X) and FileAccess.file_exists(path), "Teleport target is not a cold, baked tile"):
		return false
	if _missing and not _check(DirAccess.rename_absolute(path, parked) == OK and not FileAccess.file_exists(path), "Failed to withhold tile"):
		return false
	var start := Time.get_ticks_msec()
	var destination := _spot(TARGET_X)
	_player.position = destination
	_player.velocity = Vector3.ZERO
	var paused_ticks := 0
	var restored := false
	while Time.get_ticks_msec() < start + DEADLINE_MSEC:
		await physics_frame
		if _player.position != destination or not _other_supported():
			return _check(false, "Player moved while suspended or second actor lost its ground")
		if _terrain.is_follower_supported(_player):
			break
		paused_ticks += 1
		if _events != (["lost"] as Array[String]):
			return _check(false, "Missing or duplicate suspension")
		if _missing and not restored and not _failures.is_empty():
			var failure := _failures[0]
			if not _check(failure.error == ERR_FILE_CANT_READ and path in failure.message and not _hit(TARGET_X), "Unexpected missing tile report"):
				return false
			if not _check(DirAccess.rename_absolute(parked, path) == OK, "Could not restore the synthetic tile"):
				return false
			restored = true
	_metrics["paused_ticks"] = paused_ticks
	_metrics["restored"] = restored
	_metrics["resume_msec"] = Time.get_ticks_msec() - start
	if not _check(paused_ticks > 0 and restored == _missing and _events == (["lost", "ready"] as Array[String])
			and _terrain.is_follower_supported(_player) and _hit(TARGET_X) and Time.get_ticks_msec() < start + DEADLINE_MSEC,
			"Teleport did not recover with a confirmed floor before the deadline"):
		return false
	if not await _land():
		return false
	for tick in roundi(0.4 * Engine.physics_ticks_per_second):
		_walk(_player, Vector3.RIGHT)
		await physics_frame
		if not _player.is_on_floor() or not _other_supported():
			return _check(false, "Lost ground after resuming")
	_metrics["after_resume_x"] = _player.position.x
	if not _check(_player.position.x > TARGET_X + 1.5 and _camera_is_remote(), "Player did not resume independently of camera"):
		return false
	_completed.append("teleport")
	return true
