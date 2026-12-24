extends SceneTree

# GaussianSplatCollision3D in a running scene: a row of characters walks 46 m through a paged splat world, over tile borders,
# up a slope and against a wall, while tiles are loaded around them and dropped behind them. From the slope on the ground is
# rough, as in a real capture. Small fast balls cross and hit the borders where it is smooth. The whole scene is turned and moved, as a level may be.
#
# Large tiles arrive in several parts, one per physics tick.
#
# Counter-checks, each of which must fail loudly: no collision_world at all (the walker falls), a tile file that is gone,
# collision that was baked from another world, and a node that is stretched or moved against its world.
#
# Time is counted in physics ticks. Only the loading, which worker threads do, waits for a wall-clock deadline.

const GsRuntimeReport := preload("gs_runtime_report.gd")

const VOXEL := 0.1
const SPACING := 0.1
const TILE := 8.0
const SLOPE_START := 20.0
const SLOPE_END := 32.0
const SLOPE := 0.35 # Height per meter: 19 degrees.
const TOP := (SLOPE_END - SLOPE_START) * SLOPE
const WALL := 43.0
const WORLD_END := 100.0 # The world goes on behind the wall, far outside the load radius.
const HALF_WIDTH := 4.0
const ROUGHNESS := 0.01 # Standard deviation of the height of a splat.
const LANES := 9
const START := -3.0
const SPEED := 5.0
const WALKER_RADIUS := 0.35
const WALKER_HEIGHT := 1.6
const LOAD_RADIUS := 10.0
const DEADLINE_MSEC := 60_000
const PLACEMENT := Transform3D(Basis(Vector3.UP, 0.7), Vector3(130.0, -20.0, 45.0))

var _report := GsRuntimeReport.new(_scenario())
var _failed := false
var _metrics := {}
var _paths: Array[String] = []
var _completed: Array[String] = [] # A script error ends a function early without failing anything, so each part signs off.


func _init() -> void:
	_run.call_deferred()


func _scenario() -> String:
	return "Splat World Collision"


# What the project setting has to say. "DEFAULT" is Godot Physics 3D in this version of Godot.
func _engine() -> String:
	return "DEFAULT"


func _check(condition: bool, reason: String, context: Dictionary = {}) -> bool:
	if condition:
		_report.ok()
		return true
	_failed = true
	push_error("%s %s | context=%s" % [GsRuntimeReport.FAIL_MARKER, reason, str(context)])
	return false


static func _ground(x: float) -> float:
	return clampf(x - SLOPE_START, 0.0, SLOPE_END - SLOPE_START) * SLOPE


func _make_world(end: float) -> GaussianSplatWorld:
	var random := RandomNumberGenerator.new()
	random.seed = 31
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var flat := Quaternion(Vector3(0, 0, 1), Vector3.UP)
	var inclined := Quaternion(Vector3(0, 0, 1), Vector3(-SLOPE, 1.0, 0.0).normalized())
	for ix in range(roundi((end + HALF_WIDTH) / SPACING)):
		var x := -HALF_WIDTH + (ix + 0.5) * SPACING
		for iz in range(roundi(2.0 * HALF_WIDTH / SPACING)):
			var bump := random.randfn(0.0, ROUGHNESS) if x > SLOPE_START else 0.0
			positions.append(Vector3(x, _ground(x) + bump, -HALF_WIDTH + (iz + 0.5) * SPACING))
			rotations.append(inclined if x > SLOPE_START and x < SLOPE_END else flat)
	if end > WALL:
		for iy in range(30):
			for iz in range(roundi(2.0 * HALF_WIDTH / SPACING)):
				positions.append(Vector3(WALL, TOP + iy * SPACING, -HALF_WIDTH + (iz + 0.5) * SPACING))
				rotations.append(Quaternion(Vector3(0, 0, 1), Vector3(1, 0, 0)))
	var opacities := PackedFloat32Array()
	var sh := PackedFloat32Array()
	for i in positions.size():
		# save_hlod_paged() needs centres that survive float reconstruction exactly (#1314).
		positions[i] = (positions[i] * 4096.0).round() / 4096.0
		scales.append(Vector3(0.07, 0.07, 0.002))
		opacities.append(0.95)
		sh.append_array([0.0, 0.0, 0.0])
	var data := GaussianData.new()
	data.resize(positions.size())
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(sh)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	var path := "user://splat_world_collision_%d_%d.gsplatworld" % [OS.get_process_id(), Time.get_ticks_usec()]
	if world.bake_hlod() != OK or world.save_hlod_paged(path) != OK:
		return null
	_paths.append(path)
	return ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatWorld


