extends SceneTree

# A splat object and a mesh on the same moving body, with Godot's physics interpolation, judged on the image.
#
# A body carries a red mesh ball and a green splat ball and is moved and turned in physics ticks only, 10 per second,
# while 60 frames per second are drawn. The camera looks straight down; both balls cast their shadow on a mesh floor.
# In every judged frame the red ball, the green ball and both shadows must be where the body's interpolated pose puts
# them. The mesh is the reference: it runs through the same judge, so the judge is known to be right about the pose.
#
# Phases: interpolation off, on, wind on the splats, teleport with reset_physics_interpolation(), rest, a body that
# moves while the splats are hidden, their shadow switched off, interpolation switched on and off while the scene runs, and
# a script that moves the body in RenderingServer.frame_pre_draw.
# Control: the pose of the last tick, which is where a node that ignores interpolation draws, must be red in the judge.
#
# The runner starts this script with --fixed-fps 60 (run_runtime_validation.py): 6 frames are exactly one tick.
# GODOTGS_PHYSICS_INTERPOLATION_IMAGES=<dir> writes images for a person to look at.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Splats Follow Physics Interpolation"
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
const MESH_AT := Vector3(0.0, HEIGHT, -1.6)
const SPLAT_AT := Vector3(0.0, HEIGHT, 0.6)
const SUN := Vector3(0.0, -1.0, 1.0) # A shadow falls HEIGHT metres below its ball in the image.
const SPEED := 1.5 # Metres per second: 0.15 m or about 17 px per tick.
const TURN := 0.6 # Radians per second.
const START_X := -1.6
const WIND := Vector3(0.0, 0.0, 1.0) # Across the movement, so it cannot be taken for a late pose.

const BODY_LIMIT_PX := 0.5
# The splats' shadow edge is as wide as their sigma and the shadow map's texel; the mesh's shadow is judged with the same.
const SHADOW_LIMIT_PX := 2.0
const WINDOW := 0.62 # Metres around the expected place in which a ball or a shadow is searched: more than one tick away.

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"physics_interpolation_status": "not_started"}
var _deadline := 0
var _failed := false
var _scene: Node3D
var _camera: Camera3D
var _body: AnimatableBody3D
var _drawn_own: Transform3D # _note_pose()
var _drawn_between: Transform3D
var _drawn_casts := true
var _drop_shadow := false
var _held: GsRuntimeReport.HeldViewport # With a render thread every frame is drawn late, see there.
var _mesh: MeshInstance3D
var _splats: GaussianSplatNode3D
var _moving := false
var _floor := 1.0


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	if _failed:
		return
	_failed = true
	_metrics["physics_interpolation_status"] = "failed"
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


func _build_asset() -> GaussianSplatAsset:
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colors := PackedFloat32Array()
	var opacities := PackedFloat32Array()
	var count := 6000
	for i in range(count): # Even spacing on a sphere: the silhouette is centred on the node.
		var h := 1.0 - (2.0 * i + 1.0) / count
		var a := i * PI * (3.0 - sqrt(5.0))
		var q := sqrt(1.0 - h * h)
		var p := Vector3(q * cos(a), h, q * sin(a)) * (RADIUS - SPLAT_SIGMA)
		positions.append_array([p.x, p.y, p.z])
		scales.append_array([SPLAT_SIGMA, SPLAT_SIGMA, SPLAT_SIGMA])
		rotations.append_array([0.0, 0.0, 0.0, 1.0])
		colors.append_array([-0.45, 0.45, -0.45])
		opacities.append(6.0)
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(count)
	asset.set_positions(positions)
	asset.set_scales(scales)
	asset.set_rotations(rotations)
	asset.set_sh_dc_coefficients(colors)
	asset.set_opacity_logits(opacities)
	return asset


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
	_splats = GaussianSplatNode3D.new()
	_splats.splat_asset = _build_asset()
	_splats.position = SPLAT_AT
	_splats.set_emissive(Color(0.0, 0.6, 0.0)) # The side the ball shades itself stays green: the whole outline is measured.
	_splats.set_cast_shadow(true)
	_splats.set_wind_override_enabled(true)
	_splats.set_wind_enabled(false)
	_splats.set_wind_direction(WIND)
	_splats.set_wind_strength(1.0)
	_splats.set_wind_frequency(5.0)
	_body.add_child(_splats)
	_restart()
	physics_frame.connect(_tick)


func _restart() -> void:
	_body.position = Vector3(START_X, 0.0, 0.0)
	_body.rotation = Vector3.ZERO
	_body.reset_physics_interpolation()


