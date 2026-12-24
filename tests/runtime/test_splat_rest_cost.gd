extends SceneTree

# Splat objects at rest send nothing to the RenderingServer, and every change of one still reaches the image.
#
# Counts work, not time: get_global_stats() of GaussianSplatManager has the instance values that all nodes have sent and the
# camera frustums they have built. Phases: 100 objects at rest, the same while the camera turns, ten of them moving.
# Then one resting object is changed in every way a game changes it. After each change the image must show it, in the
# next frame that is drawn; a value that is no longer sent because a node wrongly thinks it is known would show here.
# Last, the shadow of an object outside the image: it stays when all objects in view are hidden, and in low-processor mode
# it keeps moving in the wind.
#
# GODOTGS_REST_COST_HASHES=1 prints a hash of every image, to compare two builds byte for byte.
# The runner starts this script with --fixed-fps 60 (run_runtime_validation.py).

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Splat Objects At Rest"
const VIEW := Vector2i(640, 480)
const COUNT := 100
const MOVING := 10
const FRAMES := 30
const SHADOW_LUMA := 0.45 # Between the ground in the lamp's light and in ambient light alone.
const SHOWN_WITHIN := 1 # Frames until a change is in the image.
const SHADOW_SHOWN_WITHIN := 2 # A new caster: the caster list is the previous main view's.
const LOW_PROCESSOR_TURNS := 40 # Of the main loop.
const STARTUP_MSEC := 60_000
const TIMEOUT_MSEC := 180_000

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"rest_cost_status": "not_started"}
var _deadline := 0
var _failed := false
var _scene: Node3D
var _camera: Camera3D
var _lamp: OmniLight3D
var _sheep: Array[GaussianSplatNode3D] = [] # The herd at rest, blue.
var _subject: GaussianSplatNode3D # The object that is changed, red.
var _red: GaussianSplatAsset
var _green: GaussianSplatAsset
var _hashes := {}


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	if _failed:
		return
	_failed = true
	_metrics["rest_cost_status"] = "failed"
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


func _ball(color: Color, radius: float) -> GaussianSplatAsset:
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colors := PackedFloat32Array()
	var opacities := PackedFloat32Array()
	var count := 800
	for i in range(count):
		var h := 1.0 - (2.0 * i + 1.0) / count
		var a := i * PI * (3.0 - sqrt(5.0))
		var q := sqrt(1.0 - h * h)
		positions.append_array([radius * q * cos(a), radius * h, radius * q * sin(a)])
		# Coarse enough for the herd's far rows: splats well below a pixel are not drawn.
		scales.append_array([radius * 0.2, radius * 0.2, radius * 0.2])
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


func _build_scene() -> void:
	_scene = Node3D.new()
	get_root().add_child(_scene)
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color(0.35, 0.35, 0.35)
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	_scene.add_child(world_environment)
	_camera = Camera3D.new()
	_scene.add_child(_camera)
	_camera.look_at_from_position(Vector3(0.0, 5.0, 7.0), Vector3(0.0, 0.0, 0.5), Vector3.UP)
	_camera.make_current()
	_lamp = OmniLight3D.new()
	_lamp.position = Vector3(0.0, 4.0, 1.5)
	_lamp.omni_range = 12.0
	_lamp.light_energy = 3.0
	_lamp.shadow_enabled = true
	_scene.add_child(_lamp)
	var ground := MeshInstance3D.new()
	var plane := PlaneMesh.new()
	plane.size = Vector2(30.0, 30.0)
	ground.mesh = plane
	_scene.add_child(ground)
	var blue := _ball(Color(0.1, 0.1, 0.9), 0.08)
	for i in range(COUNT):
		var node := GaussianSplatNode3D.new()
		node.splat_asset = blue
		node.position = Vector3((i % 20) * 0.3 - 2.85, 0.15, -2.5 + (i / 20) * 0.3)
		_scene.add_child(node)
		_sheep.append(node)
	_red = _ball(Color(0.9, 0.05, 0.05), 0.35)
	_green = _ball(Color(0.05, 0.9, 0.05), 0.35)
	_subject = GaussianSplatNode3D.new()
	_subject.splat_asset = _red
	_subject.position = Vector3(0.0, 1.2, 1.5)
	_subject.set_emissive(Color(0.1, 0.0, 0.0))
	_subject.set_cast_shadow(true)
	_scene.add_child(_subject)


func _frame() -> Image:
	await GsRuntimeReport.frame_drawn()
	return get_root().get_texture().get_image()


