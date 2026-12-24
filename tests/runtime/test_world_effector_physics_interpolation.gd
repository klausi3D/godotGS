extends SceneTree

# A splat world and a sphere effector on the same moving body as a mesh, with Godot's physics interpolation, judged on the
# image. The splat objects have their own scene, test_splat_physics_interpolation.gd.
#
# A body carries a red mesh ball, a blue ball that is a GaussianSplatWorld3D, and a SphereEffector3D that fades a hole into
# a green lawn of splats, which stands still. The body is moved and turned in physics ticks only, 10 per second, while 60
# frames per second are drawn. The camera looks straight down. In every judged frame the red ball, the blue ball, both
# shadows and the hole must be where the body's interpolated pose puts them. The mesh is the reference: it runs through the
# same judge, so the judge is known to be right about the pose.
#
# Phases: interpolation off, on, teleport with reset_physics_interpolation(), rest, a body that moves while world and
# effector are hidden, an effector hidden between two ticks, properties of the world set between two ticks and in every frame,
# parents of the world whose scales cancel out only at the ticks, interpolation switched on and off while the scene runs, and
# the world's transform baked into its splats. Control: the pose of the last tick, which is where a node that ignores
# interpolation draws, must be red in the judge.
#
# The runner starts this script with --fixed-fps 60 (run_runtime_validation.py): 6 frames are exactly one tick.
# GODOTGS_PHYSICS_INTERPOLATION_IMAGES=<dir> writes images for a person to look at.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Splat Worlds And Effectors Follow Physics Interpolation"
const VIEW := Vector2i(960, 720)
const TICKS := 10
const FRAMES_PER_TICK := 6
const JUDGED_FRAMES := 72
const TIMEOUT_MSEC := 180_000
const STARTUP_MSEC := 60_000
const SETTLE_FRAMES := 8 # A lower bound on good frames in a row; STARTUP_MSEC bounds the wait.

const CAMERA_HEIGHT := 9.0
const HEIGHT := 1.0
const RADIUS := 0.3
const SPLAT_SIGMA := 0.015
const MESH_AT := Vector3(0.0, HEIGHT, -2.6)
const WORLD_AT := Vector3(0.0, HEIGHT, -0.5)
const LAWN_HEIGHT := 0.05
const EFFECTOR_AT := Vector3(0.0, LAWN_HEIGHT, 2.0)
const EFFECTOR_RADIUS := 0.55
const SUN := Vector3(0.0, -1.0, 1.0) # A shadow falls HEIGHT metres below its ball in the image.
const SPEED := 1.5 # Metres per second: 0.15 m or about 17 px per tick.
const TURN := 0.6 # Swings per second.
const SWING := 0.06 # Radians to each side. More, and the hole or the mesh stands still while the body swings back.
const START_X := -1.6

const BODY_LIMIT_PX := 0.5
# The splats' shadow edge is as wide as their sigma and the shadow map's texel; the mesh's shadow is judged with the same.
const SHADOW_LIMIT_PX := 2.0
const HOLE_LIMIT_PX := 1.5 # The lawn is a grid of splats, and each fades as a whole.
const WINDOW := 0.62 # Metres around the expected place in which a ball or a shadow is searched: more than one tick away.

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"world_effector_interpolation_status": "not_started"}
var _deadline := 0
var _failed := false
var _scene: Node3D
var _camera: Camera3D
var _body: AnimatableBody3D
var _drawn_own: Transform3D # _note_pose()
var _drawn_between: Transform3D
var _drawn_world_basis: Basis
var _held: GsRuntimeReport.HeldViewport # With a render thread every frame is drawn late, see there.
var _mesh: MeshInstance3D
var _world: GaussianSplatWorld3D
var _effector: SphereEffector3D
var _lawn: GaussianSplatNode3D
var _outer: Node3D # The world's parents, at WORLD_AT.
var _inner: Node3D
var _moving := false
var _stretching := false
var _floor := 1.0
var _green := 0.5 # How much greener than red the untouched lawn is.


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	if _failed:
		return
	_failed = true
	_metrics["world_effector_interpolation_status"] = "failed"
	_metrics["reason"] = reason
	push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	quit(1)


func _check(condition: bool, reason: String) -> bool:
	if not condition:
		_fail(reason)
		return false
	_report.ok()
	return true