func _tick() -> void:
	if _moving:
		_body.position.x += SPEED / TICKS
		_body.rotation.y = 0.25 * sin(TURN * TAU * (_body.position.x - START_X) / SPEED)
	if _drop_shadow:
		_splats.set_cast_shadow(false)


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
		_drawn_casts = _splats.get_cast_shadow()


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


# How far each of the four shapes is from where `pose` puts it, in pixels.
func _judge(img: Image, pose: Transform3D) -> Dictionary:
	var result := {}
	for item in [["mesh", 0, MESH_AT], ["splats", 1, SPLAT_AT]]:
		var channel: int = item[1]
		var at: Vector3 = pose * (item[2] as Vector3)
		var body = _centroid(img, at, func(c: Color) -> float: return (c[channel] - c[1 - channel] - 0.1) * 8.0)
		var shadow = _centroid(img, _floor_point(at), func(c: Color) -> float:
			var spread := maxf(c.r, maxf(c.g, c.b)) - minf(c.r, minf(c.g, c.b))
			return 0.0 if spread > 0.05 else (0.8 * _floor - c.g) / (0.3 * _floor))
		result[item[0]] = null if body == null else (body as Vector2) - _camera.unproject_position(at)
		result[item[0] + "_shadow"] = null if shadow == null else (shadow as Vector2) - _camera.unproject_position(_floor_point(at))
	return result


# The codes of everything out of place.
func _codes(found: Dictionary) -> Array:
	var codes := []
	for key in found:
		if found[key] == null:
			codes.append(key + "_missing")
		elif (found[key] as Vector2).length() > (SHADOW_LIMIT_PX if (key as String).ends_with("_shadow") else BODY_LIMIT_PX):
			codes.append(key + "_off")
	return codes


func _stats() -> Dictionary:
	return _splats.get_renderer().get_render_stats()


func _save(img: Image, name: String) -> void:
	var dir := OS.get_environment("GODOTGS_PHYSICS_INTERPOLATION_IMAGES")
	if not dir.is_empty():
		img.save_png(dir.path_join("splat_physics_interpolation_%s.png" % name))


func _settle(label: String) -> bool:
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	var good := 0
	var last := {}
	while good < SETTLE_FRAMES:
		var img := await _frame()
		_floor = img.get_pixel(VIEW.x / 2, 20).g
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
	var worst := {"mesh": 0.0, "splats": 0.0, "mesh_shadow": 0.0, "splats_shadow": 0.0}
	var steps := {"mesh": 0, "splats": 0}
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
		for item in [["mesh", MESH_AT], ["splats", SPLAT_AT]]:
			var at: Vector2 = _camera.unproject_position(pose * (item[1] as Vector3)) + (found[item[0]] as Vector2)
			if last.has(item[0]) and at.distance_to(last[item[0]]) > 0.5:
				steps[item[0]] += 1
			last[item[0]] = at
		if interpolated and _codes(_judge(img, _drawn_own)).has("splats_off"):
			tick_pose_red += 1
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


# The body moves on one axis, so the wind on the other says that it blows, and the first that the object is in place.
func _run_wind() -> bool:
	_moving = false
	_restart()
	_splats.set_wind_enabled(true)
	for i in range(3 * FRAMES_PER_TICK):
		await _frame()
	_moving = true
	var sway := []
	var worst := 0.0
	for i in range(8 * FRAMES_PER_TICK):
		var img := await _frame()
		var found := _judge(img, _drawn_between)
		if not _check(found["splats"] != null, "wind: the splats are missing in frame %d" % i):
			return false
		sway.append((found["splats"] as Vector2).y)
		worst = maxf(worst, absf((found["splats"] as Vector2).x))
	_splats.set_wind_enabled(false)
	_metrics["wind"] = {"sway_range_px": sway.max() - sway.min(), "along_movement_worst_px": worst}
	return _check(sway.max() - sway.min() > 4.0, "wind: no sway: %f px" % (sway.max() - sway.min())) and \
			_check(worst <= BODY_LIMIT_PX, "wind: the splats leave the interpolated pose by %f px" % worst)


# After reset_physics_interpolation() nothing may be drawn between the old and the new place.
func _run_teleport() -> bool:
	_moving = true
	_restart()
	for i in range(4 * FRAMES_PER_TICK + 2):
		await _frame()
	_moving = false
	_body.position += Vector3(1.4, 0.0, 0.4)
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