func _add_collision(collision_world: GaussianSplatCollisionWorld, world: GaussianSplatWorld, at: Transform3D) -> GaussianSplatCollision3D:
	var node := GaussianSplatCollision3D.new()
	node.collision_world = collision_world
	node.splat_world = world
	node.load_radius = LOAD_RADIUS
	node.transform = at
	root.add_child(node)
	return node


func _add_walker(at: Transform3D) -> CharacterBody3D:
	var shape := CapsuleShape3D.new()
	shape.radius = WALKER_RADIUS
	shape.height = WALKER_HEIGHT
	var collision := CollisionShape3D.new()
	collision.shape = shape
	collision.position.y = WALKER_HEIGHT * 0.5
	var walker := CharacterBody3D.new()
	walker.collision_layer = 2 # Walkers do not touch each other.
	walker.add_child(collision)
	walker.transform = at
	root.add_child(walker)
	return walker


# One tick of an ordinary character script.
func _walk(walker: CharacterBody3D, forward: Vector3) -> void:
	var fall := 0.0 if walker.is_on_floor() else walker.velocity.y - 9.8 / Engine.physics_ticks_per_second
	walker.velocity = forward * SPEED + Vector3.UP * fall
	walker.move_and_slide()


func _wait_for_region(node: GaussianSplatCollision3D, region: AABB) -> Error:
	var deadline := Time.get_ticks_msec() + DEADLINE_MSEC
	var error := node.prepare_region(region)
	while error == ERR_BUSY and Time.get_ticks_msec() < deadline:
		await physics_frame
		error = node.prepare_region(region)
	return error


func _run() -> void:
	var engine := str(ProjectSettings.get_setting("physics/3d/physics_engine"))
	if not _check(engine == _engine(), "The scenario runs on the wrong physics engine", {"engine": engine, "expected": _engine()}):
		_finish()
		return
	var world := _make_world(WORLD_END)
	var other := _make_world(6.0)
	if not _check(world != null and other != null, "The paged worlds could not be made"):
		_finish()
		return
	var directory := "user://splat_world_collision_%d.collision" % OS.get_process_id()
	var settings := GaussianSplatCollisionSettings.new()
	settings.voxel_size = VOXEL
	var started := Time.get_ticks_msec()
	var result := GaussianSplatCollisionBaker.bake_world(world, directory, settings)
	_metrics["bake_msec"] = Time.get_ticks_msec() - started
	if not _check(result.error == OK, "The bake failed", {"error": result.error, "message": result.error_message}):
		_finish()
		return
	# As a game does: the collision comes from the file, not from the bake.
	var baked: GaussianSplatCollisionWorld = ResourceLoader.load(directory.path_join("collision.res"), "", ResourceLoader.CACHE_MODE_IGNORE)
	if not _check(baked != null and baked.matches(world) and not baked.matches(other), "The saved collision does not know its world"):
		_finish()
		return
	_metrics["tiles"] = baked.get_tile_count()
	_metrics["triangles"] = baked.get_triangle_count()
	var largest_tile := 0
	for i in range(3, baked.tiles.size(), 4):
		largest_tile = maxi(largest_tile, baked.tiles[i])
	_metrics["largest_tile"] = largest_tile

	await _test_walk(world, baked)
	await _test_balls(world, baked)
	await _test_parts(other)
	await _test_child_of_world(world, baked)
	await _test_failures(world, other, baked, directory)
	_check(_completed == (["walk", "balls", "parts", "child", "failures"] as Array[String]), "A part of the test did not reach its end", {"completed": _completed})
	_finish()