# Turns of the main loop, in how many of them a frame was drawn, and whether the splats' renderer drew a view in one.
func _turns() -> Dictionary:
	var view := int(_subject.get_renderer().get_render_stats().get("hlod_instance_view_frame", -1))
	var drawn := Engine.get_frames_drawn()
	for i in range(LOW_PROCESSOR_TURNS):
		await process_frame
	return {"drawn": Engine.get_frames_drawn() - drawn, "splats_in_view": int(_subject.get_renderer().get_render_stats().get("hlod_instance_view_frame", -1)) != view}


# The ball hangs above the image and its shadow lies in it. Hiding every object that is in view must not take the shadow away.
func _shadow_from_outside() -> bool:
	_subject.set_wind_strength(0.3)
	_subject.set_wind_enabled(false)
	_subject.position = Vector3(0.0, 3.0, 1.5)
	_camera.fov = 40.0
	_camera.look_at_from_position(Vector3(0.0, 3.0, 8.0), Vector3(0.0, 0.0, 3.0), Vector3.UP)
	var alone := func(seen: Dictionary) -> bool: return seen["red"] == 0 and seen["shadow"] > 50
	if (await _settle("the shadow of a ball outside the image", alone)).is_empty():
		return false
	for node in _sheep:
		node.visible = false
	for i in range(FRAMES):
		var seen := _look(await _frame())
		# The change of the scene itself takes the caster list of one more view, as for a new caster.
		if i >= 2 * SHADOW_SHOWN_WITHIN and not _check(alone.call(seen), "the objects in view are hidden, and %d frames later the shadow is gone: %s" % [i + 1, seen]):
			return false
	return true


# In low-processor mode a frame is drawn only when something asks for it. The ball is the only splat object now, outside the
# image. At rest nothing asks; in the wind its shadow must go on moving.
func _low_processor() -> bool:
	for node in _sheep:
		node.queue_free()
	_sheep.clear()
	_subject.position = Vector3(0.0, 1.0, 1.5)
	if (await _settle("the ball alone", func(seen: Dictionary) -> bool: return seen["red"] > 50)).is_empty():
		return false
	# So that "no splats in view" below is an answer, and not a render stat that is missing or stands still.
	if not _check((await _turns())["splats_in_view"], "the ball is in the image, but hlod_instance_view_frame does not count its views"):
		return false
	_subject.position = Vector3(0.0, 3.0, 1.5)
	if (await _settle("the ball outside the image, alone", func(seen: Dictionary) -> bool: return seen["red"] == 0 and seen["shadow"] > 50)).is_empty():
		return false
	OS.low_processor_usage_mode = true
	await _turns() # What the changes above still ask for.
	var still := await _turns()
	_subject.set_wind_enabled(true)
	await _turns()
	var first := get_root().get_texture().get_image()
	var windy := await _turns()
	var last := get_root().get_texture().get_image()
	OS.low_processor_usage_mode = false
	_metrics["low_processor"] = {"at_rest": still, "in_the_wind": windy}
	return _check(_look(last)["red"] == 0 and _look(last)["shadow"] > 50, "low-processor mode: not a shadow alone in the image: %s" % _look(last)) and \
			_check(not still["splats_in_view"] and not windy["splats_in_view"], "low-processor mode: the renderer draws splats and asks for frames itself: %s" % _metrics["low_processor"]) and \
			_check(still["drawn"] <= 2, "low-processor mode: %d frames drawn in %d turns with everything at rest" % [still["drawn"], LOW_PROCESSOR_TURNS]) and \
			_check(windy["drawn"] >= LOW_PROCESSOR_TURNS / 2, "low-processor mode: the wind moves the shadow, but only %d frames were drawn in %d turns" % [windy["drawn"], LOW_PROCESSOR_TURNS]) and \
			_check(first.get_data() != last.get_data(), "low-processor mode: frames are drawn, but the shadow stands still")


func _work() -> Dictionary:
	var stats: Dictionary = Engine.get_singleton("GaussianSplatManager").get_global_stats()
	return {"sent": int(stats.get("node_instance_values_sent", -1)), "frustums": int(stats.get("node_frustums_built", -1))}


# Where the subject's lamp shadow can be: the ground 1.6 m around the point below it, which is where the lamp hangs, too.
func _shadow_area() -> Rect2i:
	var area := Rect2()
	for corner in [Vector3(-1.6, 0, -0.1), Vector3(1.6, 0, -0.1), Vector3(-1.6, 0, 3.1), Vector3(1.6, 0, 3.1)]:
		var p := _camera.unproject_position(corner)
		area = Rect2(p, Vector2.ZERO) if area == Rect2() else area.expand(p)
	return Rect2i(area).intersection(Rect2i(Vector2i.ZERO, VIEW))


func _is_shadow(c: Color) -> bool:
	return maxf(c.r, maxf(c.g, c.b)) < SHADOW_LUMA and absf(c.r - c.b) < 0.03