func _build_lawn() -> GaussianSplatAsset:
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colors := PackedFloat32Array()
	var opacities := PackedFloat32Array()
	for x in range(-85, 86):
		for z in range(-21, 22):
			positions.append_array([x * 0.04, 0.0, z * 0.04])
			scales.append_array([0.025, 0.004, 0.025])
			rotations.append_array([0.0, 0.0, 0.0, 1.0])
			colors.append_array([-0.45, 0.45, -0.45])
			opacities.append(6.0)
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(opacities.size())
	asset.set_positions(positions)
	asset.set_scales(scales)
	asset.set_rotations(rotations)
	asset.set_sh_dc_coefficients(colors)
	asset.set_opacity_logits(opacities)
	return asset


# A ball around the world's origin: the node's transform puts it on the body.
func _build_world(count := 6000) -> GaussianSplatWorld:
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	var sh := PackedFloat32Array()
	for i in range(count): # Even spacing on a sphere: the silhouette is centred on the node.
		var h := 1.0 - (2.0 * i + 1.0) / count
		var a := i * PI * (3.0 - sqrt(5.0))
		var q := sqrt(1.0 - h * h)
		positions.append(Vector3(q * cos(a), h, q * sin(a)) * (RADIUS - SPLAT_SIGMA))
		scales.append(Vector3.ONE * SPLAT_SIGMA)
		rotations.append(Quaternion())
		opacities.append(0.98)
		sh.append_array([-1.4, -1.4, 1.4])
	var data := GaussianData.new()
	data.resize(count)
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(sh)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	return world if world.bake_hlod() == OK else null


func _build_scene() -> void:
	_scene = Node3D.new()
	get_root().add_child(_scene)
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color(0.3, 0.3, 0.3)
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	_scene.add_child(world_environment)
	_camera = Camera3D.new()
	_camera.fov = 45.0
	_scene.add_child(_camera)
	_camera.look_at_from_position(Vector3(0.0, CAMERA_HEIGHT, 0.0), Vector3.ZERO, Vector3.FORWARD)
	_camera.make_current()
	var sun := DirectionalLight3D.new()
	sun.shadow_enabled = true
	sun.directional_shadow_mode = DirectionalLight3D.SHADOW_ORTHOGONAL
	sun.directional_shadow_max_distance = 14.0
	_scene.add_child(sun)
	sun.look_at_from_position(Vector3.ZERO, SUN, Vector3.UP)
	var ground := MeshInstance3D.new()
	var plane := PlaneMesh.new()
	plane.size = Vector2(20.0, 20.0)
	ground.mesh = plane
	var gray := StandardMaterial3D.new()
	gray.albedo_color = Color(0.6, 0.6, 0.6)
	gray.metallic_specular = 0.0
	ground.material_override = gray
	_scene.add_child(ground)
	_body = AnimatableBody3D.new()
	_body.sync_to_physics = false
	_scene.add_child(_body)
	_mesh = MeshInstance3D.new()
	var sphere := SphereMesh.new()
	sphere.radius = RADIUS
	sphere.height = 2.0 * RADIUS
	_mesh.mesh = sphere
	var red := StandardMaterial3D.new()
	red.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	red.albedo_color = Color(0.9, 0.05, 0.05)
	_mesh.material_override = red
	_mesh.position = MESH_AT
	_body.add_child(_mesh)
	_world = GaussianSplatWorld3D.new()
	_world.world = _build_world()
	_world.set_cast_shadow(true)
	_outer = Node3D.new()
	_outer.position = WORLD_AT
	_inner = Node3D.new()
	_inner.add_child(_world)
	_outer.add_child(_inner)
	_body.add_child(_outer)
	_effector = SphereEffector3D.new()
	_effector.position = EFFECTOR_AT
	_effector.scope_mode = SphereEffector3D.SCOPE_WORLD
	_effector.radius = EFFECTOR_RADIUS
	_effector.falloff = 0.5
	_effector.affect_position = false
	_effector.affect_opacity = true
	_effector.target_opacity = 0.0
	_effector.enabled = true
	_body.add_child(_effector)
	_lawn = GaussianSplatNode3D.new()
	_lawn.splat_asset = _build_lawn()
	_lawn.position = Vector3(0.0, LAWN_HEIGHT, EFFECTOR_AT.z)
	_scene.add_child(_lawn)
	_restart()
	physics_frame.connect(_tick)