func _test_walk(world: GaussianSplatWorld, baked: GaussianSplatCollisionWorld) -> void:
	var node := _add_collision(baked, world, PLACEMENT)
	var region := PLACEMENT * AABB(Vector3(START - 2.0, -2.0, -HALF_WIDTH), Vector3(4.0, 4.0, 2.0 * HALF_WIDTH))
	var prepared: Error = await _wait_for_region(node, region)
	_check(prepared == OK, "The region around the start was not prepared", {"error": prepared})

	var forward := PLACEMENT.basis.x
	var walkers: Array[CharacterBody3D] = []
	for lane in LANES:
		walkers.append(_add_walker(PLACEMENT * Transform3D(Basis(), Vector3(START, 0.1, _lane(lane)))))
	node.add_follower(walkers[LANES / 2]) # One is enough for all: they stay side by side.
	var twin := _add_walker(walkers[0].transform.translated(Vector3(0.0, 500.0, 0.0))) # Nothing is baked for this one.
	var unsupported: Array[Node3D] = []
	node.follower_unsupported.connect(func(body: Node3D) -> void: unsupported.append(body))

	var to_local := PLACEMENT.affine_inverse()
	var most_tiles := 0
	var tiles_before := node.get_loaded_tile_count()
	var arrived := 0 # Tiles that came while the characters walked, and tiles that went.
	var gone := 0
	var largest_height_error := 0.0
	var slowest := INF # Over a quarter of a second, as a share of the walking speed.
	var slowest_at := Vector3.ZERO
	var borders := 0
	var previous := START
	var marks := PackedFloat32Array()
	marks.resize(LANES)
	var longest_tick := 0
	var ticks := roundi((WALL - START) / SPEED * Engine.physics_ticks_per_second) + 120
	for tick in ticks:
		var before := Time.get_ticks_usec()
		for walker in walkers:
			_walk(walker, forward)
		_walk(twin, forward)
		await physics_frame
		longest_tick = maxi(longest_tick, Time.get_ticks_usec() - before)
		var loaded := node.get_loaded_tile_count()
		most_tiles = maxi(most_tiles, loaded)
		arrived += maxi(loaded - tiles_before, 0)
		gone += maxi(tiles_before - loaded, 0)
		tiles_before = loaded
		for lane in LANES:
			var place := to_local * walkers[lane].position
			# A capsule on a slope touches it beside its lowest point, so its foot hangs a little above the surface.
			var hang := WALKER_RADIUS * (sqrt(1.0 + SLOPE * SLOPE) - 1.0) if place.x > SLOPE_START and place.x < SLOPE_END else 0.0
			if tick > 30 and absf(place.x - SLOPE_START) > 0.5 and absf(place.x - SLOPE_END) > 0.5:
				largest_height_error = maxf(largest_height_error, absf(place.y - _ground(place.x) - hang))
			if tick % 15 == 0:
				var share := (place.x - marks[lane]) / (SPEED * 15.0 / Engine.physics_ticks_per_second)
				if tick >= 45 and place.x < WALL - WALKER_RADIUS - 0.2 and share < slowest:
					slowest = share
					slowest_at = place
				marks[lane] = place.x
			if lane == 0:
				borders += 1 if floorf(place.x / TILE) != floorf(previous / TILE) else 0
				previous = place.x
	var worst_end := 0.0
	var worst_drift := 0.0
	for lane in LANES:
		var end := to_local * walkers[lane].position
		worst_end = maxf(worst_end, absf(end.x - (WALL - WALKER_RADIUS)))
		worst_drift = maxf(worst_drift, absf(end.z - _lane(lane)))
	_metrics.merge({"borders": borders, "most_tiles": most_tiles, "tiles_arrived": arrived, "tiles_gone": gone, "height_error": largest_height_error, "slowest_share": slowest,
			"slowest_at": slowest_at, "distance_to_wall_error": worst_end, "sideways": worst_drift, "longest_physics_frame_msec": longest_tick / 1000.0})
	_check(borders >= 3, "The walkers crossed too few tile borders", {"borders": borders})
	_check(most_tiles > 0 and most_tiles < baked.get_tile_count(), "The whole world was loaded, so streaming was not tested", {"loaded": most_tiles, "tiles": baked.get_tile_count()})
	_check(arrived >= 8 and gone >= 8, "Too few tiles came and went under way", {"arrived": arrived, "gone": gone})
	_check(largest_height_error < 0.5 * VOXEL, "A walker left the ground", {"height_error": largest_height_error})
	# Up the slope, move_and_slide() keeps the speed along the surface, so the horizontal part drops to 94 %.
	_check(slowest > 0.8, "A walker was held up", {"share": slowest, "at": slowest_at})
	_check(worst_end < VOXEL, "A walker does not stand at the wall", {"off_by": worst_end})
	_check(worst_drift < 0.25, "A walker drifted sideways", {"by": worst_drift})
	_check(unsupported.is_empty(), "The walkers outran the loading", {"count": unsupported.size()})
	_check((to_local * twin.position).y < 400.0, "Counter-check: the walker without collision did not fall", {"position": to_local * twin.position})
	node.queue_free()
	twin.queue_free()
	for walker in walkers:
		walker.queue_free()
	await physics_frame
	_completed.append("walk")


