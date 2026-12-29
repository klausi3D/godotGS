extends SceneTree

# Manual #1541 probe with hlod_main_view_project and --fixed-fps 60. No file
# assets. The two 16x16 tiles differ only in the number of red foreground
# splats. Both have a green splat UNDER the red patch and one OUTSIDE it.
# A missing green at the former is expected occlusion, at the latter a loss.
const Report := preload("gs_runtime_report.gd")
const VIEW := Vector2i(256, 256)
const CAP := 24576
const DENSE := 30000
const CONTROL := 12000
const OFFSET := Vector2i(32, 0)
const FRAMES := 48
const FOCAL := 128.0 # 90 degrees, square viewport.
const COUNTERS := ["drop_signal_samples", "sampled_drop_frame_serial", "raster_tile_cap_drop_events",
		"sampled_raster_cap_dropped_records_total", "sampled_dropped_records_total",
		"binning_drop_events", "overflow_drop_events"]

var _camera := Camera3D.new()
var _node := GaussianSplatNode3D.new()
var _report := Report.new("Dense Tile Motion")
var _metrics := {"frames": 0, "missing": 0, "dimmed": 0, "misaligned": 0, "covered": 0,
		"min_red_pixels": 256, "fresh_samples": 0, "markers_only": 0,
		"continuation_requested": OS.get_environment("GS_TEST_RASTER_CONTINUATION") == "1"}
var _before := {}
var _last := {}
var _low := INF
var _high := -INF
var _dense_low := INF
var _dense_high := -INF
var _hidden := Vector2.ZERO
var _poses: Array[Vector2] = []
var _pictures := OS.get_environment("GS_DENSE_MOTION_IMAGES")


func _init() -> void:
	call_deferred("_run")


func _point(x: float, y: float, depth: float) -> Vector3:
	return Vector3(x * depth / FOCAL, -y * depth / FOCAL, 2.0 - depth)


func _asset(foreground: bool) -> GaussianSplatAsset:
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colors := PackedFloat32Array()
	var logits := PackedFloat32Array()
	for count: int in [DENSE, CONTROL]:
		var shift := 0 if count == DENSE else OFFSET.x
		# Store the far points FIRST. The depth sort must put both behind red.
		# Keep the patch away from tile edges: the old 7x13 field spilled
		# into neighbours and exhausted the global overlap buffer (#1541).
		# Every depth slice covers the 6x9 field, sigma ~= 1 px, alpha ~=
		# 0.063 (above 1/255). The exposed marker is 5 px further right.
		for i in range(-2, count if foreground else 0):
			var far := i < 0
			var depth := 3.0 if far else 2.0 + 0.05 * i / count
			var x := (13 if i == -2 else 4) if far else 3 + i % 6
			var y := 8 if far else 4 + int(i / 6) % 9
			var point := _point(shift + x, y, depth)
			var sigma := depth / FOCAL
			positions.append_array([point.x, point.y, point.z])
			scales.append_array([sigma, sigma, sigma])
			rotations.append_array([0.0, 0.0, 0.0, 1.0])
			colors.append_array([-2.0, 2.0, -2.0] if far else [2.0, -2.0, -2.0])
			logits.append(6.0 if far else -2.7)
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(logits.size())
	asset.set_positions(positions)
	asset.set_scales(scales)
	asset.set_rotations(rotations)
	asset.set_opacity_logits(logits)
	asset.set_sh_dc_coefficients(colors)
	return asset


func _red(c: Color) -> bool:
	return c.r > 0.35 and c.r > maxf(c.g, c.b) + 0.2


func _green(c: Color) -> bool:
	return c.g > 0.35 and c.g > maxf(c.r, c.b) + 0.2


func _pose() -> void:
	_poses.append(_camera.unproject_position(_point(13, 8, 3.0)))
	_hidden = _camera.unproject_position(_point(4, 8, 3.0))


