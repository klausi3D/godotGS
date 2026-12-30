extends SceneTree

# Two dense red fields, one continuous trip across the former 1.5 px
# per-splat size cutoff and back. Run with --fixed-fps 60 and
# --path tests/runtime/hlod_main_view_project --script <absolute path>.
# Optional argument after -- is a route budget in MiB.
# Use -- 160 reentry for four disappearances and immediate returns at 1 px.
# Both can miss single probes: the sub-pixel thinning picks its splats by the
# node's object id (#2016). GPU CI runs test_object_screen_coverage_unthinned.gd
# and test_object_screen_return.gd, the same two checks without the thinning.
# Use -- 160 far to keep both fields visible below 1 px with project defaults.
# Use -- 63 distant to cross the default 0.3 px radius under a tight route budget.
# Use -- 160 tile to check a red tile behind a dense subpixel foreground.
# Use -- 63 tune for the same trip with overflow feedback enabled from frame 2.
# Use -- 63 radius to set the same radius explicitly at a fixed pose.
# Use -- 160 still to switch between automatic and fixed 1 px at the same pose.
const GsRuntimeReport := preload("gs_runtime_report.gd")
const VIEW := Vector2i(640, 384)
const SIDE := 256
const COUNT := SIDE * SIDE
const CENTRE_PX := 80
const PROBES := 29 * 29
const FRAMES := 68
const REFERENCE_Z := 3.2
const SIGMA := 0.0016
const READS := "drop_signal_samples"
const RECORDS := "sampled_overlap_records_total"
const UNPAIRED := "sampled_unpaired_overlap_records_total"
const LEDGER_SAMPLES := "hlod_route_peak_samples"
const LOSSES := [
	"overflow_drop_events", "binning_drop_events", "binning_budget_drop_events", "binning_tile_range_drop_events",
	"raster_tile_cap_drop_events", "sampled_dropped_records_total", "sampled_raster_cap_dropped_records_total",
	"drop_frame_samples", "sampled_distance_cull_dropped_splats_total",
]
const COUNTERS := [
	"main_view_frame_count", "frame_count", "sort_dispatch_frame", "hlod_budget_g_bytes", "hlod_route_owned_bytes",
	"hlod_route_live_bytes", "hlod_route_retiring_bytes", "hlod_route_peak_bytes", LEDGER_SAMPLES, READS, RECORDS,
]

var _left := GaussianSplatNode3D.new()
var _right := GaussianSplatNode3D.new()
var _camera := Camera3D.new()
var _asset_id := 0
var _renderer_id := 0
var _budget_mb := 160
var _reentry := false
var _far_trip := false
var _distant := false
var _tile := false
var _previous := {}
var _report := GsRuntimeReport.new(_scenario())
var _metrics := {"checked_motion": 0, "drain": 0, "probes_per_field": PROBES,
		"below_1_5_px": 0, "crossings": [], "samples": []}


func _scenario() -> String:
	return "Object Screen Coverage"


func _arguments() -> PackedStringArray:
	return OS.get_cmdline_user_args()


func _entered() -> void:
	pass


func _init() -> void:
	call_deferred("_main")


func _asset(m_per_px: float, foreground := false) -> GaussianSplatAsset:
	var pitch := 0.00011 if foreground else 0.5 * m_per_px
	var sigma := 0.00006 if foreground else SIGMA
	var colour := PackedFloat32Array([-2.0, 2.0, -2.0] if foreground else [2.0, -2.0, -2.0])
	var positions := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colours := PackedFloat32Array()
	var opacity := PackedFloat32Array()
	var scales := PackedFloat32Array()
	for y in range(SIDE):
		for x in range(SIDE):
			positions.append_array([(x - 128) * pitch, (y - 128) * pitch, 0.0])
			rotations.append_array([1.0, 0.0, 0.0, 0.0])
			colours.append_array(colour)
			opacity.append(5.0)
			scales.append_array([sigma, sigma, 0.000002])
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(COUNT)
	asset.set_positions(positions)
	asset.set_rotations(rotations)
	asset.set_scales(scales)
	asset.set_sh_dc_coefficients(colours)
	asset.set_opacity_logits(opacity)
	return asset