static func _lane(index: int) -> float:
	return (index - LANES / 2) * 0.75


# Balls smaller than a voxel. One row rolls over two borders, one row is shot straight down on a border line and on the
# point where four tiles meet.
func _test_balls(world: GaussianSplatWorld, baked: GaussianSplatCollisionWorld) -> void:
	var node := _add_collision(baked, world, PLACEMENT)
	var prepared: Error = await _wait_for_region(node, PLACEMENT * AABB(Vector3(-4.0, -1.0, -4.0), Vector3(24.0, 3.0, 8.0)))
	_check(prepared == OK, "The region for the balls was not prepared", {"error": prepared})
	var sphere := SphereShape3D.new()
	sphere.radius = 0.05
	var to_local := PLACEMENT.affine_inverse()
	var smooth := PhysicsMaterial.new()
	smooth.friction = 0.0
	var rolling: Array[RigidBody3D] = []
	var shots: Array[RigidBody3D] = []
	for i in 80:
		var is_shot := i >= 40
		var ball := RigidBody3D.new()
		var collision := CollisionShape3D.new()
		collision.shape = sphere
		ball.add_child(collision)
		ball.continuous_cd = true
		ball.can_sleep = false
		ball.physics_material_override = smooth
		ball.linear_damp_mode = RigidBody3D.DAMP_MODE_REPLACE
		ball.collision_layer = 2 # The balls do not touch each other.
		var at := Vector3(6.0, sphere.radius + 0.02, -3.0 + i * 0.15)
		var velocity := Vector3(12.0, 0.0, 0.0)
		if is_shot:
			# On the border x = 8 with steps of 1 mm across it, along z through the border z = 0.
			at = Vector3(TILE + (i % 5 - 2) * 0.001, 1.0, (i - 60) * 0.02)
			velocity = Vector3(0.0, -20.0, 0.0)
		ball.position = PLACEMENT * at
		ball.linear_velocity = PLACEMENT.basis * velocity
		root.add_child(ball)
		(shots if is_shot else rolling).append(ball)
	var highest := -INF
	var lowest := INF
	var arrived := 0
	# Godot Physics 3D also lets some of these balls through the foot of a slope made of six large triangles, so there only
	# the flat stretch with the borders counts. On Jolt none may get through anywhere.
	var judged_until := INF if _engine() == "Jolt Physics" else SLOPE_START - 0.5
	for tick in 75:
		await physics_frame
		for ball in rolling:
			var place := to_local * ball.position
			if tick > 10 and place.x < SLOPE_START - 1.0:
				highest = maxf(highest, place.y)
			if place.x < judged_until:
				lowest = minf(lowest, place.y - _ground(place.x))
	for ball in rolling:
		var place := to_local * ball.position
		arrived += 1 if place.x > 2.0 * TILE + 1.0 else 0
	var deepest := INF
	for ball in shots:
		deepest = minf(deepest, (to_local * ball.position).y)
	_metrics.merge({"balls_arrived": arrived, "ball_highest": highest, "ball_lowest": lowest, "shot_deepest": deepest})
	_check(lowest > 0.0, "A rolling ball fell through", {"lowest": lowest})
	if _engine() == "Jolt Physics":
		# Godot Physics 3D throws small balls about on every trimesh, also on one PlaneMesh without any border, so this can
		# only be asked of Jolt.
		_check(arrived == rolling.size(), "Rolling balls got stuck before the second border", {"arrived": arrived, "of": rolling.size()})
		# The surface stands 0.1 voxels outside the splats (max_simplify_error).
		_check(highest < sphere.radius + 0.2 * VOXEL, "A rolling ball jumped at a border", {"highest": highest})
	_check(deepest > 0.0, "A ball was shot through a tile border", {"deepest": deepest})
	for ball: RigidBody3D in rolling + shots:
		ball.queue_free()
	node.queue_free()
	await physics_frame
	_completed.append("balls")


