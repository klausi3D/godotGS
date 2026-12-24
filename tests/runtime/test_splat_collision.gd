extends SceneTree

# GaussianSplatCollisionBaker in a running physics scene: a ball bounces off a splat wall, a ball and a splat box fall on
# a splat floor and come to rest there. The box's own shape is baked too (convex).
#
# Every body has a twin that starts the same way at a wall or floor whose shape was left out. The twins must go through:
# if they did not, something else would be holding the bodies and the test would prove nothing.
#
# Time is counted in physics ticks, so a slow machine takes longer but reaches the same verdict.

const GsRuntimeReport := preload("gs_runtime_report.gd")

const VOXEL := 0.1
const SPACING := 0.04 # Between two splats.
const BALL_RADIUS := 0.2
const BALL_SPEED := 6.0
const BOX_HALF := 0.32 # A multiple of SPACING, so the sides end at the edges.
const DROP_HEIGHT := 1.5
const TICKS := 300 # Five seconds: the drop takes 0.6.
const REST_TICKS := 60
# Godot Physics 3D lets a box shiver on every fine trimesh, also on Godot's own PlaneMesh with 10 cm faces: up to 0.3 rad/s,
# but it stays in place to about a centimetre. So rest is judged by drift, not by speed. On Jolt the bodies must sleep.
const REST_DRIFT := 0.02
const TWIN := Vector3(0.0, 0.0, 20.0)
const FLOOR_AT := Vector3(20.0, 0.0, 0.0)
const BOX_AT := Vector3(-0.9, 0.0, 0.0) # On the floor, beside the ball.
const BALL_AT := Vector3(0.9, 0.0, 0.0)

var _report := GsRuntimeReport.new("Splat Collision")
var _failed := false


func _init() -> void:
	_run.call_deferred()


func _check(condition: bool, reason: String, context: Dictionary = {}) -> void:
	if condition:
		_report.ok()
		return
	_failed = true
	push_error("%s %s | context=%s" % [GsRuntimeReport.FAIL_MARKER, reason, str(context)])


# A square of flat splats around `center`; its sides are 2 * half long.
static func _add_sheet(positions: PackedVector3Array, normals: PackedVector3Array, center: Vector3, normal: Vector3, half: float) -> void:
	var u := Vector3(normal.y, normal.z, normal.x)
	var v := normal.cross(u)
	var steps := int(round(half / SPACING))
	for i in range(-steps, steps + 1):
		for j in range(-steps, steps + 1):
			positions.append(center + (u * i + v * j) * SPACING)
			normals.append(normal)


static func _make_asset(positions: PackedVector3Array, normals: PackedVector3Array) -> GaussianSplatAsset:
	var p := PackedFloat32Array()
	var s := PackedFloat32Array()
	var r := PackedFloat32Array()
	var o := PackedFloat32Array()
	for i in positions.size():
		p.append_array([positions[i].x, positions[i].y, positions[i].z])
		s.append_array([0.03, 0.03, 0.001])
		var q := Quaternion(Vector3(0, 0, 1), normals[i]) if normals[i].z > -0.99 else Quaternion(Vector3(1, 0, 0), PI)
		r.append_array([q.w, q.x, q.y, q.z]) # The asset stores w first.
		o.append(4.0)
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(positions.size())
	asset.set_positions(p)
	asset.set_scales(s)
	asset.set_rotations(r)
	asset.set_opacity_logits(o)
	return asset


func _bake(asset: GaussianSplatAsset, kind: GaussianSplatCollisionBaker.Kind) -> Shape3D:
	var settings := GaussianSplatCollisionSettings.new()
	settings.voxel_size = VOXEL
	var result := GaussianSplatCollisionBaker.bake_asset(asset, settings, kind)
	_check(result.error == OK and result.shape != null, "The bake failed", {"error": result.error, "message": result.error_message})
	return result.shape


func _add_body(body: PhysicsBody3D, shape: Shape3D, at: Vector3, bounce: float) -> void:
	var material := PhysicsMaterial.new()
	material.bounce = bounce
	body.physics_material_override = material
	if shape != null:
		var collision := CollisionShape3D.new()
		collision.shape = shape
		body.add_child(collision)
	body.position = at
	root.add_child(body)


func _add_moving(shape: Shape3D, at: Vector3, bounce: float) -> RigidBody3D:
	var body := RigidBody3D.new()
	_add_body(body, shape, at, bounce)
	return body