func _finish(reason: String) -> void:
	_metrics["error"] = reason
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	if reason.is_empty():
		_report.emit_pass()
	else:
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	quit(0 if reason.is_empty() else 1)


func _distance(frame: int) -> float:
	if _reentry:
		return 4.10 if (frame - 1) % 16 < 8 else 4.20
	var t := float(frame - 1) / (FRAMES - 1)
	var travel := 5.15 if _distant else (2.55 if _far_trip else 0.75)
	return 2.45 + travel * (1.0 - absf(2.0 * t - 1.0))


func _field(image: Image, centre: int, magnification: float) -> int:
	# At REFERENCE_Z the sheet covers [-64, 63.5] px about its centre.
	# Scale both the centre and the inset offsets for the current distance.
	var red := 0
	for dy in range(-56, 57, 4):
		var y := roundi(192.0 + dy * magnification)
		for dx in range(-56, 57, 4):
			var x := roundi(320.0 + (centre + dx) * magnification)
			var c := image.get_pixel(x, y)
			red += int(c.r >= 0.5 and maxf(c.g, c.b) <= 0.1)
	return red


func _black_fields(image: Image) -> bool:
	# Both projected sheets (including the previous near pose) fit in this
	# rectangle. A wrong colour or a fragment of either stale sheet fails.
	for y in range(136, 249):
		for x in range(201, 440):
			if image.get_pixel(x, y).v >= 0.1:
				return false
	return true


func _background(image: Image, magnification: float) -> bool:
	# The inner edges are at +/-16 and the outer edges at +/-144.
	# Probe the gap and just outside the moving silhouettes so a fixed
	# image of the largest fields cannot pass the distant views.
	for dy in range(-56, 57, 4):
		var y := roundi(192.0 + dy * magnification)
		for dx in [-150, -10, 0, 10, 150]:
			if image.get_pixel(roundi(320.0 + dx * magnification), y).v >= 0.1:
				return false
	return image.get_pixel(10, 10).v < 0.1


func _check_stats(s: Dictionary, frame: int) -> String:
	for key in COUNTERS:
		if not s.get(key) is int or s[key] < 0:
			return "Missing counter " + key
	for key in LOSSES:
		if not s.get(key) is int or s[key] != 0:
			return "Lost records or missing counter " + key
	for key in [READS, RECORDS, "hlod_route_peak_bytes"]:
		if s[key] < _previous.get(key, 0):
			return "Counter reset " + key
	if s["main_view_frame_count"] != frame or s["frame_count"] <= _previous.get("frame_count", 0) \
			or s["sort_dispatch_frame"] != s["frame_count"] - 1 or s.get("sort_dispatches_frame") != 1 \
			or s.get("splat_composite_passes_frame") != 1:
		return "Stale or missing main view, sort or composite"
	var owned: int = s["hlod_route_owned_bytes"]
	var peak: int = s["hlod_route_peak_bytes"]
	if s["hlod_budget_g_bytes"] != _budget_mb * 1048576 or s[LEDGER_SAMPLES] <= _previous.get(LEDGER_SAMPLES, 0) \
			or s["hlod_route_live_bytes"] <= 0 or s["hlod_route_live_bytes"] + s["hlod_route_retiring_bytes"] != owned \
			or owned > peak or peak > s["hlod_budget_g_bytes"]:
		return "Stale or inconsistent ledger or over budget"
	var assets := 2 if _tile else 1
	if s.get("hlod_active") != true or s.get("hlod_reason") != "active" or s.get("route_skip_reason") != "none" \
			or s.get("dropped_sources") != 0 or s.get("sort_input_sources") != ["objects"] \
			or s.get("hlod_instance_assets") != assets or s.get("hlod_instance_region_records") != assets * COUNT \
			or s.get("hlod_instance_visible_objects") != 2 or s.get("hlod_instance_admitted_objects") != 2 \
			or s.get("hlod_instance_refused_objects") != 0:
		return "Missing object admission"
	var drawn: Dictionary = s.get("object_drawn_splats_by_instance", {})
	if drawn.size() != 2 or drawn.get(_left.get_instance_id()) != COUNT or drawn.get(_right.get_instance_id()) != COUNT:
		return "Incomplete per-node draws"
	return ""


