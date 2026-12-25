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
const BACKLOG_STEP := 0.5 # Meters per tick, more than parts can be added for.
const DEADLINE_MSEC := 60_000
const WATCHDOG_MSEC := 240_000 # Less than the time limit of the runner, which only knows that the scene hung, not where.
const PLACEMENT := Transform3D(Basis(Vector3.UP, 0.7), Vector3(130.0, -20.0, 45.0))

var _report := GsRuntimeReport.new(_scenario())
var _failed := false
var _metrics := {}
var _paths: Array[String] = []
var _directories: Array[String] = []
var _watchdog := Thread.new()
var _is_over := false
var _part := "start"
var _completed: Array[String] = [] # A script error ends a function early without failing anything, so each part signs off.


func _init() -> void:
	_run.call_deferred()


func _scenario() -> String:
	return "Splat World Collision"


# What the project setting has to say. "DEFAULT" is Godot Physics 3D in this version of Godot.
func _engine() -> String:
	return "DEFAULT"


# A thread that waits for ever cannot be stopped, so the process has to end. It names the place first.
func _stop_hanging(where: String) -> void:
	printerr("%s The scene hangs in: %s" % [GsRuntimeReport.FAIL_MARKER, where])
	OS.crash("The scene hangs in: %s" % where)


func _watch() -> void:
	var begin := Time.get_ticks_msec()
	while not _is_over:
		OS.delay_msec(100)
		if Time.get_ticks_msec() - begin > WATCHDOG_MSEC:
			_stop_hanging(_part)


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


func _new_directory(suffix: String) -> String:
	_directories.append("user://splat_world_collision_%d.%s" % [OS.get_process_id(), suffix])
	return _directories[-1]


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
	_watchdog.start(_watch)
	var engine := str(ProjectSettings.get_setting("physics/3d/physics_engine"))
	if not _check(engine == _engine(), "The scenario runs on the wrong physics engine", {"engine": engine, "expected": _engine()}):
		_finish()
		return
	var world := _make_world(WORLD_END)
	var other := _make_world(6.0)
	if not _check(world != null and other != null, "The paged worlds could not be made"):
		_finish()
		return
	var directory := _new_directory("collision")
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

	_part = "walk"
	await _test_walk(world, baked)
	_part = "balls"
	await _test_balls(world, baked)
	_part = "parts"
	await _test_parts(world, other)
	_part = "far"
	await _test_far_apart(world, baked)
	_part = "second bake"
	await _test_second_bake(other)
	_part = "disturbed"
	await _test_disturbed_replacement(other)
	_part = "memory"
	await _test_world_in_memory()
	_part = "child"
	await _test_child_of_world(world, baked)
	_part = "failures"
	await _test_failures(world, other, baked, directory)
	_check(_completed == (["walk", "balls", "parts", "backlog", "far", "second bake", "disturbed", "memory", "child", "failures"] as Array[String]), "A part of the test did not reach its end", {"completed": _completed})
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
func _test_parts(long_world: GaussianSplatWorld, world: GaussianSplatWorld) -> void:
	var directory := _new_directory("parts")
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
	# Out of range for one tick, for example a teleport and back: nothing may be lost.
	var home := marker.position
	var away := home + Vector3(1000.0, 0.0, 0.0)
	marker.position = away
	await physics_frame
	await physics_frame
	marker.position = home
	var fewest := expected
	for tick in 10:
		await physics_frame
		fewest = mini(fewest, PhysicsServer3D.body_get_shape_count(node.get_rid()))
	_check(fewest == expected and node.get_loaded_tile_count() == result.collision_world.get_tile_count(), "A short trip took tiles apart", {"parts": fewest, "expected": expected, "tiles": node.get_loaded_tile_count()})
	# Away until the first tiles are being taken apart, then back. Whole tiles count at once, and only the lost ones are loaded again.
	marker.position = away
	while PhysicsServer3D.body_get_shape_count(node.get_rid()) == expected and Time.get_ticks_msec() < deadline:
		await physics_frame
	marker.position = home
	fewest = expected
	while (PhysicsServer3D.body_get_shape_count(node.get_rid()) < expected or fewest == expected) and Time.get_ticks_msec() < deadline:
		fewest = mini(fewest, PhysicsServer3D.body_get_shape_count(node.get_rid()))
		await physics_frame
	_check(fewest >= expected - 12 and PhysicsServer3D.body_get_shape_count(node.get_rid()) == expected, "Coming back cost more than the tiles that were already being taken apart", {"parts": fewest, "expected": expected})
	marker.position = away
	while PhysicsServer3D.body_get_shape_count(node.get_rid()) > 0 and Time.get_ticks_msec() < deadline:
		await physics_frame
	_check(PhysicsServer3D.body_get_shape_count(node.get_rid()) == 0 and node.get_loaded_tile_count() == 0, "Parts were left behind")
	_metrics["parts"] = expected
	node.queue_free()
	marker.queue_free()
	await physics_frame
	_completed.append("parts")

	# A body as fast as the parts can be added: in every tick one comes. What lies behind must go all the same.
	result = GaussianSplatCollisionBaker.bake_world(long_world, _new_directory("backlog"), settings)
	if not _check(result.error == OK, "The bake without simplification failed", {"message": result.error_message}):
		return
	var total := 0
	for i in range(3, result.collision_world.tiles.size(), 4):
		total += ceili(result.collision_world.tiles[i] / 4096.0)
	node = _add_collision(result.collision_world, long_world, PLACEMENT)
	marker = Node3D.new()
	marker.position = PLACEMENT * Vector3(0.0, 0.0, 0.0)
	root.add_child(marker)
	node.add_follower(marker)
	var most := 0
	var ticks := 0
	while ticks * BACKLOG_STEP < WORLD_END:
		await physics_frame
		ticks += 1
		marker.position = PLACEMENT * Vector3(ticks * BACKLOG_STEP, 0.0, 0.0)
		most = maxi(most, PhysicsServer3D.body_get_shape_count(node.get_rid()))
	_metrics.merge({"backlog_total_parts": total, "backlog_ticks": ticks, "backlog_most_parts": most})
	_check(most < 0.4 * total, "Tiles pile up behind a fast body", {"most": most, "total": total})
	node.queue_free()
	marker.queue_free()
	await physics_frame
	_completed.append("backlog")