func _restart() -> void:
	_body.position = Vector3(START_X, 0.0, 0.0)
	_body.rotation = Vector3.ZERO
	_body.reset_physics_interpolation()


func _tick() -> void:
	if _moving:
		_body.position.x += SPEED / TICKS
		_body.rotation.y = SWING * sin(TURN * TAU * (_body.position.x - START_X) / SPEED)
	if _stretching:
		_stretch(1.0 if _outer.scale.x > 1.5 else 2.0)


# Together no scale, at every tick. Between a tick with 2 and one with 1 both are interpolated, and 1.5 * 0.75 is not 1.
func _stretch(scale: float) -> void:
	_outer.scale = Vector3(scale, 1.0, 1.0)
	_inner.scale = Vector3(1.0 / scale, 1.0, 1.0)


# The same phase between frames and ticks in every run.
func _next_tick() -> void:
	var tick := Engine.get_physics_frames()
	while Engine.get_physics_frames() == tick:
		await process_frame


# The body's poses in the frame whose image _frame() returns. With a render thread the next tick can come before the image.
func _note_pose() -> void:
	if is_instance_valid(_body) and _body.is_inside_tree():
		_drawn_own = _body.get_global_transform()
		_drawn_between = _body.get_global_transform_interpolated()
		_drawn_world_basis = _world.get_global_transform_interpolated().basis


func _frame() -> Image:
	await GsRuntimeReport.frame_drawn()
	return get_root().get_texture().get_image()


static func _floor_point(p: Vector3) -> Vector3:
	return p - SUN * (p.y / SUN.y)


# Centre of the pixels around `at` that `weight` accepts, or null when there are too few.
func _centroid(img: Image, at: Vector3, weight: Callable) -> Variant:
	var center := _camera.unproject_position(at)
	var radius := int(_camera.unproject_position(at + Vector3(WINDOW, 0.0, 0.0)).distance_to(center))
	var total := 0.0
	var sum := Vector2.ZERO
	for y in range(maxi(0, int(center.y) - radius), mini(VIEW.y, int(center.y) + radius + 1)):
		for x in range(maxi(0, int(center.x) - radius), mini(VIEW.x, int(center.x) + radius + 1)):
			var w: float = clampf(weight.call(img.get_pixel(x, y)), 0.0, 1.0)
			total += w
			sum += w * Vector2(x + 0.5, y + 0.5)
	return sum / total if total >= 200.0 else null


# The middle of a ball's outline. In perspective that is not where the ball's own centre appears: 0.4 px farther out for the mesh.
func _outline_centre(at: Vector3) -> Vector2:
	var depth := -(_camera.global_transform.affine_inverse() * at).z
	var middle := Vector2(VIEW) * 0.5
	return middle + (_camera.unproject_position(at) - middle) * depth * depth / (depth * depth - RADIUS * RADIUS)


# How far each of the five shapes is from where `pose` puts it, in pixels.
func _judge(img: Image, pose: Transform3D) -> Dictionary:
	var result := {}
	# The world's ball shades itself: its dark side belongs to the silhouette, too. Lit or not it has hardly any red or green,
	# and the shadows on the ground have more.
	var red := func(c: Color) -> float: return (c.r - maxf(c.g, c.b) - 0.1) * 8.0
	var blue_or_dark := func(c: Color) -> float: return (0.22 * _floor - maxf(c.r, c.g)) / (0.05 * _floor)
	for item in [["mesh", red, MESH_AT], ["world", blue_or_dark, WORLD_AT]]:
		var at: Vector3 = pose * (item[2] as Vector3)
		var body = _centroid(img, at, item[1])
		var shadow = _centroid(img, _floor_point(at), func(c: Color) -> float:
			var spread := maxf(c.r, maxf(c.g, c.b)) - minf(c.r, minf(c.g, c.b))
			return 0.0 if spread > 0.05 else (0.8 * _floor - c.g) / (0.3 * _floor))
		result[item[0]] = null if body == null else (body as Vector2) - _outline_centre(at)
		result[item[0] + "_shadow"] = null if shadow == null else (shadow as Vector2) - _camera.unproject_position(_floor_point(at))
	var hole_at: Vector3 = pose * EFFECTOR_AT
	var hole = _centroid(img, hole_at, func(c: Color) -> float: return (0.8 * _green - (c.g - c.r)) / (0.5 * _green))
	result["hole"] = null if hole == null else (hole as Vector2) - _camera.unproject_position(hole_at)
	return result