# Red and green pixels and their middle, and the pixels of the subject's shadow on the ground.
func _look(img: Image) -> Dictionary:
	var red := 0
	var green := 0
	var middle := Vector2.ZERO
	var dark := 0
	var area := _shadow_area()
	for y in range(0, VIEW.y, 2):
		for x in range(0, VIEW.x, 2):
			var c := img.get_pixel(x, y)
			if c.r > 0.2 and c.r > 1.6 * maxf(c.g, c.b):
				red += 1
				middle += Vector2(x, y)
			elif c.g > 0.2 and c.g > 1.6 * maxf(c.r, c.b):
				green += 1
				middle += Vector2(x, y)
			elif area.has_point(Vector2i(x, y)) and _is_shadow(c):
				dark += 1
	return {"red": red, "green": green, "middle": middle / maxf(1.0, red + green), "shadow": dark}


func _hash(label: String, img: Image) -> void:
	if OS.get_environment("GODOTGS_REST_COST_HASHES") == "1":
		_hashes[label] = String.num_uint64(hash(img.get_data()), 16)


func _settle(label: String, wanted: Callable) -> Dictionary:
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	var good := 0
	var seen := {}
	while good < 8:
		seen = _look(await _frame())
		if not _check(Time.get_ticks_msec() < limit, "%s: not reached before the deadline, last %s" % [label, seen]):
			return {}
		good = good + 1 if wanted.call(seen) else 0
	return seen