func _read() -> Dictionary:
	var renderer := _node.get_renderer()
	if renderer == null:
		return {}
	var stats := renderer.get_render_stats()
	var profile: Dictionary = renderer.get_runtime_diagnostic_snapshot().get("raster_profile", {})
	var row := renderer.get_overflow_stats()
	for key in ["frame_count", "main_view_frame_count", "hlod_reason", "hlod_active", "sort_dispatch_frame",
			"sort_dispatches_frame", "sort_input_sources", "dropped_sources", "splat_composite_passes_frame"]:
		row[key] = stats.get(key)
	row["renderer"] = renderer.get_instance_id()
	row["draw"] = Engine.get_frames_drawn()
	row["path"] = profile.get("raster_path")
	var by_instance: Dictionary = stats.get("object_drawn_splats_by_instance", {})
	row["object"] = by_instance.get(_node.get_instance_id())
	return row


# Fixed windows within the tile: a moving window could make a static
# patch appear to follow the camera. The two green markers are 9 px apart.
func _centroid(image: Image, x0: int) -> Vector2:
	var weight := 0.0
	var moment := Vector2.ZERO
	for y in range(128, 144):
		for x in range(x0, x0 + 6):
			var c := image.get_pixel(x, y)
			var green := maxf(c.g - maxf(c.r, c.b), 0.0)
			moment += Vector2(x + 0.5, y + 0.5) * green
			weight += green
	return moment / weight if weight > 0 else Vector2.INF


func _aligned(a: Vector2, b: Vector2, tolerance := 0.65) -> bool:
	return a.is_finite() and b.is_finite() and maxf(absf(a.x - b.x), absf(a.y - b.y)) <= tolerance


# Same full orbit and marker geometry before adding either red field.
func _markers_only(image: Image, point: Vector2) -> bool:
	for dx: int in [0, OFFSET.x]:
		var shift := Vector2(dx, 0)
		if not _green(image.get_pixelv(Vector2i((_hidden + shift).floor()))) \
				or not _aligned(_centroid(image, 129 + dx), _hidden + shift) \
				or not _green(image.get_pixelv(Vector2i((point + shift).floor()))) \
				or not _aligned(_centroid(image, 138 + dx), point + shift):
			return false
	return true


func _observe(image: Image, point: Vector2, row: Dictionary) -> String:
	var pixel := Vector2i(point.floor())
	if not Rect2i(128, 128, 16, 16).has_point(pixel):
		return "projected background outside the dense tile"
	var control := image.get_pixelv(pixel + OFFSET)
	var actual := image.get_pixelv(pixel)
	var covered := Vector2i(_hidden.floor())
	if not _green(control) or not _red(image.get_pixelv(covered + OFFSET)) or not _red(image.get_pixelv(covered)):
		return "uncovered control or expected foreground occlusion missing"
	var red := 0
	for y in range(128, 144):
		for x in range(128, 144):
			red += int(_red(image.get_pixel(x, y)))
	_metrics["min_red_pixels"] = mini(_metrics["min_red_pixels"], red)
	if red < 64 or _red(actual):
		return "foreground absent or covering the background probe"
	_metrics["covered"] += 1
	var reference := _centroid(image, 138 + OFFSET.x) - Vector2(OFFSET)
	if not _aligned(reference, point):
		return "control image does not follow projected marker"
	_low = minf(_low, reference.y)
	_high = maxf(_high, reference.y)
	if not _green(actual):
		if _metrics["missing"] == 0:
			_metrics["first_loss"] = {"draw": row["draw"], "pixel": [pixel.x, pixel.y],
					"actual": actual.to_html(), "control": control.to_html()}
		_metrics["missing"] += 1
		return ""
	if actual.g < control.g - 0.1:
		if _metrics["dimmed"] == 0:
			_metrics["first_dimmed"] = {"draw": row["draw"], "pixel": [pixel.x, pixel.y],
					"actual": actual.to_html(), "control": control.to_html()}
		_metrics["dimmed"] += 1
	var dense := _centroid(image, 138)
	if not _aligned(dense, point) or not _aligned(dense, reference, 0.35):
		_metrics["misaligned"] += 1
	if dense.is_finite():
		_dense_low = minf(_dense_low, dense.y)
		_dense_high = maxf(_dense_high, dense.y)
	return ""


