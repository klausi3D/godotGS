extends "test_splat_world_collision.gd"

# Opt-in reproduction of #1938. From the repository root, with an absolute script path:
# godot --headless --fixed-fps 60 --path tests/runtime/splat_collision_project --script <this file> -- godot
# godot --headless --fixed-fps 60 --path tests/runtime/splat_collision_jolt_project --script <this file> -- jolt
# Append "dense" as a positive control. Only the opacity of the middle strip changes.
# Both runs require a genuine gap on the third path. No fallback shapes are added.
# This checks CPU splat queries and physics, not a rendered image or an arbitrary capture.

const PATHS := ["solid", "thin", "opening"]
const BACKENDS := {"godot": "GodotPhysicsDirectSpaceState3D", "jolt": "JoltPhysicsDirectSpaceState3D"}
const REGION := AABB(Vector3(-1, -1, -1), Vector3(14, 2, 11))
const THIN_OPACITY := 0.12
const GOAL := 10.5
const DROP := 1.0

var _dense := false


func _scenario() -> String:
	return "Splat Floor Diagnostic"


func _run() -> void:
	_watchdog.start(_watch)
	var args := OS.get_cmdline_user_args()
	if not _check(args.size() in [1, 2] and BACKENDS.has(args[0]) and (args.size() == 1 or args[1] == "dense"),
			"Expected -- godot or -- jolt, optionally followed by dense"):
		_finish()
		return
	_dense = args.size() == 2
	_metrics["mode"] = "dense_control" if _dense else "thin_floor"
	await physics_frame
	var space := root.get_world_3d().direct_space_state
	_metrics["space"] = space.get_class() if space != null else ""
	if not _check(_metrics["space"] == BACKENDS[args[0]], "Wrong physics backend", {"expected": BACKENDS[args[0]]}):
		_finish()
		return
	await _diagnose()
	_check(_completed == (["solid", "thin", "opening"] as Array[String]), "Incomplete floor diagnostic", {"completed": _completed})
	_finish()


# Three 12 x 3 m paths. Between x=4 and x=8 the second has the same splat
# centres but little opacity per voxel. The third has no splats there at all.
func _floor_world() -> GaussianSplatWorld:
	var positions := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var scales := PackedVector3Array()
	var opacity := PackedFloat32Array()
	var sh := PackedFloat32Array()
	var flat := Quaternion(Vector3.BACK, Vector3.UP)
	for lane in PATHS.size():
		for ix in 120:
			var middle := ix >= 40 and ix < 80
			if middle and lane == 2:
				continue
			for iz in 30:
				var p := Vector3((ix + 0.5) * SPACING, 0.0, lane * 3.0 + (iz + 0.5) * SPACING)
				positions.append((p * 4096.0).round() / 4096.0) # Exact paged reconstruction (#1314).
				rotations.append(flat)
				scales.append(Vector3(0.07, 0.07, 0.002))
				opacity.append(THIN_OPACITY if lane == 1 and middle and not _dense else 0.95)
				sh.append_array([0.0, 0.0, 0.0])
	var data := GaussianData.new()
	data.resize(positions.size())
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacity)
	data.set_spherical_harmonics(sh)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	var path := "user://floor_%d_%d.gsplatworld" % [OS.get_process_id(), Time.get_ticks_usec()]
	if world.bake_hlod() != OK or world.save_hlod_paged(path) != OK:
		return null
	_paths.append(path)
	return ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatWorld


func _diagnose() -> void:
	_part = "baking the three paths"
	var world := _floor_world()
	if not _check(world != null, "Could not reload the paged floor"):
		return
	var directory := _new_directory("floor_%d" % Time.get_ticks_usec())
	var settings := GaussianSplatCollisionSettings.new()
	_metrics["voxel_size"] = settings.voxel_size
	_metrics["alpha_threshold"] = settings.alpha_threshold
	var result := GaussianSplatCollisionBaker.bake_world(world, directory, settings)
	if not _check(result.error == OK, "Floor bake failed", {"error": result.error_message}):
		return
	var baked := ResourceLoader.load(directory.path_join("collision.res"), "", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatCollisionWorld
	if not _check(baked != null and baked.matches(world) and baked.get_tile_count() > 0, "Invalid collision manifest"):
		return
	var ground := _add_collision(baked, world, Transform3D.IDENTITY)
	var surface := GaussianSplatWorld3D.new()
	surface.set_auto_apply_on_ready(false)
	surface.world = world
	root.add_child(surface)
	surface.apply_world()
	_part = "loading collision tiles and splat leaves"
	var director: Object = Engine.get_singleton("GaussianSplatSceneDirector")
	if not _check(director != null, "No scene director for the source checks"):
		return
	var deadline := Time.get_ticks_msec() + DEADLINE_MSEC
	var ready: Error = await _wait_for_region(ground, REGION)
	var rays: int = ERR_BUSY
	while rays == ERR_BUSY and Time.get_ticks_msec() < deadline:
		await physics_frame
		rays = director.prepare_ray_query_region(root.get_world_3d(), REGION)
	_metrics["tiles"] = ground.get_loaded_tile_count()
	if not _check(ready == OK and rays == OK and _metrics["tiles"] == baked.get_tile_count() and Time.get_ticks_msec() < deadline,
			"Floor was not ready before the deadline", {"collision": ready, "rays": rays}):
		return
	for lane in PATHS.size():
		_part = PATHS[lane]
		var z: float = 1.5 + 3.0 * lane
		var row := {}
		_metrics[_part] = row
		_probe(ground, surface, director, z, row)
		await _cross(z, row)
		_judge(lane, row)
	ground.queue_free()
	surface.queue_free()
	await physics_frame


func _probe(ground: GaussianSplatCollision3D, surface: GaussianSplatWorld3D, director: Object, z: float, row: Dictionary) -> void:
	var space := root.get_world_3d().direct_space_state
	var banks := 0
	var hits := 0
	var grazing := 0
	var vertical := 0
	# Offset rays avoid grid vertices. Check both banks even for the open path.
	for dz in [-0.243, 0.037, 0.281]:
		for x in [2.171, 4.631, 5.283, 6.027, 6.712, 7.319, 9.813]:
			var p := Vector3(x, 0.0, z + dz)
			var hit := space.intersect_ray(PhysicsRayQueryParameters3D.create(p + Vector3.UP, p + Vector3.DOWN, 1))
			if not hit.is_empty():
				_check(hit.collider == ground and hit.position.y > 0.0 and hit.position.y <= VOXEL, "Unexpected floor collider or height", {"at": p})
				if x < 4.0 or x > 8.0:
					banks += 1
				else:
					hits += 1
		# A grazing ray accumulates opacity through several splats even on the
		# weak strip. Stay inside the strip, away from both solid banks.
		var query := GaussianSplatRayQueryParameters3D.create(Vector3(5, 0.006, z + dz), Vector3(7, -0.006, z + dz))
		var answer := GaussianSplatRayQueryResult3D.new()
		var found: bool = director.intersect_ray(root.get_world_3d(), query, answer)
		_check(not answer.partial and (not found or answer.collider == surface), "Incomplete or foreign splat query")
		grazing += int(found)
		# Looking straight down at the same place must distinguish the weak
		# strip from the dense control without changing the query threshold.
		query = GaussianSplatRayQueryParameters3D.create(Vector3(6, 1, z + dz), Vector3(6, -1, z + dz))
		found = director.intersect_ray(root.get_world_3d(), query, answer)
		_check(not answer.partial and (not found or answer.collider == surface), "Incomplete or foreign vertical query")
		vertical += int(found)
	row["bank_hits"] = banks
	row["floor_hits"] = hits
	row["grazing_splat_hits"] = grazing
	row["vertical_splat_hits"] = vertical


func _cross(z: float, row: Dictionary) -> void:
	var walker := _add_walker(Transform3D(Basis.IDENTITY, Vector3(1, 0.15, z)))
	# Fixed physical durations for landing and walking, after all loading is complete.
	for tick in roundi(0.5 * Engine.physics_ticks_per_second):
		await physics_frame
		_walk(walker, Vector3.ZERO)
	row["landed"] = walker.is_on_floor() and absf(walker.position.y) <= VOXEL
	var low := walker.position.y
	var unsupported := 0
	var drift := 0.0
	for tick in roundi(2.2 * Engine.physics_ticks_per_second):
		await physics_frame
		_walk(walker, Vector3.RIGHT)
		low = minf(low, walker.position.y)
		drift = maxf(drift, absf(walker.position.z - z))
		unsupported += int(not walker.is_on_floor())
		if walker.position.x >= GOAL or low <= -DROP:
			break
	row["end_x"] = walker.position.x
	row["min_y"] = low
	row["air_ticks"] = unsupported
	row["drift"] = drift
	row["arrived"] = walker.position.x >= GOAL and walker.is_on_floor()
	walker.queue_free()
	await physics_frame


func _judge(lane: int, row: Dictionary) -> void:
	var opening := lane == 2
	_check(row["bank_hits"] == 6 and row["landed"] and row["drift"] < 0.25, "Invalid approach or landing on " + _part, row)
	_check(row["grazing_splat_hits"] == (0 if opening else 3), "Unexpected source coverage on " + _part, row)
	var opaque := lane == 0 or (lane == 1 and _dense)
	_check(row["vertical_splat_hits"] == (3 if opaque else 0), "Unexpected source opacity on " + _part, row)
	_check(row["floor_hits"] == (0 if opening else 15), "Unexpected collision coverage on " + _part, row)
	if opening:
		_check(not row["arrived"] and row["air_ticks"] > 0 and row["min_y"] <= -DROP and row["end_x"] > 4.0 and row["end_x"] < 8.0,
				"The character must fall inside the real opening", row)
	else:
		_check(row["arrived"] and row["min_y"] >= -VOXEL and row["air_ticks"] == 0, "Character fell or stalled on " + _part, row)
	_completed.append(_part)