# Two bodies at both ends of the world: both have ground, and nothing is loaded between them. Then the node goes away while its
# tiles are on their way, which must not crash.
func _test_far_apart(world: GaussianSplatWorld, baked: GaussianSplatCollisionWorld) -> void:
	var node := _add_collision(baked, world, PLACEMENT)
	var walkers: Array[CharacterBody3D] = []
	for x: float in [0.0, 85.0]:
		var walker := _add_walker(PLACEMENT * Transform3D(Basis(), Vector3(x, _ground(x) + 0.1, 0.0)))
		node.add_follower(walker)
		walkers.append(walker)
	var deadline := Time.get_ticks_msec() + DEADLINE_MSEC
	await physics_frame
	await physics_frame
	while not (node.is_follower_supported(walkers[0]) and node.is_follower_supported(walkers[1])) and Time.get_ticks_msec() < deadline:
		await physics_frame
	for tick in 60:
		await physics_frame
		for walker in walkers:
			_walk(walker, Vector3.ZERO)
	_check(walkers[0].is_on_floor() and walkers[1].is_on_floor(), "One of two bodies far apart has no ground")
	var space := root.get_world_3d().direct_space_state
	var middle := PLACEMENT * Vector3(48.0, _ground(48.0), 0.0)
	_check(space.intersect_ray(PhysicsRayQueryParameters3D.create(middle + Vector3.UP * 3.0, middle + Vector3.DOWN * 3.0)).is_empty(), "Tiles are loaded where nobody is")
	node.queue_free()
	await physics_frame
	for i in 20:
		node = _add_collision(baked, world, PLACEMENT)
		node.add_follower(walkers[i % 2])
		for tick in i % 4:
			await physics_frame
		node.free()
	for walker in walkers:
		walker.queue_free()
	await physics_frame
	_completed.append("far")