# Hidden nodes get no interpolated updates: shown again, the splats must be at the new place at once.
func _run_hidden() -> bool:
	_splats.visible = false
	_moving = true
	for i in range(4 * FRAMES_PER_TICK):
		await _frame()
	_moving = false
	for i in range(3 * FRAMES_PER_TICK):
		await _frame()
	_splats.visible = true
	for i in range(3):
		var img := await _frame()
		var codes := _codes(_judge(img, _drawn_own))
		if i == 0:
			# The caster list is the previous main view's, so a node shown again has no shadow in its first frame. That is
			# so without interpolation and without movement, too.
			codes.erase("splats_shadow_missing")
		if not _check(codes.is_empty(), "shown again after moving hidden, frame %d: %s" % [i, ", ".join(codes)]):
			return false
	return true


# The only splat object with a shadow gives it up in a physics tick. The frame that a render thread is drawing at that moment
# still has the shadow, and the next one does not.
func _run_shadow_off() -> bool:
	await _next_tick()
	_drop_shadow = true
	var without := 0
	for i in range(2 * FRAMES_PER_TICK):
		var codes := _codes(_judge(await _frame(), _drawn_own))
		var expected := [] if _drawn_casts else ["splats_shadow_missing"]
		without += int(not _drawn_casts)
		if not _check(codes == expected, "shadow switched off, frame %d: %s, expected %s" % [i, codes, expected]):
			return false
	_drop_shadow = false
	if not _check(without >= FRAMES_PER_TICK and without < 2 * FRAMES_PER_TICK, "shadow switched off: %d frames without it" % without):
		return false
	_splats.set_cast_shadow(true)
	for i in range(3):
		await _frame()
	return true


# A script that moves things in the last moment before a frame is drawn, and waits for it in _process(): it connects anew in
# every frame, after _ready() and the deferred calls of the frame are long over.
class MovedBeforeDraw extends Node:
	var body: Node3D
	var parts: Array
	var pose: Transform3D # Of the frame that was ordered last.
	var moves := 0

	func _process(_delta: float) -> void:
		await RenderingServer.frame_pre_draw
		if not is_inside_tree():
			return
		moves += 1
		body.position.x = START_X + 0.1 * (moves % 20)
		for part in parts:
			part.force_update_transform()
		pose = body.global_transform


# The splats and the mesh are at the pose of the same frame.
func _run_moved_before_draw() -> bool:
	physics_interpolation = false
	_moving = false
	_restart()
	var script := MovedBeforeDraw.new()
	script.body = _body
	script.parts = [_mesh, _splats]
	_scene.add_child(script)
	for i in range(2 * FRAMES_PER_TICK):
		await _frame()
	for i in range(4 * FRAMES_PER_TICK):
		var found := _judge(await _frame(), script.pose)
		if not _check(_codes(found).is_empty(), "moved in frame_pre_draw, frame %d: %s %s" % [i, ", ".join(_codes(found)), found]):
			return false
	if not _check(script.moves >= 6 * FRAMES_PER_TICK - 1, "moved in frame_pre_draw: only %d moves" % script.moves):
		return false
	script.queue_free()
	return true


# Interpolation is switched in the middle of a game. The splats must be at the body's own pose from the next frame on. The
# mesh is no reference here: Godot leaves it at the pose drawn last until it moves again.
func _judge_switch(label: String) -> bool:
	for i in range(2 * FRAMES_PER_TICK):
		var found := _judge(await _frame(), _drawn_own)
		var codes := _codes(found).filter(func(code: String) -> bool: return code.begins_with("splats"))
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
	_body.position += Vector3(1.4, 0.0, 0.4)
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
	var drawn := _camera.unproject_position(_drawn_between * SPLAT_AT)
	var ahead := _camera.unproject_position(_drawn_own * SPLAT_AT).distance_to(drawn)
	_moving = false
	physics_interpolation = false
	_metrics["switch_off_ahead_px"] = ahead
	if not _check(ahead > 4.0 * BODY_LIMIT_PX, "switched off: the drawn pose is only %f px from the body's own, so this proves nothing" % ahead):
		return false
	return await _judge_switch("switched off between two ticks")


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		return
	Engine.physics_ticks_per_second = TICKS
	Engine.physics_jitter_fix = 0.0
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
	if not _check(steps["mesh"] >= JUDGED_FRAMES * 3 / 4 and steps["splats"] >= steps["mesh"], "the splats moved in %d frames, the mesh in %d" % [steps["splats"], steps["mesh"]]):
		return
	if not await _run_wind():
		return
	if not await _run_teleport():
		return
	if not await _run_rest():
		return
	if not await _run_hidden():
		return
	if not await _run_shadow_off():
		return
	if not await _run_switch():
		return
	if not await _run_moved_before_draw():
		return
	if _held != null:
		_metrics["frames_held"] = _held.hold.held
		if not _check(_held.problem().is_empty(), _held.problem()):
			return
	_metrics["physics_interpolation_status"] = "passed"
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_scene.queue_free()
	await process_frame
	_report.emit_pass()
	quit(0)
