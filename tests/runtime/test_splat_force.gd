extends SceneTree

const GsRuntimeReport := preload("gs_runtime_report.gd")
const VIEW := Vector2i(768, 576)
const AXES := [Vector3.RIGHT, Vector3.UP, Vector3.LEFT, Vector3.DOWN]
const STARTUP_MS := 30000
var _report := GsRuntimeReport.new("Splat Star Force")
var _metrics := {}
var _camera: Camera3D
var _field: SphereEffector3D
var _images := OS.get_environment("GODOTGS_FX_IMAGES")


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	quit(1)


func _patch(image: Image, position: Vector3) -> Color:
	var center := Vector2i(_camera.unproject_position(position))
	var total := Color(0, 0, 0, 0)
	for y in range(center.y - 2, center.y + 3):
		for x in range(center.x - 2, center.x + 3):
			total += image.get_pixel(x, y)
	return total / 25.0


func _measure(image: Image, pushed: int) -> Dictionary:
	# The sphere centre is 0.10 m behind the tip. With linear falloff
	# the tip moves 0.60 * (1 - 0.10 / 0.25) = 0.36 m, or 43.2 pixels.
	var tips := 0
	var vacated := 0
	var blue := 0
	for i in 4:
		var axis: Vector3 = AXES[i]
		var tangent: Vector3 = AXES[(i + 1) % 4]
		var tip := _patch(image, axis * (1.56 if i == pushed else 1.2))
		var empty := _patch(image, axis * (1.2 if i == pushed else 1.56))
		# This spark is only 0.18 m from the active sphere centre.
		# Without the scope restriction it would move another 0.168 m.
		var control := _patch(image, axis * 1.1 + tangent * 0.18)
		if tip.r > 0.35 and tip.r > tip.b:
			tips += 1
		if empty.r < 0.12:
			vacated += 1
		if control.b > 0.35 and control.b > control.r:
			blue += 1
	return {"tips": tips, "vacated": vacated, "controls": blue, "enabled": _field.enabled,
			"visible": _field.visible, "scope": _field.scope_mode}


func _check(label: String, pushed: int, warmup := false) -> bool:
	var deadline := Time.get_ticks_msec() + STARTUP_MS
	while Time.get_ticks_msec() < deadline:
		await GsRuntimeReport.frame_drawn()
		var image := root.get_texture().get_image()
		if image == null or image.is_empty() or image.get_size() != VIEW:
			_fail("Missing or incorrectly sized viewport image")
			return false
		var sample := _measure(image, pushed)
		_metrics[label] = sample
		var ok: bool = sample.tips == 4 and sample.vacated == 4 and sample.controls == 4
		if warmup and not ok:
			continue
		if not _images.is_empty() and image.save_png(_images.path_join(label + ".png")) != OK:
			_fail("Cannot save " + label)
			return false
		if Time.get_ticks_msec() >= deadline:
			break
		if not ok:
			_fail("Unexpected displacement or control colour at " + label)
			return false
		_report.ok()
		return true
	_fail("Timed out waiting for the field image at " + label)
	return false


func _run() -> void:
	var args := OS.get_cmdline_user_args()
	if not args.is_empty() and args != PackedStringArray(["hide"]) and args != PackedStringArray(["world"]):
		_fail("Expected no argument, hide or world")
		return
	if RenderingServer.get_rendering_device() == null or DisplayServer.get_name() == "headless":
		_fail("Native RenderingDevice and display required")
		return
	if not _images.is_empty() and DirAccess.make_dir_recursive_absolute(_images) != OK:
		_fail("Cannot create image directory")
		return
	var scene := load("res://field.tscn") as PackedScene
	if scene == null:
		_fail("Cannot load field demo")
		return
	var demo := scene.instantiate()
	root.add_child(demo)
	demo.set_process(false)
	_camera = demo.get_node_or_null("Demo/Camera") as Camera3D
	_field = demo.get_node_or_null("Push") as SphereEffector3D
	if _camera == null or _field == null or not _field.enabled or not demo.has_method("set_angle"):
		_fail("Missing camera or active moving field")
		return
	_field.enabled = false
	demo.call("set_angle", 0.0)
	if not await _check("rest", -1, true):
		return
	if args.has("world"):
		_field.scope_mode = SphereEffector3D.SCOPE_WORLD
	_field.enabled = true
	if not await _check("east", 0):
		return
	# Drive the actual orbit callback through one quarter of its period.
	demo.call("_process", 2.0)
	if not await _check("north", 1):
		return
	_field.hide()
	if not await _check("hidden", 1):
		return
	if not _metrics.north.visible or not _metrics.north.enabled or _metrics.hidden.visible or not _metrics.hidden.enabled:
		_fail("Expected the active sphere to change from visible to hidden")
		return
	_report.ok()
	if not args.has("hide"):
		_field.enabled = false
	if not await _check("returned", -1):
		return
	# The hide control deliberately leaves the sphere enabled. Only its
	# displaced pixels should fail the return check above.
	if _metrics.returned.visible or _metrics.returned.enabled != args.has("hide"):
		_fail("Unexpected field flags after the return attempt")
		return
	_report.ok()
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_report.emit_pass()
	quit(0)