# The codes of everything out of place.
func _codes(found: Dictionary) -> Array:
	var codes := []
	for key in found:
		if found[key] == null:
			codes.append(key + "_missing")
		elif (found[key] as Vector2).length() > (HOLE_LIMIT_PX if key == "hole" else SHADOW_LIMIT_PX if (key as String).ends_with("_shadow") else BODY_LIMIT_PX):
			codes.append(key + "_off")
	return codes


func _stats() -> Dictionary:
	return _lawn.get_renderer().get_render_stats()


func _save(img: Image, name: String) -> void:
	var dir := OS.get_environment("GODOTGS_PHYSICS_INTERPOLATION_IMAGES")
	if not dir.is_empty():
		img.save_png(dir.path_join("world_effector_interpolation_%s.png" % name))


func _settle(label: String) -> bool:
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	var good := 0
	var last := {}
	while good < SETTLE_FRAMES:
		var img := await _frame()
		_floor = img.get_pixel(VIEW.x / 2, 8).g
		var lawn := img.get_pixelv(Vector2i(_camera.unproject_position(Vector3(2.9, LAWN_HEIGHT, EFFECTOR_AT.z)))) # Far from the hole at the start.
		_green = maxf(lawn.g - lawn.r, 0.05)
		last = _judge(img, _drawn_own)
		if Time.get_ticks_msec() >= limit:
			_save(img, "unsettled")
		if not _check(Time.get_ticks_msec() < limit, "%s: no %d good frames in a row before the deadline; last %s" % [label, SETTLE_FRAMES, last]):
			return false
		good = good + 1 if _codes(last).is_empty() else 0
	if _held != null:
		_held.active = true
	return true


# Frames of a moving body. `interpolated` says which pose must be in the image: the interpolated one or the tick's.
func _run_moving(label: String, interpolated: bool) -> bool:
	# As a game starts: the setting first, then the scene.
	if _held != null:
		_held.active = false
	if _scene != null:
		physics_frame.disconnect(_tick)
		_scene.queue_free()
		await process_frame
	physics_interpolation = interpolated
	_moving = false
	_build_scene()
	if not await _settle(label):
		return false
	await _next_tick()
	_moving = true
	for i in range(2 * FRAMES_PER_TICK):
		await _frame() # Into the movement: from here on every tick has a previous one.
	var before := _stats()
	var worst := {"mesh": 0.0, "world": 0.0, "mesh_shadow": 0.0, "world_shadow": 0.0, "hole": 0.0}
	var steps := {"mesh": 0, "world": 0, "hole": 0}
	var last := {}
	var tick_pose_red := 0
	var digest := HashingContext.new()
	digest.start(HashingContext.HASH_SHA256)
	for i in range(JUDGED_FRAMES):
		if not _check(Time.get_ticks_msec() < _deadline, "%s: deadline in frame %d" % [label, i]):
			return false
		if i % (3 * FRAMES_PER_TICK) == 0 and _body.position.x > -START_X:
			_moving = false
			_restart()
			await _frame()
			await _next_tick()
			_moving = true
			for k in range(2 * FRAMES_PER_TICK):
				await _frame()
			last = {}
		var img := await _frame()
		digest.update(img.get_data())
		var pose := _drawn_between if interpolated else _drawn_own
		var found := _judge(img, pose)
		var codes := _codes(found)
		if not codes.is_empty():
			_save(img, "failed")
		_metrics[label + "_last"] = {"frame": i, "codes": codes, "found": str(found)}
		if not _check(codes.is_empty(), "%s, frame %d: %s %s" % [label, i, ", ".join(codes), found]):
			return false
		for key in worst:
			worst[key] = maxf(worst[key], (found[key] as Vector2).length())
		for item in [["mesh", MESH_AT], ["world", WORLD_AT], ["hole", EFFECTOR_AT]]:
			var at: Vector2 = _camera.unproject_position(pose * (item[1] as Vector3)) + (found[item[0]] as Vector2)
			if last.has(item[0]) and at.distance_to(last[item[0]]) > 0.5:
				steps[item[0]] += 1
			last[item[0]] = at
		if interpolated:
			var tick_codes := _codes(_judge(img, _drawn_own))
			tick_pose_red += int(tick_codes.has("world_off") and tick_codes.has("hole_off"))
	_metrics[label] = {"worst_px": worst, "frames_with_movement": steps, "frames": JUDGED_FRAMES, "images_sha256": digest.finish().hex_encode()}
	var after := _stats()
	# A counter that is missing, or that never counts, must not pass for "nothing happened", here or in _run_rest(): the scene's
	# bundle was built once, and a frame with movement uploads the rows.
	for key in ["hlod_bundle_builds", "hlod_instance_row_reuploads"]:
		if not _check(int(before.get(key, -1)) >= 0 and int(after.get(key, -1)) >= 0, "%s: the render stats have no %s" % [label, key]):
			return false
	_metrics[label]["bundle_builds"] = int(after.get("hlod_bundle_builds", -1)) - int(before.get("hlod_bundle_builds", -1))
	_metrics[label]["row_uploads"] = int(after.get("hlod_instance_row_reuploads", -1)) - int(before.get("hlod_instance_row_reuploads", -1))
	if not _check(_metrics[label]["row_uploads"] >= steps["mesh"] / 2, "%s: %d instance row uploads in %d frames with movement" % [label, _metrics[label]["row_uploads"], steps["mesh"]]):
		return false
	if not _check(int(before["hlod_bundle_builds"]) > 0 and _metrics[label]["bundle_builds"] == 0, "%s: moving rebuilt the splat bundle %d times" % [label, _metrics[label]["bundle_builds"]]):
		return false
	if not interpolated:
		return true
	# Control: at 5 of 6 frames the tick's pose is at least a sixth of a tick (2.8 px) from the drawn one.
	_metrics[label]["control_tick_pose_red"] = tick_pose_red
	return _check(tick_pose_red >= JUDGED_FRAMES * 3 / 4, "%s, control: the judge accepts the tick's pose in %d of %d frames" % [label, JUDGED_FRAMES - tick_pose_red, JUDGED_FRAMES])


