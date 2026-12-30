extends RefCounted

# A tabletop shot. The little mesh ball stops at the baked hull. Then pick
# the splats themselves as they rise, change colour and briefly disappear.
const REST := Vector3(-2.2, 0.96, 0.1)
const PICK_LAYER := 2 # Exclude the streaming room on layer 1.
const PROBE_START := REST + Vector3.BACK * 0.58
const CLICKS := {60: Color.ORANGE, 240: Color.CYAN, 420: Color.DEEP_PINK, 540: Color.GOLD, 720: Color.SKY_BLUE}

var _camera_pose: Transform3D
var _ball: GaussianSplatNode3D
var _hull: StaticBody3D
var _probe: CharacterBody3D
var _travel := 0.0
var _clear := false
var _bake_error := ERR_UNCONFIGURED
var _splats := 0
var _hits := 0
var _misses := 0
var _hidden_misses := 0
var _tints := 0
var _lift := 0.0
var _frames := 0


func setup(room, plan: Dictionary) -> void:
	_camera_pose = room.camera.transform
	var asset := GaussianSplatAsset.new()
	if asset.load_from_file(plan.object) != OK or asset.splat_count == 0:
		return
	_splats = asset.splat_count
	_ball = GaussianSplatNode3D.new()
	_ball.splat_asset = asset
	_ball.pick_layer = PICK_LAYER
	_ball.position = REST
	_ball.set_wind_override_enabled(true)
	_ball.set_wind_enabled(false)
	room.stage.add_child(_ball)
	room.camera.look_at_from_position(Vector3(-1.16, 1.36, -0.07), REST + Vector3.UP * 0.17)

	var settings := GaussianSplatCollisionSettings.new()
	settings.voxel_size = 0.025
	var bake := GaussianSplatCollisionBaker.bake_asset(asset, settings, GaussianSplatCollisionBaker.KIND_CONVEX)
	_bake_error = bake.error
	if bake.error != OK or not bake.shape is ConvexPolygonShape3D:
		return
	_hull = StaticBody3D.new()
	_hull.position = REST
	var target := CollisionShape3D.new()
	target.shape = bake.shape
	_hull.add_child(target)
	room.stage.add_child(_hull)

	_probe = CharacterBody3D.new()
	_probe.position = PROBE_START
	var shape := CollisionShape3D.new()
	shape.shape = SphereShape3D.new()
	shape.shape.radius = 0.055
	_probe.add_child(shape)
	var marker := MeshInstance3D.new()
	marker.mesh = SphereMesh.new()
	marker.mesh.radius = shape.shape.radius
	marker.mesh.height = 2.0 * shape.shape.radius
	marker.material_override = room.material(Color.WHITE)
	_probe.add_child(marker)
	room.stage.add_child(_probe)


func _sweep() -> void:
	var start := _probe.global_transform
	var motion := Vector3.FORWARD * 0.8
	var contact := KinematicCollision3D.new()
	if _probe.test_move(start, motion, contact) and contact.get_collider() == _hull:
		_travel = contact.get_travel().dot(Vector3.FORWARD)
	start.origin.y += 0.45
	_clear = not _probe.test_move(start, motion)


func _pick(camera: Camera3D, offset: float, expect_hit: bool) -> bool:
	var point := _ball.global_position + camera.global_basis.x * offset
	var pixel := camera.unproject_position(point)
	if not camera.is_position_in_frustum(point):
		return false
	var origin := camera.project_ray_origin(pixel)
	var end := origin + camera.project_ray_normal(pixel) * 2.0
	var query := GaussianSplatRayQueryParameters3D.create(origin, end, PICK_LAYER)
	var result := GaussianSplatRayQueryResult3D.new()
	var hit := GaussianSplatSceneDirector.intersect_ray(_ball.get_world_3d(), query, result)
	if result.partial or hit != expect_hit:
		return false
	if not hit:
		return result.collider == null and result.splat_index == -1
	return (result.collider == _ball and result.rest_pose_only
			and result.splat_index >= 0 and result.splat_index < _splats
			and result.position.distance_to(point) < 0.25)


func sample(room, local_frame: int) -> void:
	if _ball == null or local_frame != _frames:
		return
	_frames += 1
	if _probe != null and local_frame < 120:
		if local_frame == 20:
			_sweep()
		var approach := maxf(0.0, 1.0 - absf(local_frame - 65.0) / 45.0)
		_probe.position = PROBE_START + Vector3.FORWARD * (_travel * approach)
	if local_frame == 120 and _probe != null:
		_probe.free()
		_hull.free()
		_probe = null
		_hull = null

	var phase := TAU * clampf((local_frame - 120.0) / 660.0, 0.0, 1.0)
	_ball.position = REST + Vector3(0, 0.19 * (1.0 - cos(phase)), 0.32 * sin(phase))
	_lift = maxf(_lift, _ball.position.y - REST.y)
	if local_frame == 480:
		_ball.set_hidden(true)
	if local_frame == 480 or local_frame == 539:
		if _ball.is_visible_in_tree() and _pick(room.camera, 0.0, false):
			_hidden_misses += 1
	if local_frame == 540:
		_ball.set_hidden(false)
	if local_frame in CLICKS:
		if _pick(room.camera, 0.42, false):
			_misses += 1
		if _pick(room.camera, 0.0, true):
			_hits += 1
			var tint: Color = CLICKS[local_frame]
			_ball.set_tint(tint, 1.0)
			if _ball.tint == tint and _ball.tint_strength == 1.0:
				_tints += 1


func finish(room) -> Dictionary:
	room.camera.transform = _camera_pose
	for node in [_ball, _probe, _hull]:
		if is_instance_valid(node):
			node.free()
	return {
		"complete": (_frames == 840 and _lift > 0.35 and _hits == CLICKS.size()
				and _misses == CLICKS.size() and _tints == CLICKS.size() and _hidden_misses == 2
				and _clear and _travel > 0.2 and _travel < 0.5),
		"frames": _frames, "splats": _splats, "lift_m": _lift, "hits": _hits, "off_target_misses": _misses,
		"hidden_misses": _hidden_misses, "tints": _tints, "convex_bake_error": _bake_error,
		"contact_travel_m": _travel, "offset_sweep_clear": _clear,
		"limits": "CPU rest-pose picks on the object alone, tint properties and a stationary convex hull sweep. No pixel check."
	}