func _observe(frame: int) -> String:
	var image := root.get_texture().get_image()
	var renderer := _left.get_renderer()
	if image == null or image.get_size() != VIEW or renderer == null or _right.get_renderer() != renderer:
		return "Missing view or shared renderer"
	if frame == 1:
		_renderer_id = renderer.get_instance_id()
		_metrics["renderer_lod_min_screen_px"] = renderer.get_lod_min_screen_size()
	if _reentry and not is_equal_approx(renderer.get_lod_min_screen_size(), 1.0):
		return "Explicit 1 px setting did not reach the renderer"
	if renderer.get_instance_id() != _renderer_id or _left.splat_asset == null \
			or _left.splat_asset != _right.splat_asset or _left.splat_asset.get_instance_id() != _asset_id:
		return "Renderer or asset changed"
	var z := _distance(mini(frame, FRAMES))
	if root.get_camera_3d() != _camera or not is_equal_approx(_camera.position.z, z):
		return "Wrong camera or distance"
	var s := renderer.get_render_stats()
	var magnification := REFERENCE_Z / z
	# Geometric reference only. All continuous trips use the project defaults.
	var diameter := 6.0 * SIGMA * VIEW.y / (2.0 * tan(deg_to_rad(_camera.fov * 0.5)) * z)
	var row := {"frame": frame, "distance": z, "diameter_px": diameter, "main": s.get("main_view_frame_count"),
			"left_red": _field(image, -CENTRE_PX, magnification), "right_red": _field(image, CENTRE_PX, magnification),
			"background": _background(image, magnification), "reason": s.get("hlod_reason"),
			"readbacks": s.get(READS), "records": s.get(RECORDS), "peak": s.get("hlod_route_peak_bytes")}
	var drawn: Dictionary = s.get("object_drawn_splats_by_instance", {})
	row["drawn_left"] = drawn.get(_left.get_instance_id())
	row["drawn_right"] = drawn.get(_right.get_instance_id())
	row["admitted"] = s.get("hlod_instance_admitted_objects")
	row["sort_frame"] = s.get("sort_dispatch_frame")
	if _reentry:
		row["cpu_count"] = s.get("rendered_splat_count")
		row["count_source"] = s.get("rendered_splat_count_source_frame")
		row["unpaired_records"] = s.get(UNPAIRED)
	row["ledger_samples"] = s.get(LEDGER_SAMPLES)
	var prior: Dictionary = _metrics.get("last", {})
	_metrics["last"] = row
	var far := _reentry and frame <= FRAMES and (frame - 1) % 16 >= 8
	if far:
		# Empty work need not composite, complete readbacks or sample the
		# ledger. Keep the last visible sample for the next comparison.
		row["black_fields"] = _black_fields(image)
		if not row["black_fields"] or not row["background"]:
			return "Expected both fields black beyond 1 px cutoff"
		_metrics["black_frames"] += 1
	else:
		# A fresh async sample on return can still describe the empty view.
		# Check the actual image now and cumulative overlap work in the drain.
		var problem := _check_stats(s, frame)
		if not problem.is_empty():
			return problem
		if row["left_red"] != PROBES or row["right_red"] != PROBES or not row["background"]:
			return "Incomplete red field or incorrect gap or background"
		_previous = s
	if frame <= FRAMES:
		var cutoff := 0.6 if _distant else (1.0 if _reentry or _far_trip else 1.5)
		var crossed: bool = frame > 1 and (prior["diameter_px"] < cutoff) != (diameter < cutoff)
		if crossed:
			_metrics["crossings"].append(frame)
			_metrics["samples"].append(prior)
			if _reentry and not far:
				_metrics["returns"].append(frame)
				# Distinguish a visible return from actually exercising the
				# delayed-zero path. A synchronous count proves only the former.
				if not row["cpu_count"] is int or not row["count_source"] is int or row["cpu_count"] < 0:
					return "Missing sort count or source frame"
				if row["count_source"] > row["sort_frame"]:
					return "Sort count came from a future pass"
				if row["cpu_count"] == 0 and row["count_source"] >= 0 and row["count_source"] < row["sort_frame"]:
					_metrics["delayed_zero_returns"].append(frame)
		if crossed or frame in [1, 34, 35, FRAMES]:
			_metrics["samples"].append(row)
		_metrics["below_1_5_px"] += int(diameter < 1.5)
		if _distant:
			_metrics["below_0_6_px"] += int(diameter < cutoff)
		elif _far_trip:
			_metrics["below_1_px"] += int(diameter < 1.0)
		_metrics["checked_motion"] += 1
	else:
		_metrics["drain"] += 1
	_report.ok()
	return ""


