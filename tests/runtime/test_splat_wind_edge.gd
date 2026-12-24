extends SceneTree

# A splat object whose rest bounds lie outside the image, and wind that sways it into view, judged on the image.
#
# Every node grows its cull bounds by the scene's deformation margin. The scene director caches that margin while objects
# move; one that is too small culls the object although the wind shows it. So many other objects move in every frame.
#
# A green ball hangs just outside the left image edge and is the only splat object near the image. That matters: all
# splat objects of a world share a renderer, and one that is in view has the others drawn with it, whatever their bounds.
# A red twin hangs in a second world with a camera of its own and the same wind, so its place in that image says how far
# the wind moves both in this frame. In every frame the green ball must be in the image when the sway reaches the edge,
# and must not when it does not.
#
# The runner starts this script with --fixed-fps 60 (run_runtime_validation.py).

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Wind Pushes Splats Into View"
const VIEW := Vector2i(640, 480)
const CAMERA_Z := 6.0
const FOV := 45.0
const RADIUS := 0.1
const SIGMA := 0.012
# Metres between the image edge and the ball at rest. The view widens with distance, so the far side of the ball's bounds
# (3 sigma around it) reaches 0.11 m farther in than its middle: at less than that, the ball is not culled at rest.
const OUTSIDE := 0.15
const WIND_STRENGTH := 2.0 # Sways the ball by up to 0.4 m.
const MOVERS := 40
const STILL_FRAMES := 40
const WINDY_FRAMES := 180
const SLACK := 0.03 # Metres of sway around the edge that are not judged: a sliver may be too faint to count.
const TIMEOUT_MSEC := 120_000
const STARTUP_MSEC := 30_000

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"wind_edge_status": "not_started"}
var _deadline := 0
var _failed := false
var _scene: Node3D
var _twin_view: SubViewport
var _edge: GaussianSplatNode3D
var _twin: GaussianSplatNode3D
var _movers: Array[GaussianSplatNode3D] = []
var _clock := 0


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	if _failed:
		return
	_failed = true
	_metrics["wind_edge_status"] = "failed"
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


func _ball(color: Color) -> GaussianSplatAsset:
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colors := PackedFloat32Array()
	var opacities := PackedFloat32Array()
	var count := 1500
	for i in range(count):
		var h := 1.0 - (2.0 * i + 1.0) / count
		var a := i * PI * (3.0 - sqrt(5.0))
		var q := sqrt(1.0 - h * h)
		positions.append_array([RADIUS * q * cos(a), RADIUS * h, RADIUS * q * sin(a)])
		scales.append_array([SIGMA, SIGMA, SIGMA])
		rotations.append_array([0.0, 0.0, 0.0, 1.0])
		colors.append_array([color.r - 0.5, color.g - 0.5, color.b - 0.5])
		opacities.append(6.0)
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(count)
	asset.set_positions(positions)
	asset.set_scales(scales)
	asset.set_rotations(rotations)
	asset.set_sh_dc_coefficients(colors)
	asset.set_opacity_logits(opacities)
	return asset


func _add(parent: Node, asset: GaussianSplatAsset, at: Vector3) -> GaussianSplatNode3D:
	var node := GaussianSplatNode3D.new()
	node.splat_asset = asset
	node.position = at
	parent.add_child(node)
	return node


func _set_wind(node: GaussianSplatNode3D, on: bool) -> void:
	node.set_wind_override_enabled(true)
	node.set_wind_direction(Vector3(1.0, 0.0, 0.0))
	node.set_wind_strength(WIND_STRENGTH)
	node.set_wind_frequency(5.0)
	node.set_wind_enabled(on)


func _half_width() -> float:
	return CAMERA_Z * tan(deg_to_rad(FOV) * 0.5) * VIEW.x / VIEW.y


func _add_view(parent: Node) -> void:
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color.WHITE
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	parent.add_child(world_environment)
	var camera := Camera3D.new()
	camera.fov = FOV
	camera.position = Vector3(0.0, 0.0, CAMERA_Z)
	parent.add_child(camera)
	camera.make_current()


func _build_scene() -> void:
	_scene = Node3D.new()
	get_root().add_child(_scene)
	_add_view(_scene)
	_twin_view = SubViewport.new()
	_twin_view.size = VIEW
	_twin_view.own_world_3d = true
	_twin_view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	_scene.add_child(_twin_view)
	_add_view(_twin_view)
	_edge = _add(_scene, _ball(Color(0.05, 0.95, 0.05)), Vector3(-_half_width() - RADIUS - OUTSIDE, 0.0, 0.0))
	_twin = _add(_twin_view, _ball(Color(0.95, 0.05, 0.05)), Vector3.ZERO)
	_set_wind(_edge, false)
	_set_wind(_twin, false)
	var blue := _ball(Color(0.05, 0.05, 0.95))
	for i in range(MOVERS):
		_movers.append(_add(_scene, blue, Vector3(i * 0.3 + 12.0, 0.0, 0.0)))
		_set_wind(_movers[i], false)