# Large tiles are attached in parts, one per tick, so that no tick gets long. The parts must close up, and all of them must go
# again. The small world is baked without simplification, which gives it such tiles.
func _test_parts(world: GaussianSplatWorld) -> void:
	var directory := "user://splat_world_collision_%d.parts" % OS.get_process_id()
	var settings := GaussianSplatCollisionSettings.new()
	settings.voxel_size = 0.6 * VOXEL
	settings.max_simplify_error = 0.0
	var result := GaussianSplatCollisionBaker.bake_world(world, directory, settings)
	if not _check(result.error == OK, "The bake without simplification failed", {"message": result.error_message}):
		return
	var expected := 0
	var most_parts := 0
	for i in range(3, result.collision_world.tiles.size(), 4):
		var parts := ceili(result.collision_world.tiles[i] / 4096.0)
		expected += parts
		most_parts = maxi(most_parts, parts)
	_check(most_parts >= 3, "No tile is large enough for several parts", {"parts": most_parts})
	var node := _add_collision(result.collision_world, world, PLACEMENT)
	var marker := Node3D.new()
	marker.position = PLACEMENT * Vector3(1.0, 0.0, 0.0)
	root.add_child(marker)
	node.add_follower(marker)
	var count := 0
	var most_added := 0
	var deadline := Time.get_ticks_msec() + DEADLINE_MSEC
	while count < expected and Time.get_ticks_msec() < deadline:
		await physics_frame
		var now := PhysicsServer3D.body_get_shape_count(node.get_rid())
		most_added = maxi(most_added, now - count)
		count = now
	_check(count == expected and most_added == 1, "The parts did not come one by one", {"parts": count, "expected": expected, "most_in_a_tick": most_added})
	await physics_frame
	await physics_frame
	var misses := 0
	var space := root.get_world_3d().direct_space_state
	for ix in 260:
		for iz in 200:
			# Uneven steps, shorter than a triangle: on Jolt a ray exactly through a corner can slip through any trimesh.
			var at := Vector3(-3.4871 + ix * 0.03413, 0.0, -3.4929 + iz * 0.03417)
			var ray := PhysicsRayQueryParameters3D.create(PLACEMENT * (at + Vector3.UP), PLACEMENT * (at + Vector3.DOWN))
			var hit := space.intersect_ray(ray)
			var height: float = (PLACEMENT.affine_inverse() * (hit["position"] as Vector3)).y if hit else -INF
			misses += 0 if height > 0.0 and height < 0.5 * VOXEL else 1 # Below zero is the underside, seen through a hole.
	_check(misses == 0, "There are gaps between the parts of a tile", {"misses": misses})
	marker.position += Vector3(1000.0, 0.0, 0.0)
	while PhysicsServer3D.body_get_shape_count(node.get_rid()) > 0 and Time.get_ticks_msec() < deadline:
		await physics_frame
	_check(PhysicsServer3D.body_get_shape_count(node.get_rid()) == 0 and node.get_loaded_tile_count() == 0, "Parts were left behind")
	_metrics["parts"] = expected
	node.queue_free()
	marker.queue_free()
	for file in DirAccess.get_files_at(directory):
		DirAccess.remove_absolute(directory.path_join(file))
	DirAccess.remove_absolute(directory)
	await physics_frame
	_completed.append("parts")


# The setup the guide recommends: a child of the GaussianSplatWorld3D needs no splat_world and stands where the world stands.
# Captures often have to be scaled, so the world is. The load radius is in meters all the same.
func _test_child_of_world(world: GaussianSplatWorld, baked: GaussianSplatCollisionWorld) -> void:
	for scale: float in [1.0, 0.25, 3.0]:
		var placement := PLACEMENT.scaled_local(Vector3.ONE * scale)
		var splats := GaussianSplatWorld3D.new()
		splats.world = world
		splats.transform = placement
		root.add_child(splats)
		var node := GaussianSplatCollision3D.new()
		node.collision_world = baked
		node.load_radius = LOAD_RADIUS
		splats.add_child(node)
		var walker := _add_walker(Transform3D(PLACEMENT.basis, placement * Vector3(4.0, 0.0, 0.0) + Vector3(0.0, 0.1, 0.0)))
		node.add_follower(walker)
		var error: Error = await _wait_for_region(node, placement * AABB(Vector3(2.0, -1.0, -2.0), Vector3(4.0, 2.0, 4.0)))
		for tick in 60:
			await physics_frame
			_walk(walker, Vector3.ZERO)
		var height := walker.position.y - placement.origin.y
		_check(error == OK and walker.is_on_floor() and absf(height) < 0.5 * VOXEL * scale + 0.01, "No ground below a child of the world node", {"scale": scale, "error": error, "height": height})
		# Every tile within the radius, and none farther away than one tile more.
		var place := placement.affine_inverse() * walker.position
		var near := 0
		var close := 0
		for i in range(0, baked.tiles.size(), 4):
			var box := AABB(Vector3(baked.tiles[i], baked.tiles[i + 1], baked.tiles[i + 2]) * baked.tile_size, Vector3.ONE * baked.tile_size)
			near += 1 if box.intersects(AABB(place, Vector3.ZERO).grow(LOAD_RADIUS / scale)) else 0
			close += 1 if box.intersects(AABB(place, Vector3.ZERO).grow(LOAD_RADIUS / scale + baked.tile_size)) else 0
		var deadline := Time.get_ticks_msec() + DEADLINE_MSEC
		while node.get_loaded_tile_count() < near and Time.get_ticks_msec() < deadline:
			await physics_frame
		var loaded := node.get_loaded_tile_count()
		_metrics["tiles_at_scale_%s" % scale] = "%d of %d" % [loaded, near]
		_check(loaded >= near and loaded <= close, "The load radius does not fit the scale of the world", {"scale": scale, "loaded": loaded, "within": near, "within_one_more": close})
		walker.queue_free()
		splats.queue_free()
		await physics_frame
	_completed.append("child")