# The renderer reports 1 px in both modes. Keep the camera, asset and renderer
# fixed so none of them can invalidate a stale result on a mode change.
func _check_still(radius: bool) -> void:
	const KEY := "rendering/gaussian_splatting/lod/min_screen_size_pixels"
	var distance := 7.5 if radius else 4.2
	_camera.position.z = distance
	var scale := REFERENCE_Z / _camera.position.z
	var samples := []
	_metrics = {"mode": "radius" if radius else "still", "samples": samples, "budget_mib": _budget_mb}
	for frame in range(1, 17):
		if radius:
			# Setting the default value explicitly must invalidate the cached
			# result. Keep the LOD threshold automatic for this whole probe.
			if frame == 5:
				_left.get_renderer().set_tiny_splat_screen_radius(0.3)
			elif frame == 9:
				_left.get_renderer().set_tiny_splat_screen_radius(0.0)
			elif frame == 13:
				_left.get_renderer().set_tiny_splat_screen_radius(0.3)
		elif frame == 5 or frame == 9:
			ProjectSettings.set_setting(KEY, 1.0 if frame == 5 else -1.0)
			ProjectSettings.emit_signal("settings_changed")
		elif frame == 13:
			_left.get_renderer().set_lod_min_screen_size(1.0)
		await GsRuntimeReport.frame_drawn()
		var image := root.get_texture().get_image()
		var renderer := _left.get_renderer()
		if renderer == null or renderer != _right.get_renderer() or image == null or image.get_size() != VIEW:
			_finish("Missing renderer or image")
			return
		if frame == 1:
			_renderer_id = renderer.get_instance_id()
		if renderer.get_instance_id() != _renderer_id or _left.splat_asset == null \
				or _left.splat_asset.get_instance_id() != _asset_id or _left.splat_asset != _right.splat_asset \
				or root.get_camera_3d() != _camera or not is_equal_approx(_camera.position.z, distance) \
				or not is_equal_approx(renderer.get_lod_min_screen_size(), 1.0):
			_finish("Renderer, camera, asset or resolved diameter changed")
			return
		if radius and not is_equal_approx(renderer.get_tiny_splat_screen_radius(), 0.0 if frame >= 9 and frame <= 12 else 0.3):
			_finish("Unexpected tiny radius")
			return
		var expected := frame <= 4 or (frame >= 9 and frame <= 12)
		var left := _field(image, -CENTRE_PX, scale)
		var right := _field(image, CENTRE_PX, scale)
		var stats := renderer.get_render_stats()
		samples.append({"frame": frame, "expect_red": expected, "left_red": left, "right_red": right})
		if stats.get("hlod_active") != true or stats.get("hlod_instance_admitted_objects") != 2 \
				or stats.get("main_view_frame_count") != frame or not _background(image, scale):
			_finish("Frame %d: missing admitted view or incorrect background" % frame)
			return
		if (expected and (left != PROBES or right != PROBES)) or (not expected and not _black_fields(image)):
			_finish("Frame %d: wrong image after cutoff mode change" % frame)
			return
		_report.ok()
	_finish("")