# Baking again while a scene uses the first bake, on the main thread and on another one. The node must go on with the new tiles.
func _test_second_bake(world: GaussianSplatWorld) -> void:
	var directory := _new_directory("again")
	var settings := GaussianSplatCollisionSettings.new()
	_check(GaussianSplatCollisionBaker.bake_world(world, directory, settings).error == OK, "The first bake failed")
	var held: GaussianSplatCollisionWorld = load(directory.path_join("collision.res"))
	var node := _add_collision(held, world, PLACEMENT)
	var messages: Array[String] = []
	node.load_failed.connect(func(_error: Error, message: String) -> void: messages.append(message))
	var region := PLACEMENT * AABB(Vector3(0.0, -1.0, -2.0), Vector3(4.0, 2.0, 4.0))
	_check(await _wait_for_region(node, region) == OK, "The first bake was not loaded")
	var walker := _add_walker(PLACEMENT * Transform3D(Basis(), Vector3(2.0, 0.1, 0.0)))
	node.add_follower(walker)
	for voxel: float in [0.08, 0.12]:
		var key := held.bake_key
		settings.voxel_size = voxel
		if voxel == 0.08:
			_check(GaussianSplatCollisionBaker.bake_world(world, directory, settings).error == OK, "The second bake failed")
		else:
			var thread := Thread.new()
			thread.start(func() -> int: return GaussianSplatCollisionBaker.bake_world(world, directory, settings).error)
			var thread_deadline := Time.get_ticks_msec() + DEADLINE_MSEC
			while thread.is_alive():
				if Time.get_ticks_msec() > thread_deadline:
					_stop_hanging("the bake on its own thread")
				await physics_frame
			_check(thread.wait_to_finish() == OK, "The bake on a thread failed")
			await process_frame
			await physics_frame
		_check(held.resource_path == directory.path_join("collision.res") and held.bake_key != key and is_equal_approx(held.voxel_size, voxel), "The table in use was not updated in place", {"path": held.resource_path, "voxel": held.voxel_size})
		await physics_frame
		_check(await _wait_for_region(node, region) == OK, "The new tiles were not loaded")
		walker.position = PLACEMENT * Vector3(2.0, 0.1, 0.0)
		walker.velocity = Vector3.ZERO
		for tick in 60:
			await physics_frame
			_walk(walker, Vector3.ZERO)
		_check(walker.is_on_floor(), "No ground after baking again", {"voxel": voxel})
	_check(messages.size() <= 1, "Baking again was reported as a failure more than once", {"messages": messages})
	node.queue_free()
	walker.queue_free()
	await physics_frame
	_completed.append("second bake")


