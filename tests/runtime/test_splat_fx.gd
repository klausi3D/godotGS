extends SceneTree

# Run with --path tests/runtime/splat_fx --fixed-fps 60 --script <absolute path to this file>.
# -- freeze keeps the star still and must fail the first moving image.
const GsRuntimeReport := preload("gs_runtime_report.gd")
const VIEW := Vector2i(768, 576)
const STARTUP_MS := 30000
const COUNT := 32
var _report := GsRuntimeReport.new("Splat Star")
var _metrics := {}
var _camera: Camera3D
var _star: Node3D
var _player: AnimationPlayer
var _sparks: Array[GaussianSplatNode3D] = []
var _images := OS.get_environment("GODOTGS_FX_IMAGES")
var _control := OS.get_cmdline_user_args()


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	quit(1)


# A quarter of the outline goes from the long horizontal tip through
# the shorter diagonal tip to the vertical tip. Work in the XY plane,
# independent of the scene's node transforms and animation samples.
func _points(fraction: float) -> PackedVector2Array:
	var corners := [Vector2(1.2, 0), Vector2.from_angle(PI / 8) * 0.47,
			Vector2.ONE.normalized() * 0.92, Vector2.from_angle(3 * PI / 8) * 0.47, Vector2(0, 1.2)]
	var radii := PackedFloat32Array([2.05, 1.56, 1.82, 1.37])
	var points := PackedVector2Array()
	for quarter in 4:
		for i in 8:
			var a: Vector2 = corners[i >> 1]
			var b: Vector2 = corners[(i + 1) >> 1]
			var scattered := Vector2.from_angle(i * PI / 16) * radii[i % 4]
			var point := ((a + b) * 0.5).lerp(scattered, fraction)
			var twist := PI / 12 if fraction == 0.5 else 0.0
			point = point.rotated(quarter * PI / 2 + twist)
			points.append(_camera.unproject_position(Vector3(point.x, point.y, 0)))
	return points


func _pool_drawn() -> bool:
	var renderer := _sparks[0].get_renderer()
	if renderer == null:
		return false
	var stats := renderer.get_render_stats()
	var drawn: Dictionary = stats.get("object_drawn_splats_by_instance", {})
	if drawn.size() != COUNT or stats.get("hlod_instance_assets") != 1 \
			or stats.get("hlod_instance_region_records") != 1 or stats.get("dropped_sources") != 0:
		return false
	for spark in _sparks:
		if drawn.get(spark.get_instance_id()) != 1:
			return false
	return true


func _patch(image: Image, point: Vector2) -> Color:
	var total := Color(0, 0, 0, 0)
	var center := Vector2i(point)
	for y in range(center.y - 2, center.y + 3):
		for x in range(center.x - 2, center.x + 3):
			total += image.get_pixel(x, y)
	return total / 25.0


# At either halfway pose, a one-step error moves the four long tips
# 0.85 m * 120 px/m / 60 = 1.7 px radially. Compare their red centroids
# to the intended tip positions, including the half-pixel sample offset.
func _tip_error(image: Image, points: PackedVector2Array) -> float:
	var error := 0.0
	for i in range(0, COUNT, 8):
		var expected := points[i]
		var center := Vector2i(expected)
		var total := Vector2.ZERO
		var weight := 0.0
		for y in range(center.y - 14, center.y + 15):
			for x in range(center.x - 14, center.x + 15):
				var red := maxf(0.0, image.get_pixel(x, y).r - 0.35)
				total += red * Vector2(x + 0.5, y + 0.5)
				weight += red
		if weight == 0:
			return VIEW.x
		error = maxf(error, expected.distance_to(total / weight))
	return error