# One frame in which every mover moves, far outside the image.
func _frame() -> Array[Image]:
	_clock += 1
	for i in range(MOVERS):
		_movers[i].position.y = sin(_clock * 0.07 + i)
	await GsRuntimeReport.frame_drawn()
	return [get_root().get_texture().get_image(), _twin_view.get_texture().get_image()]


# Green pixels at the left edge, and how far the twin is from its place at rest, in metres (NAN when it is not there).
func _measure(images: Array[Image]) -> Dictionary:
	var green := 0
	for y in range(int(VIEW.y * 0.35), int(VIEW.y * 0.65)):
		for x in range(40):
			var c := images[0].get_pixel(x, y)
			green += int(c.g > 0.25 and c.g > 2.0 * maxf(c.r, c.b))
	var total := 0.0
	var sum := 0.0
	for y in range(int(VIEW.y * 0.35), int(VIEW.y * 0.65)):
		for x in range(int(VIEW.x * 0.35), int(VIEW.x * 0.65)):
			var c := images[1].get_pixel(x, y)
			if c.r > 0.25 and c.r > 2.0 * maxf(c.g, c.b):
				total += 1.0
				sum += x + 0.5
	return {"green": green, "sway": (sum / total - VIEW.x * 0.5) / (VIEW.x * 0.5) * _half_width() if total > 50.0 else NAN}


# The last frame in which the ball's renderer drew a view.
func _drawn_view_frame() -> int:
	return int(_edge.get_renderer().get_render_stats().get("hlod_instance_view_frame", -1))


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		return
	# The same phase everywhere: the twin's sway is the ball's sway.
	ProjectSettings.set_setting("rendering/gaussian_splatting/animation/wind_enabled", false)
	ProjectSettings.set_setting("rendering/gaussian_splatting/animation/wind_spatial_frequency", 0.0)
	ProjectSettings.emit_signal("settings_changed")
	get_root().size = VIEW
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	_build_scene()
	var good := 0
	while good < 8:
		var m := _measure(await _frame())
		if not _check(Time.get_ticks_msec() < _deadline, "the twin never stood in the middle of the image: %s" % m):
			return
		good = good + 1 if absf(m["sway"]) < 0.01 else 0
	# The premise: at rest the ball is culled and its renderer draws nothing. Otherwise the margin decides nothing here.
	var drawn_at := _drawn_view_frame()
	for i in range(STILL_FRAMES):
		var m := _measure(await _frame())
		if not _check(m["green"] == 0 and absf(m["sway"]) < 0.01, "without wind, frame %d: %s" % [i, m]):
			return
		if not _check(_drawn_view_frame() == drawn_at, "without wind, frame %d: the ball is not culled, so this scene proves nothing" % i):
			return
	_set_wind(_edge, true)
	_set_wind(_twin, true)
	# The renderer has had nothing to draw so far. Wait for its first image of the ball, inside a bound.
	var started := Time.get_ticks_msec()
	while true:
		var seen := int(_measure(await _frame())["green"]) > 0
		# The deadline first: a ball that appears late is a failure, too.
		if not _check(Time.get_ticks_msec() - started < STARTUP_MSEC, "the wind did not bring the ball into the image in time"):
			return
		if seen:
			break
	_metrics["first_seen_msec"] = Time.get_ticks_msec() - started
	# The renderer counts from 0, which is also what a renderer says that has drawn nothing. So look at its second frame.
	_metrics["renderer_frame"] = {"culled": drawn_at, "first_seen": _drawn_view_frame()}
	await _frame()
	if not _check(_drawn_view_frame() > drawn_at, "the counter that said the ball was culled does not move when it is drawn"):
		return
	var shown := 0
	var hidden := 0
	var most := -INF
	var least := INF
	for i in range(WINDY_FRAMES):
		var m := _measure(await _frame())
		var sway: float = m["sway"]
		if not _check(Time.get_ticks_msec() < _deadline and not is_nan(sway), "with wind, frame %d: %s" % [i, m]):
			return
		most = maxf(most, sway)
		least = minf(least, sway)
		_metrics["last"] = {"frame": i, "green": m["green"], "sway_m": sway}
		if sway > OUTSIDE + SLACK:
			shown += 1
			if not _check(m["green"] > 0, "frame %d: the wind moves the ball %f m, into the image, but it is not drawn" % [i, sway]):
				return
		elif sway < 0.0: # Farther out than at rest, where the frames without wind have shown nothing.
			hidden += 1
			if not _check(m["green"] == 0, "frame %d: the ball is in the image at a sway of %f m" % [i, sway]):
				return
	_metrics["frames_pushed_into_view"] = shown
	_metrics["frames_outside"] = hidden
	_metrics["sway_range_m"] = [least, most]
	if not _check(shown >= 30 and hidden >= 30, "the wind did not carry the ball over the edge and back: %d frames in, %d out, %s" % [shown, hidden, _metrics["sway_range_m"]]):
		return
	_metrics["wind_edge_status"] = "passed"
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_scene.queue_free()
	await process_frame
	_report.emit_pass()
	quit(0)
