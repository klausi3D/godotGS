extends SceneTree

# #1227. Left: sigma_z = 1e-8, right: 2e-6 (accepted before the fix). Both are
# flat for this camera. Changing sigma_z adds (sigma2^2 - sigma1^2) * v * v^T
# to the pixel covariance, where v is the projection derivative along world Z.
# With focal length 432 px, depth > 2.6 and |view xy| < 1.6, |v| < 270 px/unit:
# the change is < 3e-7 px^2, far below even the minimum low-pass of 0.05 px^2.
# The camera stays in the yz plane, so the two masks must be mirror images.
#
# Run with a native GPU, --path tests/runtime/hlod_main_view_project and
# --script <absolute path to this file>. Set GODOTGS_FLAT_IMAGES to a separate
# absolute directory per binary. This measures the colour pass, not shadows.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const VIEW := Vector2i(640, 384)
const ANGLES := [0, 20, 40, 55, 30, -15, -45]
const HALF_SEPARATION := 0.79
const THIN := 1.0e-8
const CONTROL := 2.0e-6

var _report := GsRuntimeReport.new("Flat Splat Projection")
var _camera := Camera3D.new()
var _splats := GaussianSplatNode3D.new()
var _failures: Array[String] = []
var _views: Array[Dictionary] = []


func _init() -> void:
	call_deferred("_run")


func _asset() -> GaussianSplatAsset:
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colors := PackedFloat32Array()
	var logits := PackedFloat32Array()
	for side in [-1, 1]:
		for y in range(156):
			for x in range(160):
				positions.append_array([side * (HALF_SEPARATION + (x - 79.5) * 0.008), (y - 77.5) * 0.008, 0.0])
				scales.append_array([0.010, 0.010, THIN if side < 0 else CONTROL])
				rotations.append_array([0.0, 0.0, 0.0, 1.0])
				colors.append_array([1.2, -1.2, -1.2])
				logits.append(5.0)
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(logits.size())
	asset.set_positions(positions)
	asset.set_scales(scales)
	asset.set_rotations(rotations)
	asset.set_opacity_logits(logits)
	asset.set_sh_dc_coefficients(colors)
	return asset


func _red(pixel: Color) -> bool:
	return pixel.r > 0.4 and pixel.r > maxf(pixel.g, pixel.b) + 0.2


func _check(condition: bool, failure: String) -> void:
	if condition:
		_report.ok()
	else:
		_failures.append(failure)


func _observe(image: Image, angle: int) -> void:
	# A control image alone cannot exclude two empty or stale frames. Probe
	# points at least 7 sigma inside or outside the known control boundary.
	var correct := 0
	var probes := 0
	for y in range(-13, 14):
		for x in range(-13, 14):
			if absi(x) in [10, 11, 12] or absi(y) in [10, 11, 12]:
				continue
			var p := Vector3(HALF_SEPARATION + x * 0.06, y * 0.06, 0)
			var pixel := Vector2i(_camera.unproject_position(p))
			var inside := absi(x) <= 9 and absi(y) <= 9
			if Rect2i(Vector2i.ZERO, VIEW).has_point(pixel) and _red(image.get_pixelv(pixel)) == inside:
				correct += 1
			probes += 1
	_check(correct == probes, "%d degrees: control matched only %d/%d world probes" % [angle, correct, probes])

	var thin := 0
	var control := 0
	var both := 0
	for y in range(0, VIEW.y, 2):
		for x in range(0, VIEW.x >> 1, 2):
			var left := _red(image.get_pixel(x, y))
			var right := _red(image.get_pixel(VIEW.x - 1 - x, y))
			thin += int(left)
			control += int(right)
			both += int(left and right)
	var iou := float(both) / maxi(1, thin + control - both)
	# Allow a one-pixel difference along the edge of a roughly 170 x 100 px
	# silhouette (pixel centres and raster dithering). Missing interiors fail.
	_check(iou >= 0.96, "%d degrees: mirrored mask IoU %.4f, thin=%d control=%d" % [angle, iou, thin, control])
	var renderer := _splats.get_renderer()
	var stats := renderer.get_render_stats()
	var profile: Dictionary = renderer.get_runtime_diagnostic_snapshot().get("raster_profile", {})
	_check(profile.get("raster_path") == "compute", "%d degrees: compute raster required" % angle)
	_views.append({"angle": angle, "thin": thin, "control": control, "iou": iou, "correct_probes": correct,
		"probes": probes, "raster": profile.get("raster_path"), "route": stats.get("hlod_reason"),
		"instance_splats": stats.get("hlod_instance_region_records")})