func _measure(row: Dictionary) -> String:
	for key in COUNTERS:
		if not row.get(key) is int or not _last.get(key) is int or row[key] < _last[key]:
			return "missing or regressing " + key
	if row["renderer"] != _last["renderer"] or row["draw"] != _last["draw"] + 1 \
			or not _last["main_view_frame_count"] is int or row["main_view_frame_count"] != _last["main_view_frame_count"] + 1:
		return "renderer change or draw gap"
	if row.get("raster_tile_cap") != CAP or row["path"] != "compute" or row["object"] != DENSE + CONTROL + 4 \
			or row["sort_input_sources"] != ["objects"] or row["dropped_sources"] != 0 or row["splat_composite_passes_frame"] != 1:
		return "wrong raster path, cap, HLOD source count or composite"
	if row["sort_dispatches_frame"] != 1 or not row["frame_count"] is int or row["sort_dispatch_frame"] != row["frame_count"] - 1:
		return "missing current depth sort"
	if row["binning_drop_events"] != 0:
		return "binning dropped records before rasterization"
	if row["drop_signal_samples"] != _last["drop_signal_samples"]:
		if row["sampled_drop_frame_serial"] <= _last["sampled_drop_frame_serial"] or row["drop_signal_samples"] != _last["drop_signal_samples"] + 1:
			return "stale or skipped drop sample"
		if not row.get("sampled_max_tile_records") is int or row["sampled_max_tile_records"] <= CAP:
			return "no measured tile above cap"
		_metrics["fresh_samples"] += 1
	return ""


func _finish(status: String, reason: String, code: int) -> void:
	_metrics["status"] = status
	_metrics["reason"] = reason
	print("%s %s" % [Report.METRICS_MARKER, JSON.stringify(_metrics)])
	if code == 0:
		_report.emit_pass()
	else:
		push_error("%s %s: %s" % [Report.FAIL_MARKER, status, reason])
	quit(code)