# The near sheet covers less than one tile. Even at its peak each
# splat packs to an opacity the raster skips. Counting those records
# would exhaust the tile and hide the red surface behind it.
func _check_tile() -> void:
	_metrics = {"mode": "tile", "budget_mib": _budget_mb, "tiles_checked": 0}
	for frame in range(1, 17):
		await GsRuntimeReport.frame_drawn()
		var image := root.get_texture().get_image()
		var renderer := _left.get_renderer()
		if renderer == null or renderer != _right.get_renderer() or image == null or image.get_size() != VIEW:
			_finish("Missing renderer or image")
			return
		var stats := renderer.get_render_stats()
		var issue := _check_stats(stats, frame)
		var red := 0
		for y in range(176, 192):
			for x in range(240, 256):
				var c := image.get_pixel(x, y)
				red += int(c.r >= 0.5 and maxf(c.g, c.b) <= 0.1)
		_metrics["last_red"] = red
		_metrics["last_read"] = stats.get(READS)
		_metrics["records"] = stats.get(RECORDS)
		if not issue.is_empty() or red != 256 or image.get_pixel(320, 192).v >= 0.1:
			_finish("Frame %d: red pixels %d/256. %s" % [frame, red, issue])
			return
		if frame > 1 and (stats[READS] <= _previous[READS] or stats[RECORDS] <= _previous[RECORDS]):
			_finish("Missing overlap readback")
			return
		_previous = stats
		_metrics["tiles_checked"] += 1
		_report.ok()
	_finish("")