# Replacing an earlier bake while something is in the way (#1853). Whatever happens, one complete bake must be left, and no file
# of the user may be lost. Real file locks: outside Windows nothing is locked, and the doctest with a simulated lock covers it.
func _test_disturbed_replacement(world: GaussianSplatWorld) -> void:
	var settings := GaussianSplatCollisionSettings.new()

	# Both cases with a real lock need a system that locks open files. Elsewhere they would be green without proving anything, so
	# they do not run, and the report says so. The doctest with the simulated lock covers them there.
	var directory := _new_directory("probe")
	var locks := _open_files_are_locked(directory)
	_check(locks or OS.get_name() != "Windows", "Windows did not lock an open file, so the locked cases would test nothing")
	var not_run := "NOT_RUN: %s does not lock open files" % OS.get_name()
	_metrics["locked_tile"] = "ran" if locks else not_run
	_metrics["busy_tile"] = "ran" if locks else not_run
	if locks:
		_locked_tile(world)
		_busy_tile(world)

	# The process ended between removing the old table and writing the new one.
	directory = _new_directory("crash")
	_check(GaussianSplatCollisionBaker.bake_world(world, directory, settings).error == OK, "The first bake failed")
	var tile_name := _tile_files(directory)[0]
	DirAccess.remove_absolute(directory.path_join("collision.res"))
	var error := GaussianSplatCollisionBaker.bake_world(world, directory, settings).error
	_check(error == OK and _is_complete_bake(directory), "A folder with our own tiles but no table was refused", {"error": error})

	# The power failed while a tile was written: half of it is there. It must not be loaded, since Godot does not notice the missing
	# half and may read whatever lies in memory. Once in the folder itself, once in a finished bake that waits.
	directory = _new_directory("cut")
	settings.voxel_size = 0.1
	_check(GaussianSplatCollisionBaker.bake_world(world, directory, settings).error == OK, "The bake failed")
	DirAccess.make_dir_absolute(directory.path_join(".bake"))
	for file in DirAccess.get_files_at(directory):
		DirAccess.rename_absolute(directory.path_join(file), directory.path_join(".bake").path_join(file))
	_cut(directory.path_join(".bake").path_join(tile_name))
	var calls := [0]
	error = GaussianSplatCollisionBaker.bake_world(world, directory, settings, func(_done: int, _total: int) -> void: calls[0] += 1).error
	_check(calls[0] > 1, "A waiting bake with a damaged tile was put in place", {"calls": calls[0]})
	if calls[0] > 1:
		_check(error == OK and _is_complete_bake(directory), "The bake after a damaged one failed", {"error": error})
		DirAccess.remove_absolute(directory.path_join("collision.res"))
		_cut(directory.path_join(tile_name))
		error = GaussianSplatCollisionBaker.bake_world(world, directory, settings).error
		_check(error == OK and _is_complete_bake(directory), "Half a tile without a table was not replaced", {"error": error})

	# A file of the user whose name differs from a tile only in case. Windows and most Macs take both for the same file.
	directory = _new_directory("case")
	DirAccess.make_dir_recursive_absolute(directory)
	var mine := directory.path_join("T" + tile_name.substr(1))
	_write(mine, "mine".to_utf8_buffer())
	error = GaussianSplatCollisionBaker.bake_world(world, directory, settings).error
	_metrics["case_ignored"] = FileAccess.file_exists(directory.path_join("t" + mine.get_file().substr(1)))
	_check(FileAccess.get_file_as_string(mine) == "mine", "A file of the user was replaced by a tile", {"file": mine.get_file(), "error": error})
	_check(error == ERR_ALREADY_EXISTS, "Wrong answer for a file that differs only in case", {"error": error})

	# A foreign collision.res must be refused by its type, before it is loaded: loading would run its script.
	directory = _new_directory("script")
	DirAccess.make_dir_recursive_absolute(directory)
	var trace := directory.path_join("ran.txt")
	var script := GDScript.new()
	script.source_code = "extends Resource\nfunc _init() -> void:\n\tvar file := FileAccess.open(\"%s\", FileAccess.WRITE)\n\tfile.store_string(\"ran\")\n\tfile.close()\n" % trace
	script.reload()
	var foreign := Resource.new()
	foreign.set_script(script)
	ResourceSaver.save(foreign, directory.path_join("collision.res"))
	DirAccess.remove_absolute(trace)
	ResourceLoader.load(directory.path_join("collision.res"), "", ResourceLoader.CACHE_MODE_IGNORE)
	_check(FileAccess.file_exists(trace), "Loading the file does not run its script, so nothing is tested")
	DirAccess.remove_absolute(trace)
	error = GaussianSplatCollisionBaker.bake_world(world, directory, settings).error
	_check(error == ERR_ALREADY_EXISTS and not FileAccess.file_exists(trace), "The bake ran the script of a foreign file", {"error": error})
	_completed.append("disturbed")


func _open_files_are_locked(directory: String) -> bool:
	DirAccess.make_dir_recursive_absolute(directory)
	var path := directory.path_join("tile_0_0_0.res")
	_write(path, PackedByteArray([1]))
	var held := FileAccess.open(path, FileAccess.READ)
	var moved := DirAccess.rename_absolute(path, directory.path_join("tile_1_0_0.res")) == OK
	held.close()
	return not moved


# A tile that cannot be replaced, because a running game reads it.
func _locked_tile(world: GaussianSplatWorld) -> void:
	var settings := GaussianSplatCollisionSettings.new()
	var directory := _new_directory("locked")
	_check(GaussianSplatCollisionBaker.bake_world(world, directory, settings).error == OK, "The first bake failed")
	settings.voxel_size = 0.08
	var held := FileAccess.open(directory.path_join(_tile_files(directory)[0]), FileAccess.READ)
	var error := GaussianSplatCollisionBaker.bake_world(world, directory, settings).error
	_check(error == ERR_FILE_CANT_WRITE and _is_complete_bake(directory) and _is_complete_bake(directory.path_join(".bake")), "A locked tile cost the old bake or the new one", {"error": error, "tiles_left": _tile_files(directory).size()})
	held.close()
	_check(GaussianSplatCollisionBaker.bake_world(world, directory, settings).error == OK and _is_complete_bake(directory), "The bake cannot be finished after the tile is free again")