# FRAMES frames; returns the work of the phase and the number of different images. `step` runs before each frame.
func _phase(label: String, step: Callable) -> Dictionary:
	var before := _work()
	var images := {}
	for i in range(FRAMES):
		step.call(i)
		var img := await _frame()
		images[hash(img.get_data())] = true
		_hash("%s_%02d" % [label, i], img)
	var after := _work()
	var work := {"sent": after["sent"] - before["sent"], "frustums": after["frustums"] - before["frustums"], "frames": FRAMES, "images": images.size()}
	_metrics[label] = work
	return work


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		return
	get_root().size = VIEW
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	ProjectSettings.set_setting("rendering/gaussian_splatting/animation/wind_enabled", false)
	ProjectSettings.emit_signal("settings_changed")
	_build_scene()
	var rest := await _settle("startup", func(seen: Dictionary) -> bool: return seen["red"] > 300 and seen["shadow"] > 50)
	if rest.is_empty() or not _check(_work()["sent"] > COUNT and _work()["frustums"] > 0, "the work counters do not count: %s" % _work()):
		return

	var work := await _phase("rest", func(_i: int) -> void: pass)
	if not _check(work["sent"] == 0, "%d objects at rest sent %d instance values in %d frames" % [COUNT + 1, work["sent"], FRAMES]):
		return
	if not _check(work["images"] == 1, "nothing moved, but %d different images" % work["images"]):
		return
	if not _check(work["frustums"] <= 2 * FRAMES, "one camera, but %d frustums built in %d frames" % [work["frustums"], FRAMES]):
		return
	work = await _phase("camera", func(i: int) -> void: _camera.rotate_y(0.002 if i % 2 == 0 else -0.002))
	if not _check(work["sent"] == 0 and work["frustums"] <= 2 * FRAMES, "a turning camera cost %s" % work):
		return
	# The movers are in the image, or the frames below would prove nothing.
	var still := await _frame()
	for k in range(MOVING):
		var c := still.get_pixelv(Vector2i(_camera.unproject_position(_sheep[k].position)))
		if not _check(c.b > 0.4 and c.b > 2.0 * c.r, "the resting object %d is not in the image: %s" % [k, c]):
			return
	work = await _phase("moving", func(i: int) -> void:
		for k in range(MOVING):
			_sheep[k].position.y = 0.15 + 0.05 * sin(i * 0.3 + k))
	if not _check(work["images"] == FRAMES, "%d moving objects made only %d different images in %d frames" % [MOVING, work["images"], FRAMES]):
		return
	if not _check(work["sent"] > 0 and work["sent"] <= MOVING * FRAMES, "%d moving objects sent %d instance values in %d frames" % [MOVING, work["sent"], FRAMES]):
		return

	# Every change of the resting object, and what the next image must show.
	var shown := func(seen: Dictionary) -> bool: return seen["red"] > 300
	var gone := func(seen: Dictionary) -> bool: return seen["red"] == 0 and seen["green"] == 0
	var at: Vector2 = rest["middle"]
	var second_view := SubViewport.new()
	second_view.own_world_3d = true
	second_view.size = Vector2i(64, 64)
	_scene.add_child(second_view)
	var parent := Node3D.new()
	_scene.add_child(parent)
	var changes := [
		["hide", func() -> void: _subject.visible = false, gone],
		["show", func() -> void: _subject.visible = true, shown],
		["move", func() -> void: _subject.position.x += 1.0, func(seen: Dictionary) -> bool: return seen["middle"].x > at.x + 40.0],
		["move back", func() -> void: _subject.position.x -= 1.0, func(seen: Dictionary) -> bool: return seen["middle"].distance_to(at) < 2.0],
		["shrink", func() -> void: _subject.scale = Vector3.ONE * 0.5, func(seen: Dictionary) -> bool: return seen["red"] > 50 and seen["red"] < rest["red"] * 0.4],
		["grow back", func() -> void: _subject.scale = Vector3.ONE, func(seen: Dictionary) -> bool: return absi(seen["red"] - rest["red"]) < 20],
		["no shadow", func() -> void: _subject.set_cast_shadow(false), func(seen: Dictionary) -> bool: return seen["shadow"] < rest["shadow"] * 0.2],
		["shadow", func() -> void: _subject.set_cast_shadow(true), func(seen: Dictionary) -> bool: return seen["shadow"] > rest["shadow"] * 0.8],
		["other asset", func() -> void: _subject.splat_asset = _green, func(seen: Dictionary) -> bool: return seen["green"] > 300 and seen["red"] == 0],
		["first asset", func() -> void: _subject.splat_asset = _red, func(seen: Dictionary) -> bool: return seen["red"] > 300 and seen["green"] == 0],
		["too far", func() -> void: _subject.set_max_render_distance(1.0), gone],
		["near again", func() -> void: _subject.set_max_render_distance(1000.0), shown],
		["leave the tree", func() -> void: _scene.remove_child(_subject), gone],
		["enter elsewhere", func() -> void: parent.add_child(_subject), shown],
		["other world", func() -> void: _subject.reparent(second_view), gone],
		["world again", func() -> void: _subject.reparent(_scene), shown],
	]
	var frames_needed := {}
	for change in changes:
		(change[1] as Callable).call()
		var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
		var seen := {}
		var needed := 0
		while true:
			var img := await _frame()
			needed += 1
			_hash("%s_%02d" % [change[0], needed], img)
			seen = _look(img)
			# The deadline first: an image that is right but late is a failure, too.
			if not _check(Time.get_ticks_msec() < limit, "%s: the image did not show it in time, last %s" % [change[0], seen]):
				return
			if (change[2] as Callable).call(seen):
				break
		frames_needed[change[0]] = needed
		_metrics["frames_until_shown"] = frames_needed
		var bound := SHADOW_SHOWN_WITHIN if change[0] == "shadow" else SHOWN_WITHIN
		if not _check(needed <= bound, "%s: in the image after %d frames, not within %d" % [change[0], needed, bound]):
			return
		# And the new state is at rest again.
		for i in range(6):
			_hash("%s_after_%d" % [change[0], i], await _frame())
		var before := _work()
		for i in range(4):
			await _frame()
		if not _check(_work()["sent"] == before["sent"], "after '%s' the object keeps sending: %d values in 4 frames" % [change[0], _work()["sent"] - before["sent"]]):
			return

	# A resting caster that the wind moves: the lamp's shadow follows, although nothing is sent for the object.
	_subject.set_wind_override_enabled(true)
	_subject.set_wind_direction(Vector3(1.0, 0.0, 0.0))
	_subject.set_wind_strength(2.0)
	_subject.set_wind_frequency(5.0)
	_subject.set_wind_enabled(true)
	for i in range(4):
		await _frame()
	var before := _work()
	var left := INF
	var right := -INF
	for i in range(60):
		var img := await _frame()
		_hash("wind_%02d" % i, img)
		var x := _shadow_middle(img)
		if not _check(not is_nan(x), "wind, frame %d: the shadow is missing" % i):
			return
		left = minf(left, x)
		right = maxf(right, x)
	_metrics["wind"] = {"shadow_sway_px": right - left, "sent": _work()["sent"] - before["sent"]}
	if not _check(right - left > 10.0, "the wind moves the ball, but its lamp shadow moves only %f px" % (right - left)):
		return
	if not _check(_metrics["wind"]["sent"] == 0, "wind on a resting object sent %d instance values" % _metrics["wind"]["sent"]):
		return
	if not await _shadow_from_outside():
		return
	if not await _low_processor():
		return
	if not _hashes.is_empty():
		_metrics["hashes"] = _hashes
	_metrics["rest_cost_status"] = "passed"
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_scene.queue_free()
	await process_frame
	_report.emit_pass()
	quit(0)


func _shadow_middle(img: Image) -> float:
	var sum := 0.0
	var total := 0
	var area := _shadow_area()
	for y in range(area.position.y, area.end.y, 2):
		for x in range(area.position.x, area.end.x, 2):
			if _is_shadow(img.get_pixel(x, y)):
				sum += x
				total += 1
	return sum / total if total > 20 else NAN