func _main() -> void:
	if RenderingServer.get_rendering_device() == null or OS.has_feature("headless"):
		_finish("Native RD required")
		return
	var args := _arguments()
	_tile = args.size() == 2 and args[1] == "tile"
	var tune := args.size() == 2 and args[1] == "tune"
	var radius := args.size() == 2 and args[1] == "radius"
	var still := radius or (args.size() == 2 and args[1] == "still")
	if not args.is_empty():
		_reentry = args.size() == 2 and args[1] == "reentry"
		_distant = tune or (args.size() == 2 and args[1] == "distant")
		_far_trip = args.size() == 2 and args[1] == "far"
		if (args.size() != 1 and not _reentry and not _far_trip and not _distant and not still and not _tile) or not args[0].is_valid_int() or args[0].to_int() <= 0:
			_finish("Expected a positive route budget in MiB and optionally reentry, far, distant, tune, tile, radius or still")
			return
		_budget_mb = args[0].to_int()
	if _reentry:
		_metrics["mode"] = "reentry"
		_metrics["black_frames"] = 0
		_metrics["returns"] = []
		_metrics["delayed_zero_returns"] = []
		ProjectSettings.set_setting("rendering/gaussian_splatting/lod/min_screen_size_pixels", 1.0)
	elif _distant:
		_metrics["mode"] = "tune" if tune else "distant"
		_metrics["below_0_6_px"] = 0
	elif _far_trip:
		_metrics["mode"] = "far"
		_metrics["below_1_px"] = 0
	_metrics["budget_mib"] = _budget_mb
	ProjectSettings.set_setting("rendering/gaussian_splatting/hlod/route_vram_budget_mb", _budget_mb)
	ProjectSettings.emit_signal("settings_changed")
	root.size = VIEW
	_camera.fov = 48.0
	_camera.position.z = REFERENCE_Z
	_camera.environment = Environment.new()
	_camera.environment.background_mode = Environment.BG_COLOR
	_camera.environment.background_color = Color.BLACK
	_camera.environment.ambient_light_source = Environment.AMBIENT_SOURCE_DISABLED
	root.add_child(_camera)
	_camera.make_current()
	var m_per_px := 2.0 * REFERENCE_Z * tan(deg_to_rad(_camera.fov * 0.5)) / VIEW.y
	var asset := _asset(m_per_px)
	_asset_id = asset.get_instance_id()
	_left.position.x = -CENTRE_PX * m_per_px
	_right.position.x = CENTRE_PX * m_per_px
	_left.splat_asset = asset
	_right.splat_asset = asset
	if _tile:
		# Project the foreground centre onto (248, 184), at z = 2.7 m.
		var pitch := m_per_px * 2.7 / REFERENCE_Z
		_right.position = Vector3(-72.0 * pitch, 8.0 * pitch, 0.5)
		_right.splat_asset = _asset(m_per_px, true)
	if GsRuntimeReport.has_render_thread():
		await process_frame
	root.add_child(_left)
	root.add_child(_right)
	_entered()
	if _tile:
		await _check_tile()
		return
	if still:
		await _check_still(radius)
		return
	var deadline := Time.get_ticks_msec() + 60000
	var frame := 0
	var motion_end := {}
	var first_read := {}
	while Time.get_ticks_msec() < deadline:
		frame += 1
		if tune and frame == 2:
			_left.get_renderer().set_overflow_autotune_enabled(true)
		if frame <= FRAMES:
			_camera.position.z = _distance(frame)
		await GsRuntimeReport.frame_drawn()
		var problem := _observe(frame)
		if not problem.is_empty():
			_finish("Frame %d: %s" % [frame, problem])
			return
		if tune:
			var renderer := _left.get_renderer()
			_metrics["tiny_radius"] = renderer.get_tiny_splat_screen_radius()
			if renderer.is_overflow_autotune_enabled() != (frame >= 2) or not is_equal_approx(_metrics["tiny_radius"], 0.3):
				_finish("Frame %d: unexpected overflow feedback or changed baseline without overflow" % frame)
				return
		if frame == FRAMES:
			if _metrics["checked_motion"] != FRAMES or _metrics["crossings"].size() != (8 if _reentry else 2):
				_finish("Incomplete trip across the cutoff")
				return
			if _distant and (_metrics["crossings"] != [30, 40] or _metrics["below_0_6_px"] != 10):
				_finish("Expected both fields below 0.6 px on frames 30 through 39")
				return
			if _far_trip and (_metrics["crossings"] != [24, 46] or _metrics["below_1_px"] != 22):
				_finish("Expected subpixel coverage on frames 24 through 45")
				return
			if _reentry and (_metrics["black_frames"] != 32 or _metrics["returns"] != [17, 33, 49, 65]):
				_finish("Missing black frames or immediate returns")
				return
			if _reentry and _metrics["delayed_zero_returns"].is_empty():
				_finish("No return exercised a delayed zero count")
				return
			motion_end = _metrics["last"]
		# The first completion can still belong to an earlier pose. Require
		# both counters to advance again after observing that completion.
		if frame > FRAMES and first_read.is_empty() and _previous[READS] > motion_end["readbacks"]:
			first_read = _metrics["last"]
			_metrics["first_drain_read"] = first_read
		if not first_read.is_empty() and _previous[READS] > first_read["readbacks"] \
				and _previous[RECORDS] > first_read["records"] and Time.get_ticks_msec() < deadline:
			if _reentry:
				# The readback is sampled. Do not assign a counter delta to a
				# particular return or treat a missing sample as evidence.
				var initial: Dictionary = _metrics["samples"][0]
				if not _previous.get(UNPAIRED) is int or not initial["unpaired_records"] is int or _previous[UNPAIRED] <= initial["unpaired_records"]:
					_finish("No sampled GPU overlap work without a positive CPU count")
					return
			_finish("")
			return
	_finish("Timed out before both crossings and fresh overlap readbacks")