func _run() -> void:
	if not FileAccess.file_exists("res://project.godot"):
		_check(false, "Started without a project: Godot then runs the project manager, which turns physics off. Use --path tests/runtime/splat_collision_project")
		quit(1)
		return
	var positions := PackedVector3Array()
	var normals := PackedVector3Array()
	_add_sheet(positions, normals, Vector3.ZERO, Vector3(1, 0, 0), 1.0)
	var wall_shape := _bake(_make_asset(positions, normals), GaussianSplatCollisionBaker.KIND_TRIMESH)

	# The guide says that a bake may run on a worker thread. The result has to be the same.
	var from_worker: Array[Shape3D] = []
	var wall_asset := _make_asset(positions, normals)
	var task := WorkerThreadPool.add_task(func() -> void: from_worker.append(_bake(wall_asset, GaussianSplatCollisionBaker.KIND_TRIMESH)))
	WorkerThreadPool.wait_for_task_completion(task)
	_check(from_worker.size() == 1 and from_worker[0] != null and from_worker[0].get_faces() == wall_shape.get_faces(), "A bake on a worker thread gives another shape")
	wall_shape = from_worker[0] if from_worker.size() == 1 else wall_shape

	positions.clear()
	normals.clear()
	_add_sheet(positions, normals, Vector3.ZERO, Vector3(0, 1, 0), 2.0)
	var floor_shape := _bake(_make_asset(positions, normals), GaussianSplatCollisionBaker.KIND_TRIMESH)

	positions.clear()
	normals.clear()
	for axis in 3:
		for side in [-1.0, 1.0]:
			var normal := Vector3.ZERO
			normal[axis] = side
			_add_sheet(positions, normals, normal * BOX_HALF, normal, BOX_HALF)
	var box_shape := _bake(_make_asset(positions, normals), GaussianSplatCollisionBaker.KIND_CONVEX)
	if _failed:
		quit(1)
		return

	var ball_shape := SphereShape3D.new()
	ball_shape.radius = BALL_RADIUS
	var fliers: Array[RigidBody3D] = []
	var balls: Array[RigidBody3D] = []
	var boxes: Array[RigidBody3D] = []
	for twin in 2:
		var offset := TWIN * twin
		_add_body(StaticBody3D.new(), wall_shape if twin == 0 else null, offset, 1.0)
		_add_body(StaticBody3D.new(), floor_shape if twin == 0 else null, FLOOR_AT + offset, 0.0)
		var flier := _add_moving(ball_shape, offset + Vector3(-1.5, 0.05, 0.07), 1.0)
		flier.gravity_scale = 0.0
		flier.linear_damp_mode = RigidBody3D.DAMP_MODE_REPLACE
		flier.linear_velocity = Vector3(BALL_SPEED, 0.0, 0.0)
		fliers.append(flier)
		balls.append(_add_moving(ball_shape, FLOOR_AT + offset + BALL_AT + Vector3(0.0, DROP_HEIGHT, 0.0), 0.0))
		boxes.append(_add_moving(box_shape, FLOOR_AT + offset + BOX_AT + Vector3(0.0, DROP_HEIGHT, 0.0), 0.0))

	var farthest := -INF
	var resting: Array[RigidBody3D] = [balls[0], boxes[0]]
	var low: Array[Vector3] = [Vector3.INF, Vector3.INF]
	var high: Array[Vector3] = [-Vector3.INF, -Vector3.INF]
	for tick in TICKS:
		await physics_frame
		farthest = maxf(farthest, fliers[0].position.x)
		if tick >= TICKS - REST_TICKS:
			for i in resting.size():
				low[i] = low[i].min(resting[i].position)
				high[i] = high[i].max(resting[i].position)
	var drift := maxf(low[0].distance_to(high[0]), low[1].distance_to(high[1]))
	var engine := str(ProjectSettings.get_setting("physics/3d/physics_engine"))

	_check(farthest < 0.0, "The ball's centre went through the wall", {"farthest": farthest})
	_check(farthest > -BALL_RADIUS - BALL_SPEED / Engine.physics_ticks_per_second - VOXEL, "The ball turned back before it reached the wall", {"farthest": farthest})
	_check(fliers[0].position.x < -1.5 and fliers[0].linear_velocity.x < -0.5 * BALL_SPEED, "The ball did not bounce back",
			{"position": fliers[0].position, "velocity": fliers[0].linear_velocity})
	_check(drift < REST_DRIFT, "The bodies on the floor do not come to rest", {"drift": drift})
	if engine == "Jolt Physics":
		_check(balls[0].sleeping and boxes[0].sleeping, "The bodies on the floor do not sleep")
	_check(absf(balls[0].position.y - BALL_RADIUS) < 0.5 * VOXEL, "The ball does not lie on the floor's splats", {"height": balls[0].position.y})
	_check(absf(boxes[0].position.y - BOX_HALF) < 0.5 * VOXEL, "The box does not lie on the floor's splats", {"height": boxes[0].position.y})
	_check(boxes[0].basis.y.y > 0.99, "The box tipped over", {"up": boxes[0].basis.y})

	_check(fliers[1].position.x > 1.0, "Counter-check: the ball did not fly through the wall without a shape", {"position": fliers[1].position})
	_check(balls[1].position.y < -1.0, "Counter-check: the ball did not fall through the floor without a shape", {"position": balls[1].position})
	_check(boxes[1].position.y < -1.0, "Counter-check: the box did not fall through the floor without a shape", {"position": boxes[1].position})

	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({
		"physics_engine": engine,
		"wall_triangles": wall_shape.get_faces().size() / 3, "floor_triangles": floor_shape.get_faces().size() / 3,
		"box_points": box_shape.points.size(), "farthest_x": farthest, "ball_height": balls[0].position.y,
		"box_height": boxes[0].position.y, "drift_at_rest": drift, "sleeping": [balls[0].sleeping, boxes[0].sleeping],
		"twin_flier_x": fliers[1].position.x, "twin_ball_y": balls[1].position.y, "twin_box_y": boxes[1].position.y})])
	if _failed:
		quit(1)
		return
	_report.emit_pass()
	quit(0)