# After reset_physics_interpolation() nothing may be drawn between the old and the new place.
func _run_teleport() -> bool:
	_moving = true
	_restart()
	for i in range(4 * FRAMES_PER_TICK + 2):
		await _frame()
	_moving = false
	_body.position += Vector3(1.4, 0.0, 0.0)
	_body.reset_physics_interpolation()
	for i in range(2 * FRAMES_PER_TICK):
		var img := await _frame()
		var codes := _codes(_judge(img, _drawn_own))
		if not _check(codes.is_empty(), "teleport, frame %d: %s" % [i, ", ".join(codes)]):
			return false
	return true


# The last tick's movement is drawn to its end, and then the image stands still at the body's own pose.
func _run_rest() -> bool:
	_restart()
	_moving = true
	for i in range(3 * FRAMES_PER_TICK + 2):
		await _frame()
	_moving = false
	for i in range(2 * FRAMES_PER_TICK):
		var img := await _frame()
		var codes := _codes(_judge(img, _drawn_between))
		if not _check(codes.is_empty(), "coming to rest, frame %d: %s" % [i, ", ".join(codes)]):
			return false
	var uploads := int(_stats().get("hlod_instance_row_reuploads", -1))
	for i in range(2 * FRAMES_PER_TICK):
		var img := await _frame()
		var codes := _codes(_judge(img, _drawn_own))
		if not _check(codes.is_empty(), "at rest, frame %d: %s" % [i, ", ".join(codes)]):
			return false
	var uploads_now := int(_stats().get("hlod_instance_row_reuploads", -1))
	_metrics["rest_row_uploads"] = uploads_now - uploads
	return _check(uploads > 0 and uploads_now == uploads, "at rest: the instance row uploads went from %d to %d" % [uploads, uploads_now])


# Hidden nodes get no interpolated updates. A hidden effector still acts, at the pose of the last tick. Shown again, both must
# be at the new place at once.
func _run_hidden() -> bool:
	_restart()
	for i in range(FRAMES_PER_TICK):
		await _frame()
	_world.visible = false
	_effector.visible = false
	await _next_tick()
	_moving = true
	for i in range(4 * FRAMES_PER_TICK):
		var found := _judge(await _frame(), _drawn_own)
		if not _check(found["world"] == null, "hidden, frame %d: the world is still in the image" % i):
			return false
		if not _check(not _codes(found).has("hole_off") and not _codes(found).has("hole_missing"), "hidden, frame %d: the hole is not at the pose of the last tick: %s" % [i, found]):
			return false
	_moving = false
	for i in range(3 * FRAMES_PER_TICK):
		await _frame()
	_world.visible = true
	_effector.visible = true
	for i in range(3):
		var codes := _codes(_judge(await _frame(), _drawn_own))
		if i == 0:
			codes.erase("world_shadow_missing") # The caster list is the previous main view's, as for splat objects.
		if not _check(codes.is_empty(), "shown again after moving hidden, frame %d: %s" % [i, ", ".join(codes)]):
			return false
	return true