# The same for a moment only, as when a game loads the tile: that must not matter at all.
func _busy_tile(world: GaussianSplatWorld) -> void:
	var settings := GaussianSplatCollisionSettings.new()
	settings.voxel_size = 0.08
	var directory := _new_directory("busy")
	_check(GaussianSplatCollisionBaker.bake_world(world, directory, settings).error == OK, "The first bake failed")
	settings.voxel_size = 0.1
	var held := FileAccess.open(directory.path_join(_tile_files(directory)[0]), FileAccess.READ)
	var state := {"seen": false, "over": false}
	var release := Thread.new()
	release.start(func() -> void:
		# The old table goes first when the files are replaced. From then on the tile is held a little longer. The table can come
		# back before this thread looks, so it also stops when the bake is over.
		while FileAccess.file_exists(directory.path_join("collision.res")) and not state["over"]:
			OS.delay_msec(1)
		state["seen"] = not state["over"]
		OS.delay_msec(50)
		held.close())
	var error := GaussianSplatCollisionBaker.bake_world(world, directory, settings).error
	state["over"] = true
	release.wait_to_finish()
	_check(state["seen"], "The tile was not held while the files were replaced, so nothing was tested")
	_check(error == OK and _is_complete_bake(directory), "A tile that was read for a moment made the bake fail", {"error": error})


static func _tile_files(directory: String) -> Array[String]:
	var files: Array[String] = []
	for file in DirAccess.get_files_at(directory):
		if file.begins_with("tile_"):
			files.append(file)
	return files