# Loss is independent of the silhouette checks. An event is a read interval
# with at least one drop. Record counts cover sampled frames only. Both are
# cumulative for this renderer, including warm-up and the final held pose.
func _overlap_report() -> Dictionary:
	var renderer := _splats.get_renderer()
	if renderer == null:
		return {"status": "not_measured"}
	var stats := renderer.get_render_stats()
	var start := int(stats.get("drop_signal_samples", -1))
	if start < 0:
		return {"status": "not_measured"}
	# One copy may already be in flight. Wait for its completion and one
	# subsequent copy so the sticky signal covers the end of the sweep.
	var deadline := Time.get_ticks_msec() + 5000
	while int(stats.get("drop_signal_samples", -1)) < start + 2 and Time.get_ticks_msec() < deadline:
		await GsRuntimeReport.frame_drawn()
		stats = renderer.get_render_stats()
	var samples := int(stats.get("drop_signal_samples", -1))
	if samples <= 0:
		return {"status": "not_measured"}
	var complete := samples >= start + 2 and Time.get_ticks_msec() < deadline
	var report := {"status": "sampled" if complete else "incomplete", "drop_signal_samples": samples}
	for key in ["overflow_drop_events", "binning_budget_drop_events", "binning_tile_range_drop_events",
			"raster_tile_cap_drop_events", "sampled_dropped_records_total", "sampled_overlap_records_total",
			"sampled_raster_cap_dropped_records_total", "drop_frame_samples", "drop_frame"]:
		report[key] = stats.get(key, "not_measured")
	return report


func _run() -> void:
	var output := OS.get_environment("GODOTGS_FLAT_IMAGES")
	if output.is_empty():
		output = ProjectSettings.globalize_path("user://flat_splat_projection")
	_camera.environment = Environment.new()
	_camera.environment.background_mode = Environment.BG_COLOR
	_camera.environment.background_color = Color.BLACK
	_camera.environment.ambient_light_source = Environment.AMBIENT_SOURCE_DISABLED
	_camera.fov = 48.0
	_camera.position.z = 3.2
	get_root().size = VIEW
	get_root().add_child(_camera)
	_camera.make_current()
	_splats.splat_asset = _asset()
	get_root().add_child(_splats)
	_check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD required")
	_check(DirAccess.make_dir_recursive_absolute(output) == OK, "Cannot create " + output)
	if _failures.is_empty():
		var deadline := Time.get_ticks_msec() + 60_000
		var ready := false
		while Time.get_ticks_msec() < deadline:
			await GsRuntimeReport.frame_drawn()
			if _splats.get_renderer() == null:
				continue
			var image := get_root().get_texture().get_image()
			var centre := Vector2i(_camera.unproject_position(Vector3(HALF_SEPARATION, 0, 0)))
			if image != null and image.get_size() == VIEW and _red(image.get_pixelv(centre)):
				ready = Time.get_ticks_msec() < deadline
				break
		_check(ready, "Control did not draw within 60 seconds")
		if ready:
			for angle: int in ANGLES:
				_camera.position = Vector3(0, 0, 3.2).rotated(Vector3.RIGHT, deg_to_rad(angle))
				_camera.look_at(Vector3.ZERO)
				await GsRuntimeReport.frame_drawn()
				var frame := get_root().get_texture().get_image()
				if frame == null or frame.get_size() != VIEW:
					_failures.append("Missing frame at %d degrees" % angle)
					break
				_check(frame.save_png(output.path_join("flat_%d.png" % angle)) == OK, "Could not save frame at %d degrees" % angle)
				_observe(frame, angle)
	_check(_views.size() == ANGLES.size() and _views.size() > 1, "Missing camera views")
	var overlap := {"status": "not_measured"}
	if not _views.is_empty():
		overlap = await _overlap_report()
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({"views": _views, "output": output, "overlap": overlap})])
	if not _failures.is_empty():
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, "; ".join(_failures)])
		quit(1)
		return
	_report.emit_pass()
	quit(0)