func _test_failures(world: GaussianSplatWorld, other: GaussianSplatWorld, baked: GaussianSplatCollisionWorld, directory: String) -> void:
	var region := PLACEMENT * AABB(Vector3(-3.0, -1.0, -1.0), Vector3(2.0, 2.0, 2.0))
	var cases := [
		{"name": "no collision_world", "collision": null, "world": world, "error": ERR_UNCONFIGURED},
		{"name": "no splat world", "collision": baked, "world": null, "error": ERR_UNCONFIGURED},
		{"name": "another world", "collision": baked, "world": other, "error": ERR_INVALID_DATA},
		{"name": "a stretched node", "collision": baked, "world": world, "error": ERR_INVALID_DATA, "transform": PLACEMENT.scaled_local(Vector3(1.0, 1.0, 1.5))},
		{"name": "a node beside its world", "collision": baked, "world": null, "parent_world": world, "error": ERR_INVALID_DATA, "transform": Transform3D(Basis(), Vector3(0.0, -1.5, 0.0))},
		{"name": "a missing tile", "collision": baked, "world": world, "error": ERR_FILE_CANT_READ},
	]
	for case: Dictionary in cases:
		if case["name"] == "a missing tile":
			for file in DirAccess.get_files_at(directory):
				if file.begins_with("tile_-1_"):
					DirAccess.remove_absolute(directory.path_join(file))
		var node := _add_collision(case["collision"], case["world"], case.get("transform", PLACEMENT))
		var parent := GaussianSplatWorld3D.new()
		parent.transform = PLACEMENT
		root.add_child(parent)
		if case.has("parent_world"):
			parent.world = case["parent_world"]
			node.reparent(parent, false)
		var messages: Array[String] = []
		var unsupported: Array[Node3D] = []
		node.load_failed.connect(func(_error: Error, message: String) -> void: messages.append(message))
		node.follower_unsupported.connect(func(body: Node3D) -> void: unsupported.append(body))
		var walker := _add_walker(PLACEMENT * Transform3D(Basis(), Vector3(-2.0, 0.1, 0.0)))
		node.add_follower(walker)
		var error: Error = await _wait_for_region(node, region)
		for tick in 60:
			await physics_frame
			_walk(walker, Vector3.ZERO)
		_check(error == case["error"], "Wrong answer from prepare_region()", {"case": case["name"], "error": error})
		_check(not messages.is_empty() and not messages[0].is_empty(), "The failure was silent", {"case": case["name"]})
		_check(unsupported.size() == 1 and unsupported[0] == walker and not node.is_follower_supported(walker), "The walker was not reported as unsupported", {"case": case["name"], "count": unsupported.size()})
		_check((PLACEMENT.affine_inverse() * walker.position).y < -1.0, "Counter-check: the walker stands on something", {"case": case["name"]})
		node.queue_free()
		parent.queue_free()
		walker.queue_free()
		await physics_frame
	_completed.append("failures")


func _finish() -> void:
	for path in _paths:
		DirAccess.remove_absolute(path)
	var directory := "user://splat_world_collision_%d.collision" % OS.get_process_id()
	for file in DirAccess.get_files_at(directory) if DirAccess.dir_exists_absolute(directory) else PackedStringArray():
		DirAccess.remove_absolute(directory.path_join(file))
	DirAccess.remove_absolute(directory)
	_metrics["physics_engine"] = str(ProjectSettings.get_setting("physics/3d/physics_engine"))
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	if _failed:
		quit(1)
		return
	_report.emit_pass()
	quit(0)