# How far the body's own pose is ahead of the one last drawn, in pixels at the world's place.
func _ahead_px() -> float:
	return _camera.unproject_position(_drawn_own * WORLD_AT).distance_to(_camera.unproject_position(_drawn_between * WORLD_AT))


# A moving body, one frame after a tick. Returns in process_frame: this frame's interpolated poses are set, and it is not drawn yet.
func _between_ticks() -> void:
	await _next_tick()
	await _frame()
	await process_frame


# The body makes its last move, and before the next tick the effector is hidden. It still acts, and nobody will move it again:
# it has to be at the body's own pose, not at the interpolated one that was drawn last.
func _run_hidden_between_ticks() -> bool:
	_restart()
	_moving = true
	for i in range(3 * FRAMES_PER_TICK):
		await _frame()
	await _between_ticks()
	_moving = false
	_effector.visible = false
	for i in range(2 * FRAMES_PER_TICK):
		var found := _judge(await _frame(), _drawn_own)
		if i == 0:
			_metrics["hidden_between_ticks_ahead_px"] = _ahead_px()
			if not _check(_ahead_px() > 3.0 * HOLE_LIMIT_PX, "hidden between two ticks: the body is only %f px ahead, so this proves nothing" % _ahead_px()):
				return false
		var codes := _codes(found).filter(func(code: String) -> bool: return code.begins_with("hole"))
		if not _check(codes.is_empty(), "hidden between two ticks, frame %d: the hole is not at the body's own pose: %s" % [i, found]):
			return false
	_effector.visible = true
	return true


# Setting a property of the world must not draw it anywhere else, nor cost it a frame or its shadow.
func _run_property_change() -> bool:
	_restart()
	_moving = true
	for i in range(2 * FRAMES_PER_TICK):
		await _frame()
	# The last one submits the world again: the route's memory budget has to admit it. That rebuilds the bundle, and the shadow
	# waits one frame for it (#1545).
	for change in [["quality/hlod_tau_px", 1.5], ["rendering/opacity", 0.9], ["rendering/opacity", 1.0], ["quality/max_splat_count", 900000]]:
		await _between_ticks()
		_world.set(change[0], change[1])
		for i in range(3):
			var found := _judge(await _frame(), _drawn_between)
			if i == 0 and not _check(_ahead_px() > 4.0 * BODY_LIMIT_PX, "%s set between two ticks: the body is only %f px ahead, so this proves nothing" % [change[0], _ahead_px()]):
				return false
			if not _check(is_equal_approx(_world.get(change[0]), change[1]), "%s is %s" % [change[0], _world.get(change[0])]):
				return false
			var codes := _codes(found)
			if i == 0 and change[0] == "quality/max_splat_count":
				codes.erase("world_shadow_missing")
			if not _check(codes.is_empty(), "%s set between two ticks, frame %d: %s" % [change[0], i, found]):
				return false
	_moving = false
	return true


# A world that is faded, or whose settings a game animates, keeps its shadow in every frame, and nothing is rebuilt (#1817).
func _run_animated_settings() -> bool:
	_moving = false
	_restart()
	for i in range(2 * FRAMES_PER_TICK):
		await _frame()
	var full := (await _frame()).get_data()
	var tau: float = _world.get("quality/hlod_tau_px")
	var before := _stats()
	for setting in [["rendering/opacity", 1.0, 0.9], ["quality/hlod_tau_px", 0.5, 4.0], ["quality/lod_bias", 1.0, 2.0], ["rendering/opacity", 0.9, 1.0]]:
		for i in range(1, 21):
			_world.set(setting[0], lerpf(setting[1], setting[2], i / 20.0))
			var codes := _codes(_judge(await _frame(), _drawn_own))
			if not _check(codes.is_empty(), "%s changed in every frame, frame %d: %s" % [setting[0], i, ", ".join(codes)]):
				return false
		if setting[2] == 0.9 and not _check((await _frame()).get_data() != full, "opacity 0.9 draws the same image as 1.0"):
			return false
	_world.set("quality/hlod_tau_px", tau)
	_world.set("quality/lod_bias", 1.0)
	var builds := int(_stats().get("hlod_bundle_builds", -1)) - int(before.get("hlod_bundle_builds", -1))
	_metrics["animated_settings_bundle_builds"] = builds
	if not _check(before.has("hlod_bundle_builds") and builds == 0, "80 changed settings rebuilt the splat bundle %d times" % builds):
		return false
	return await _run_level_settings(tau)