static func _is_complete_bake(directory: String) -> bool:
	var path := directory.path_join("collision.res")
	if not FileAccess.file_exists(path):
		return false
	var table: GaussianSplatCollisionWorld = ResourceLoader.load(path, "", ResourceLoader.CACHE_MODE_IGNORE)
	if table == null or table.get_tile_count() == 0:
		return false
	for i in range(0, table.tiles.size(), 4):
		var tile_path := directory.path_join("tile_%d_%d_%d.res" % [table.tiles[i], table.tiles[i + 1], table.tiles[i + 2]])
		var tile := ResourceLoader.load(tile_path, "", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatCollisionTile if FileAccess.file_exists(tile_path) else null
		if tile == null or tile.bake_key != table.bake_key:
			return false
	return true


# With the HLOD route switched off, GaussianSplatWorld3D loads a paged world into memory. The collision still belongs to it.
func _test_world_in_memory() -> void:
	const SETTING := "rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled"
	var before: Variant = ProjectSettings.get_setting(SETTING, true)
	var world: GaussianSplatWorld = ResourceLoader.load(_paths[1], "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)
	var result := GaussianSplatCollisionBaker.bake_world(world, _new_directory("memory"), GaussianSplatCollisionSettings.new())
	_check(result.error == OK, "The bake failed", {"message": result.error_message})
	ProjectSettings.set_setting(SETTING, false)
	var splats := GaussianSplatWorld3D.new()
	splats.world = world
	splats.transform = PLACEMENT
	root.add_child(splats)
	for tick in 5:
		await physics_frame
	_check(not world.has_hlod_paged_source(), "The world was not loaded into memory, so nothing is tested")
	var node := GaussianSplatCollision3D.new() # Added late: it never saw the paged world.
	node.collision_world = result.collision_world
	splats.add_child(node)
	_check(await _wait_for_region(node, PLACEMENT * AABB(Vector3(0.0, -1.0, -2.0), Vector3(4.0, 2.0, 4.0))) == OK, "The collision was refused for a world in memory")
	ProjectSettings.set_setting(SETTING, before)
	splats.queue_free()
	await physics_frame
	_completed.append("memory")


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
		{"name": "a copy without a file", "collision": baked.duplicate(), "world": world, "error": ERR_UNCONFIGURED},
		{"name": "a table with a tiny tile size", "collision": _damaged_table(directory, "tile_size", 1e-30), "world": world, "error": ERR_FILE_CORRUPT},
		{"name": "a table of another format", "collision": _damaged_table(directory, "format_version", 99), "world": world, "error": ERR_FILE_CORRUPT},
		{"name": "a tile of another bake", "collision": baked, "world": world, "error": ERR_FILE_CANT_READ, "tile": {"bake_key": 1}},
		{"name": "a tile of another format", "collision": baked, "world": world, "error": ERR_FILE_CANT_READ, "tile": {"format_version": 99}},
		{"name": "a tile with bad indices", "collision": baked, "world": world, "error": ERR_FILE_CANT_READ, "tile": {"indices": PackedInt32Array([0, 1, 1 << 30])}},
		{"name": "a tile with other points", "collision": baked, "world": world, "error": ERR_FILE_CANT_READ, "tile": {"vertices": Vector3(0.0, 0.3, 0.0)}},
		{"name": "a table with other contents", "collision": _damaged_table(directory, "voxel_size", 0.5), "world": world, "error": ERR_FILE_CORRUPT},
		{"name": "a tile cut in half", "collision": baked, "world": world, "error": ERR_FILE_CANT_READ, "tile": {}},
		{"name": "a missing tile", "collision": baked, "world": world, "error": ERR_FILE_CANT_READ},
	]
	var tile_paths: Array[String] = []
	for file in DirAccess.get_files_at(directory):
		if file.begins_with("tile_-1_"):
			tile_paths.append(directory.path_join(file))
	_check(not tile_paths.is_empty(), "There is no tile to damage")
	for case: Dictionary in cases:
		var originals: Array[PackedByteArray] = []
		for path in tile_paths:
			originals.append(FileAccess.get_file_as_bytes(path))
			if case["name"] == "a missing tile":
				DirAccess.remove_absolute(path)
			elif case["name"] == "a tile cut in half":
				_write(path, originals[-1].slice(0, originals[-1].size() / 2))
				_check(FileAccess.get_file_as_bytes(path).size() == originals[-1].size() / 2, "The tile was not cut in half")
			elif case.has("tile"):
				var tile := ResourceLoader.load(path, "", ResourceLoader.CACHE_MODE_IGNORE)
				for property: String in case["tile"]:
					if property == "vertices": # Valid in itself, but not what was baked.
						var moved: PackedVector3Array = tile.vertices
						for i in moved.size():
							moved[i] += case["tile"][property]
						tile.vertices = moved
					else:
						tile.set(property, case["tile"][property])
				ResourceSaver.save(tile, path)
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
		if case["name"] == "another world":
			# A second wrong world is a second failure, with the same words.
			var count := messages.size()
			node.splat_world = _make_world(5.0)
			await physics_frame
			await physics_frame
			_check(messages.size() == count + 1, "A second wrong world was not reported", {"messages": messages.size(), "before": count})
		node.queue_free()
		parent.queue_free()
		walker.queue_free()
		await physics_frame
		for i in tile_paths.size():
			_write(tile_paths[i], originals[i])
	_completed.append("failures")


# Closed at once. In "FileAccess.open(...).store_buffer(...)" the file stays open, and unwritten, until much later.
func _write(path: String, bytes: PackedByteArray) -> void:
	var file := FileAccess.open(path, FileAccess.WRITE)
	file.store_buffer(bytes)
	file.close()


func _cut(path: String) -> void:
	var bytes := FileAccess.get_file_as_bytes(path)
	_write(path, bytes.slice(0, bytes.size() / 2))


func _damaged_table(directory: String, property: String, value: Variant) -> GaussianSplatCollisionWorld:
	var table: GaussianSplatCollisionWorld = ResourceLoader.load(directory.path_join("collision.res"), "", ResourceLoader.CACHE_MODE_IGNORE)
	table.set(property, value)
	var path := directory.path_join("damaged_%s.res" % property)
	ResourceSaver.save(table, path)
	return ResourceLoader.load(path, "", ResourceLoader.CACHE_MODE_IGNORE)


func _finish() -> void:
	_is_over = true
	_watchdog.wait_to_finish()
	for path in _paths:
		DirAccess.remove_absolute(path)
	for directory in _directories:
		for folder in [directory.path_join(".bake"), directory.path_join(".bake_old"), directory]:
			for file in DirAccess.get_files_at(folder) if DirAccess.dir_exists_absolute(folder) else PackedStringArray():
				DirAccess.remove_absolute(folder.path_join(file))
			DirAccess.remove_absolute(folder)
	_metrics["physics_engine"] = str(ProjectSettings.get_setting("physics/3d/physics_engine"))
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	if _failed:
		quit(1)
		return
	_report.emit_pass()
	quit(0)