func _run() -> void:
	if RenderingServer.get_rendering_device() == null or OS.has_feature("headless"):
		_finish("prerequisite_missing", "Native RD required", 2)
		return
	if not _pictures.is_empty():
		if not _pictures.is_absolute_path() or DirAccess.make_dir_recursive_absolute(_pictures) != OK:
			_finish("prerequisite_missing", "GS_DENSE_MOTION_IMAGES needs an absolute writable directory", 2)
			return
		_metrics["images"] = []
	root.size = VIEW
	root.use_taa = false
	_camera.environment = Environment.new()
	_camera.environment.background_mode = Environment.BG_COLOR
	_camera.environment.background_color = Color.BLACK
	_camera.environment.ambient_light_source = Environment.AMBIENT_SOURCE_DISABLED
	_camera.fov = 90.0
	root.add_child(_camera)
	_camera.make_current()
	_node.splat_asset = _asset(false)
	root.add_child(_node)
	RenderingServer.frame_pre_draw.connect(_pose)
	var deadline := Time.get_ticks_msec() + 60_000
	var frame := 0
	var flush_at := -1
	var dense_start := -1
	while true:
		var t := TAU * frame / FRAMES
		_camera.position = Vector3(0.7 * cos(t) / 64.0, 1.4 * sin(t) / 64.0, 2.0)
		frame += 1
		_poses.clear()
		await Report.frame_drawn()
		var image := root.get_texture().get_image()
		var row := _read()
		_metrics["last"] = row
		if Time.get_ticks_msec() >= deadline:
			_finish("prerequisite_missing", "readiness or fresh drop readback timed out", 2)
			return
		if _before.is_empty() and _metrics["markers_only"] == 0 and (_poses.is_empty() or image == null or image.get_size() != VIEW):
			continue
		if _poses.size() != 1 or image == null or image.get_size() != VIEW:
			_finish("prerequisite_missing", "missing pose or 256px image", 2)
			return
		if _metrics["markers_only"] < FRAMES:
			if row.get("object") != 4 or not _markers_only(image, _poses[0]):
				if _metrics["markers_only"] == 0:
					continue
				_finish("prerequisite_missing", "moving markers not visible without foreground", 2)
				return
			if _metrics["markers_only"] == 0:
				_metrics["markers_start_draw"] = row["draw"]
			if row["draw"] != _metrics["markers_start_draw"] + _metrics["markers_only"]:
				_finish("prerequisite_missing", "gap in marker-only orbit", 2)
				return
			_metrics["markers_only"] += 1
			_report.ok()
			if _metrics["markers_only"] == FRAMES:
				_node.splat_asset = _asset(true)
			continue
		if _before.is_empty():
			if row.get("object") != DENSE + CONTROL + 4 or not row.get("drop_signal_samples") is int:
				continue
			if dense_start < 0:
				dense_start = row["drop_signal_samples"]
			if row["drop_signal_samples"] < dense_start + 2 \
					or not _green(image.get_pixelv(Vector2i(_poses[0].floor()) + OFFSET)):
				continue
			_before = row
			_last = row
			_metrics["before"] = row
			continue
		if not _pictures.is_empty() and _metrics["frames"] in [0, 12, 24, 36]:
			var path := _pictures.path_join("dense_%02d.png" % _metrics["frames"])
			if FileAccess.file_exists(path) or image.save_png(path) != OK:
				_finish("prerequisite_missing", "cannot save a new image at " + path, 2)
				return
			_metrics["images"].append({"path": path, "draw": row["draw"], "projected": [_poses[0].x, _poses[0].y]})
		var issue := _measure(row)
		if issue.is_empty():
			issue = _observe(image, _poses[0], row)
		if not issue.is_empty():
			_finish("prerequisite_missing", issue, 2)
			return
		_last = row
		_report.ok()
		_metrics["frames"] += 1
		# Keep moving through two further readbacks to cover the last pose
		# of the full orbit, even with one copy already in flight.
		if _metrics["frames"] == FRAMES:
			flush_at = row["drop_signal_samples"] + 2
		if flush_at >= 0 and row["drop_signal_samples"] >= flush_at:
			break
	_metrics["marker_motion_px"] = _high - _low
	_metrics["dense_motion_px"] = _dense_high - _dense_low if is_finite(_dense_low) else null
	var delta := {}
	for key in COUNTERS:
		delta[key] = _last[key] - _before[key]
	_metrics["delta"] = delta
	if _high - _low < 1.0 or _metrics["fresh_samples"] < 2:
		_finish("prerequisite_missing", "movement or fresh telemetry absent", 2)
	elif _metrics["missing"] > 0:
		_finish("background_loss", "exposed green missing relative to the moving control", 1)
	elif _metrics["dimmed"] > 0:
		_finish("background_dimmed", "exposed marker still green but darker by more than 0.1", 1)
	elif _metrics["misaligned"] > 0 or _metrics["dense_motion_px"] == null or _metrics["dense_motion_px"] < 1.0:
		_finish("background_motion_error", "dense marker does not follow the projected control", 1)
	elif delta["overflow_drop_events"] > 0 or delta["sampled_dropped_records_total"] > 0 \
			or delta["raster_tile_cap_drop_events"] > 0 or delta["sampled_raster_cap_dropped_records_total"] > 0:
		_finish("drops_without_probe_loss", "background intact but renderer reports drops", 1)
	else:
		_finish("background_preserved", "exposed green visible and covered green occluded", 0)