# hlod_tau_px and lod_bias have to reach the choice of the level: the coarser one is taken from some tau on, and from half of that
# tau with twice the bias. The ball of the other phases fits into one leaf and has no coarser level.
func _run_level_settings(tau: float) -> bool:
	var ball: GaussianSplatWorld = _world.world
	_world.world = _build_world(20000)
	_world.set("quality/hlod_tau_px", 0.05)
	if not await _settle("ball with two levels"):
		return false
	var leaves := await _selected_splats()
	var coarse := 0.1
	while coarse < 1000.0:
		_world.set("quality/hlod_tau_px", coarse)
		if await _selected_splats() < leaves:
			break
		coarse *= 2.0
	_metrics["level_settings"] = {"coarse_tau_px": coarse, "leaves": leaves}
	if not _check(leaves >= 20000 and coarse < 1000.0, "No hlod_tau_px draws fewer than %d splats" % leaves):
		return false
	_world.set("quality/hlod_tau_px", 0.05)
	await _selected_splats()
	_world.set("quality/hlod_tau_px", coarse / 2.0)
	var finer := await _selected_splats()
	_world.set("quality/lod_bias", 2.0)
	var biased := await _selected_splats()
	_metrics["level_settings"]["splats"] = [leaves, finer, biased]
	if not _check(finer == leaves and biased < leaves, "hlod_tau_px %s draws %d splats, and %d with twice the lod_bias, of %d" % [coarse / 2.0, finer, biased, leaves]):
		return false
	_world.set("quality/hlod_tau_px", tau)
	_world.set("quality/lod_bias", 1.0)
	_world.world = ball
	return await _settle("the first ball again")


# What the cut chose three frames after a change.
func _selected_splats() -> int:
	for i in range(3):
		await _frame()
	return int(_stats().get("hlod_selected_splats", -1))


# Parents whose scales cancel out at every tick, but not between two: the splat route cannot draw a world that is stretched along
# one axis. The world then stays at the body's own pose for that frame. It must not leave the route, vanish or be refused.
func _run_scaled_parents() -> bool:
	_restart()
	_moving = true
	_stretching = true
	for i in range(2 * FRAMES_PER_TICK):
		await _frame()
	var before := _stats()
	var stretched := 0
	for i in range(3 * FRAMES_PER_TICK):
		var img := await _frame()
		var rigid := _drawn_world_basis.get_scale().is_equal_approx(Vector3.ONE)
		var codes := _codes(_judge(img, _drawn_between)).filter(func(code: String) -> bool: return not code.begins_with("world"))
		var world_found := _judge(img, _drawn_between if rigid else _drawn_own)
		codes.append_array(_codes(world_found).filter(func(code: String) -> bool: return code.begins_with("world")))
		stretched += int(not rigid and _ahead_px() > 4.0 * BODY_LIMIT_PX)
		if not _check(codes.is_empty(), "scaled parents, frame %d (%s): %s %s" % [i, "rigid" if rigid else "stretched", ", ".join(codes), world_found]):
			return false
	_moving = false
	_stretching = false
	_stretch(1.0)
	var after := _stats()
	_metrics["scaled_parents_stretched_frames"] = stretched
	for key in ["hlod_bundle_builds", "hlod_world_transform_refusals_total"]:
		if not _check(before.has(key) and before[key] == after.get(key), "scaled parents: %s went from %s to %s" % [key, before.get(key), after.get(key)]):
			return false
	return _check(stretched >= FRAMES_PER_TICK, "scaled parents: only %d frames between a stretched pose and a tick's" % stretched)