func _sample(image: Image, fraction: float) -> Dictionary:
	var lit := 0
	var dark := 0
	var green := 0.0
	var points := _points(fraction)
	for point in points:
		var color := _patch(image, point)
		if color.r > 0.35 and color.r > color.b:
			lit += 1
		green += color.g
	# All eight tips should have left their old locations. Test the outer
	# tips instead during the middle pose and on return.
	var absent := _points(0.0 if fraction == 1.0 else 1.0)
	for i in range(0, COUNT, 4):
		if _patch(image, absent[i]).r < 0.12:
			dark += 1
	var sample := {"lit": lit, "dark": dark, "green": green / COUNT, "drawn": _pool_drawn()}
	if fraction == 0.5:
		sample["tip_error_px"] = _tip_error(image, points)
	return sample


func _capture(label: String, fraction: float, warmup := false) -> bool:
	var deadline := Time.get_ticks_msec() + STARTUP_MS
	while Time.get_ticks_msec() < deadline:
		await GsRuntimeReport.frame_drawn()
		var image := root.get_texture().get_image()
		if image == null or image.is_empty() or image.get_size() != VIEW:
			_fail("Missing or incorrectly sized viewport image")
			return false
		var sample := _sample(image, fraction)
		_metrics[label] = sample
		var ok: bool = sample["lit"] == COUNT and sample["dark"] == 8 and sample["drawn"]
		if fraction == 0.5 and sample["tip_error_px"] > 0.8:
			ok = false
		if warmup and not ok:
			continue
		if not _images.is_empty() and image.save_png(_images.path_join(label + ".png")) != OK:
			_fail("Cannot save " + label)
			return false
		if Time.get_ticks_msec() >= deadline:
			break
		if not ok:
			_fail("Wrong splat count or pixel pattern at " + label)
			return false
		_report.ok()
		return true
	_fail("Timed out waiting for 32 drawn splats and the expected image at " + label)
	return false


func _run() -> void:
	if not _control.is_empty() and _control != PackedStringArray(["freeze"]) and _control != PackedStringArray(["lag"]):
		_fail("Expected no argument, freeze or lag")
		return
	if RenderingServer.get_rendering_device() == null or DisplayServer.get_name() == "headless":
		_fail("Native RenderingDevice and display required")
		return
	if not _images.is_empty() and DirAccess.make_dir_recursive_absolute(_images) != OK:
		_fail("Cannot create image directory")
		return
	var scene := load("res://demo.tscn") as PackedScene
	if scene == null:
		_fail("Cannot load demo")
		return
	var demo := scene.instantiate()
	root.add_child(demo)
	_camera = demo.get_node_or_null("Camera") as Camera3D
	_star = demo.get_node_or_null("Star") as Node3D
	_player = demo.get_node_or_null("Star/AnimationPlayer") as AnimationPlayer
	if _star == null or _camera == null or _player == null or not _player.is_playing() \
			or _player.current_animation != "scatter":
		_fail("Expected the demo camera and an autoplaying scatter clip")
		return
	for child in _star.get_children():
		if child is GaussianSplatNode3D:
			_sparks.append(child)
	if _sparks.size() != COUNT:
		_fail("Expected 32 splat nodes")
		return
	_player.pause()
	_player.seek(0.0, true)
	if not await _capture("start", 0.0, true):
		return
	# Each seek has exactly one draw. Retrying here would hide a stale frame.
	for step in [["out", 1.0, 0.5], ["spread", 2.0, 1.0], ["back", 3.0, 0.5], ["return", 3.75, 0.0]]:
		var time: float = step[1]
		_player.seek(time - 1.0 / 60.0 if _control.has("lag") else time, true)
		if _control.has("freeze"):
			_star.set("progress", 0.0)
		if not await _capture(step[0], step[2]):
			return
	var dim: float = _metrics.start.green
	var mid: float = _metrics.out.green
	var peak: float = _metrics.spread.green
	if mid < dim + 0.04 or peak < mid + 0.04 or absf(mid - _metrics.back.green) > 0.02 \
			or absf(dim - _metrics["return"].green) > 0.02:
		_fail("The green emission ramp did not brighten and reverse")
		return
	_report.ok()
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_report.emit_pass()
	quit(0)
