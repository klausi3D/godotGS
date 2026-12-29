extends SceneTree

# #1554. The centre is beyond BOTH the top and the right plane. One sigma
# along the long axis towards the viewer's lower left, the 10:1 sheet is
# inside the image near (933,137). Rejecting this whole splat loses the edge.
# Native GPU, --path tests/runtime/hlod_main_view_project --script <this file>.
const GsRuntimeReport := preload("gs_runtime_report.gd")
const VIEW := Vector2i(960, 540)
const LONG_AXIS := Vector3(0.612372, 0.707107, 0.353553)
const LONG_SIGMA := 0.20

var _camera := Camera3D.new()
var _node := GaussianSplatNode3D.new()
var _report := GsRuntimeReport.new("Splat Sheet Corner")
var _frames: Array[Dictionary] = []
var _centre := Vector2.ZERO
var _interior := Vector2i.ZERO


func _init() -> void:
	call_deferred("_run")


func _asset(p: Vector3) -> GaussianSplatAsset:
	var q := Basis(Vector3(-0.5, 0.0, 0.8660254), LONG_AXIS,
			Vector3(-0.612372, 0.707107, -0.353553)).orthonormalized().get_rotation_quaternion()
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(1)
	asset.set_positions(PackedFloat32Array([p.x, p.y, p.z]))
	asset.set_scales(PackedFloat32Array([0.002, LONG_SIGMA, 0.02]))
	asset.set_rotations(PackedFloat32Array([q.w, q.x, q.y, q.z]))
	asset.set_sh_dc_coefficients(PackedFloat32Array([-2.0, 2.0, -2.0]))
	asset.set_opacity_logits(PackedFloat32Array([5.0]))
	return asset


func _finish(reason: String) -> void:
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({"frames": _frames, "error": reason})])
	if reason.is_empty():
		_report.emit_pass()
	else:
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	quit(0 if reason.is_empty() else 1)


func _run() -> void:
	if RenderingServer.get_rendering_device() == null or OS.has_feature("headless"):
		_finish("Native RD required")
		return
	root.size = VIEW
	root.use_taa = false
	_camera.environment = Environment.new()
	_camera.environment.background_mode = Environment.BG_COLOR
	_camera.environment.background_color = Color.BLACK
	_camera.environment.ambient_light_source = Environment.AMBIENT_SOURCE_DISABLED
	_camera.fov = 75.0
	_camera.near = 0.05
	root.add_child(_camera)
	_camera.make_current()
	var half_height := 0.175 * tan(deg_to_rad(37.5))
	var p := Vector3(half_height * 16.0 / 9.0 + 0.20, half_height + 0.10, -0.175)
	_node.splat_asset = _asset(p)
	root.add_child(_node)
	RenderingServer.frame_pre_draw.connect(func() -> void:
		_centre = _camera.unproject_position(p)
		_interior = Vector2i(_camera.unproject_position(p - LONG_SIGMA * LONG_AXIS).floor())
	)
	var deadline := Time.get_ticks_msec() + 60_000
	# Wait for submission, independent of the colour being tested.
	while Time.get_ticks_msec() < deadline:
		_centre = Vector2.ZERO
		await GsRuntimeReport.frame_drawn()
		var image := root.get_texture().get_image()
		var renderer := _node.get_renderer()
		var stats := renderer.get_render_stats() if renderer != null else {}
		var drawn: Dictionary = stats.get("object_drawn_splats_by_instance", {})
		var main: Variant = stats.get("main_view_frame_count")
		var draw := Engine.get_frames_drawn()
		if drawn.get(_node.get_instance_id()) != 1 or not main is int or image == null or image.get_size() != VIEW:
			if _frames.is_empty():
				continue
			_finish("Missing single-splat draw or image")
			return
		if _centre.x < 1300 or _centre.y > -100 or (not _frames.is_empty() and
				(draw != _frames[-1]["draw"] + 1 or main != _frames[-1]["main"] + 1)):
			_finish("Missing corner projection or nonconsecutive views")
			return
		image.convert(Image.FORMAT_RGB8)
		var data := image.get_data()
		var green := 0
		var edge := 0
		var patch := Rect2i(_interior - Vector2i(2, 2), Vector2i(5, 5))
		var inside := 0
		var background := 0
		for i in range(0, data.size(), 3):
			var x := int(i / 3) % VIEW.x
			var other := maxi(data[i], data[i + 2])
			if x < 64 and i < 64 * VIEW.x * 3:
				background = maxi(background, maxi(other, data[i + 1]))
			if data[i + 1] >= 64 and data[i + 1] > other + 32:
				green += 1
				edge += int(x >= VIEW.x - 96)
				inside += int(patch.has_point(Vector2i(x, int(i / (3 * VIEW.x)))))
		_frames.append({"draw": draw, "main": main, "centre": [_centre.x, _centre.y],
				"green": green, "right_edge": edge, "black_control_max": background,
				"interior": [_interior.x, _interior.y], "green_5x5": inside})
		if edge == 0 or inside != patch.get_area() or background > 12:
			_finish("Incomplete green 5x5 sheet patch at the right edge or upper-left background not black")
			return
		_report.ok()
		if _frames.size() == 3 and Time.get_ticks_msec() < deadline:
			_finish("")
			return
	_finish("Three consecutive sheet draws did not complete within 60 seconds")