# Interpolation is switched in the middle of a game. World and effector must be at the body's own pose from the next frame on. The
# mesh is no reference here: Godot leaves it at the pose drawn last until it moves again.
func _judge_switch(label: String) -> bool:
	for i in range(2 * FRAMES_PER_TICK):
		var found := _judge(await _frame(), _drawn_own)
		var codes := _codes(found).filter(func(code: String) -> bool: return not code.begins_with("mesh"))
		if not _check(codes.is_empty(), "%s, frame %d: %s %s" % [label, i, ", ".join(codes), found]):
			return false
	return true


func _run_switch() -> bool:
	_moving = false
	physics_interpolation = false
	_restart()
	if not await _settle("before the switch"):
		return false
	# On, after a move in the same frame.
	_body.position += Vector3(1.4, 0.0, 0.0)
	physics_interpolation = true
	if not await _judge_switch("switched on after a move"):
		return false
	# Off, between two ticks of a moving body.
	_restart()
	_moving = true
	for i in range(3 * FRAMES_PER_TICK):
		await _frame()
	await _next_tick()
	await _frame()
	var ahead := _ahead_px()
	_moving = false
	physics_interpolation = false
	_metrics["switch_off_ahead_px"] = ahead
	if not _check(ahead > 4.0 * BODY_LIMIT_PX, "switched off: the drawn pose is only %f px from the body's own, so this proves nothing" % ahead):
		return false
	return await _judge_switch("switched off between two ticks")


# bake_transform() moves the splats to where the node had put them and sets the node to the identity. That is no movement: the
# baked world must stand still from the first frame on, and so must a child of the node, here the mesh ball. The body is moved
# and turned, not stretched: the route can place the world at such a pose, so nothing else would keep the baked splats from
# being drawn with it once more.
func _run_bake() -> bool:
	physics_interpolation = true
	_moving = false
	_restart()
	_body.position += Vector3(1.2, 0.0, 0.0)
	_body.rotation.y = 4.0 * SWING
	_body.reset_physics_interpolation()
	_mesh.reparent(_world)
	for i in range(3 * FRAMES_PER_TICK):
		await _frame()
	var before := _judge(await _frame(), _drawn_own)
	if not _check(_codes(before).is_empty(), "before the bake: %s" % before):
		return false
	await _between_ticks()
	if not _check(_world.bake_transform() == OK and _world.global_transform.is_equal_approx(Transform3D.IDENTITY), "bake_transform() failed: %s" % _world.global_transform):
		return false
	for i in range(2 * FRAMES_PER_TICK):
		var found := _judge(await _frame(), _drawn_own)
		var codes := _codes(found)
		if i == 0:
			codes.erase("world_shadow_missing") # Another world: casters wait one frame for its bundle (#1545).
		if not _check(codes.is_empty(), "baked between two ticks, frame %d: %s %s" % [i, ", ".join(codes), found]):
			return false
	return true


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		return
	Engine.physics_ticks_per_second = TICKS
	Engine.physics_jitter_fix = 0.0
	ProjectSettings.set_setting("rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled", true)
	ProjectSettings.set_setting("rendering/gaussian_splatting/animation/wind_enabled", false)
	ProjectSettings.emit_signal("settings_changed")
	get_root().size = VIEW
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	RenderingServer.frame_pre_draw.connect(_note_pose)
	_held = GsRuntimeReport.hold_render_thread()
	if _held != null:
		_metrics["render_thread"] = "separate; every frame is drawn after the scripts of the next one"
		get_root().add_child(_held)
	if not await _run_moving("off", false):
		return
	if not await _run_moving("on", true):
		return
	var steps: Dictionary = _metrics["on"]["frames_with_movement"]
	if not _check(steps["mesh"] >= JUDGED_FRAMES * 3 / 4 and steps["world"] >= steps["mesh"] - 2 and steps["hole"] >= steps["mesh"] - 2, "frames with movement: %s" % steps):
		return
	if not await _run_teleport():
		return
	if not await _run_rest():
		return
	if not await _run_hidden():
		return
	if not await _run_hidden_between_ticks():
		return
	if not await _run_property_change():
		return
	if not await _run_animated_settings():
		return
	if not await _run_scaled_parents():
		return
	if not await _run_switch():
		return
	if not await _run_bake():
		return
	if _held != null:
		_metrics["frames_held"] = _held.hold.held
		if not _check(_held.problem().is_empty(), _held.problem()):
			return
	_metrics["world_effector_interpolation_status"] = "passed"
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_scene.queue_free()
	await process_frame
	_report.emit_pass()
	quit(0)
