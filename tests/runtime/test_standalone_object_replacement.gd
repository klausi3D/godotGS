extends SceneTree

# The first standalone object may reserve overlap records before the first
# counter arrives. A later replacement needs room for its own projection
# buffers as well as any records still retiring from the first draw.
# Run with --path tests/runtime/hlod_main_view_project --fixed-fps 60
# and --script <absolute path to this file>. Both objects share a renderer.
# test_standalone_object_replacement_early.gd replaces the object immediately after draw 1.
const GsRuntimeReport := preload("gs_runtime_report.gd")
const VIEW := Vector2i(640, 384)
# The base sorter fits the switch at ~110.4 MiB including retirement.
# Retaining all of the cold padding raises the peak to ~115.9 MiB.
const BUDGET_MB := 113
# Early, the new buffers take 96,050,548 bytes while 12,732,884 of the first draw still retire: 108,783,432 together. 104 MiB is
# the smallest whole number that holds both. 103 MiB cannot.
const EARLY_BUDGET_MB := 104
const START := 50000
const NEXT := 220000
const RADIUS := 0.026
const COUNTERS := ["main_view_frame_count", "hlod_budget_g_bytes", "hlod_route_owned_bytes",
		"hlod_route_live_bytes", "hlod_route_retiring_bytes", "hlod_route_peak_bytes",
		"hlod_route_peak_samples", "hlod_overlap_shrinks", "hlod_overlap_capacity_records", "drop_signal_samples",
		"sampled_overlap_records_total", "overflow_drop_events", "sampled_dropped_records_total",
		"sampled_raster_cap_dropped_records_total", "raster_tile_cap_drop_events"]
var _node := GaussianSplatNode3D.new()
var _report := GsRuntimeReport.new(_scenario())
var _early := _replaces_early()
var _budget_mb := EARLY_BUDGET_MB if _early else BUDGET_MB
var _metrics := {}
var _renderer_id := 0
var _previous := {}
var _deadline := 0


func _init() -> void:
	call_deferred("_main")


func _scenario() -> String:
	return "Standalone Object Replacement"


func _replaces_early() -> bool:
	return false


func _make(count: int, green: bool) -> GaussianSplatAsset:
	var positions := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colours := PackedFloat32Array()
	var opacity := PackedFloat32Array()
	var scales := PackedFloat32Array()
	for i in range(count):
		var x := float(i % 320) / 320.0 - 0.5
		var y := (float(floori(i / 320.0)) * 320.0 / count - 0.5) * 1.24
		positions.append_array([x * 2.8, y, 0.0])
		rotations.append_array([1.0, 0.0, 0.0, 0.0])
		colours.append_array([-2.0, 2.0, -2.0] if green else [2.0, -2.0, -2.0])
		opacity.append(5.0)
		var sigma := 0.005 if green else RADIUS
		scales.append_array([sigma, sigma, 0.000002])
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(count)
	asset.set_positions(positions)
	asset.set_scales(scales)
	asset.set_rotations(rotations)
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


func _colour(image: Image, green: bool) -> bool:
	# A red or green centre patch must be visible. The outer control
	# excludes a full-screen clear as well as stale pixels from the swap.
	var stride := 1 if _early and green else 4
	for y in range(132, 253, stride):
		for x in range(168, 473, stride):
			var c := image.get_pixel(x, y)
			if green and (c.g < 0.5 or maxf(c.r, c.b) > 0.1):
				return false
			if not green and (c.r < 0.5 or maxf(c.g, c.b) > 0.1):
				return false
	return image.get_pixel(10, 10).v < 0.1


func _show(asset: GaussianSplatAsset, green: bool) -> bool:
	_node.splat_asset = asset
	var label := "replacement" if green else "initial"
	var frames := 0
	var settled := 0
	var readbacks := 0
	var records := 0
	var drain_after := -1
	var drain_records := 0
	while Time.get_ticks_msec() < _deadline:
		await GsRuntimeReport.frame_drawn()
		var image := root.get_texture().get_image()
		var renderer := _node.get_renderer()
		if renderer == null or image == null or image.get_size() != VIEW:
			_finish("Missing renderer or image")
			return false
		if _renderer_id == 0:
			_renderer_id = renderer.get_instance_id()
		var s := renderer.get_render_stats()
		for key in COUNTERS:
			if not s.get(key) is int or s[key] < 0:
				_finish("Missing counter " + key)
				return false
		var drawn: Dictionary = s.get("object_drawn_splats_by_instance", {})
		var count: int = drawn.get(_node.get_instance_id(), -1)
		var matches := _colour(image, green)
		var sample := {"frame": s["main_view_frame_count"], "reason": s.get("hlod_reason"), "drawn": count,
				"colour": matches, "shrinks": s["hlod_overlap_shrinks"],
				"records": s["sampled_overlap_records_total"], "capacity": s["hlod_overlap_capacity_records"], "retiring": s["hlod_route_retiring_bytes"],
				"owned": s["hlod_route_owned_bytes"], "peak": s["hlod_route_peak_bytes"],
				"ledger_samples": s["hlod_route_peak_samples"], "samples": s["drop_signal_samples"]}
		if frames == 0:
			_metrics[label + "_first"] = sample
			readbacks = s["drop_signal_samples"]
			records = s["sampled_overlap_records_total"]
			var output := OS.get_environment("GODOTGS_REPLACEMENT_IMAGES")
			if not output.is_empty() and image.save_png(output.path_join(label + ".png")) != OK:
				_finish("Failed to save " + label)
				return false
		_metrics[label + "_last"] = sample
		if renderer.get_instance_id() != _renderer_id or s["main_view_frame_count"] != _previous.get("main_view_frame_count", 0) + 1:
			_finish("Renderer changed or frame gap")
			return false
		if _early and green and frames == 0 and s["main_view_frame_count"] != 2:
			_finish("Early replacement missed draw 2")
			return false
		if s["hlod_budget_g_bytes"] != _budget_mb * 1048576 or s["hlod_route_peak_samples"] <= _previous.get("hlod_route_peak_samples", 0) or s["hlod_route_live_bytes"] <= 0 \
				or s["hlod_route_live_bytes"] + s["hlod_route_retiring_bytes"] != s["hlod_route_owned_bytes"] \
				or s["hlod_route_owned_bytes"] > s["hlod_route_peak_bytes"] or s["hlod_route_peak_bytes"] > s["hlod_budget_g_bytes"]:
			_finish("Invalid ledger or over budget")
			return false
		if s["overflow_drop_events"] != 0 or s["sampled_dropped_records_total"] != 0 \
				or s["sampled_raster_cap_dropped_records_total"] != 0 or s["raster_tile_cap_drop_events"] != 0:
			_finish("Overlap loss")
			return false
		if count != (NEXT if green else START) or not matches:
			_finish(label + " draw or pixels missing")
			return false
		if s["drop_signal_samples"] < _previous.get("drop_signal_samples", 0) \
				or s["sampled_overlap_records_total"] < _previous.get("sampled_overlap_records_total", 0):
			_finish("Readback counter reset")
			return false
		_report.ok()
		frames += 1
		_previous = s
		if _early and not green:
			# The first draw proves pixels, submission and the live ledger.
			# A single draw cannot establish an asynchronous record count.
			_metrics["initial_readback"] = "not_verified_single_frame"
			return true
		settled = settled + 1 if s["hlod_route_retiring_bytes"] == 0 else 0
		if frames >= 24 and settled >= 5 and s["drop_signal_samples"] >= readbacks + 2 \
				and s["sampled_overlap_records_total"] > records:
			# Keep checking the image and counters while outstanding samples drain.
			if drain_after < 0:
				drain_after = s["drop_signal_samples"]
				drain_records = s["sampled_overlap_records_total"]
			if s["drop_signal_samples"] >= drain_after + 2 and s["sampled_overlap_records_total"] > drain_records \
					and Time.get_ticks_msec() < _deadline:
				return true
	_finish(label + " did not settle with readbacks in time")
	return false


func _main() -> void:
	if RenderingServer.get_rendering_device() == null or OS.has_feature("headless"):
		_finish("Native RD required")
		return
	if _early:
		_metrics["early"] = true
		_metrics["budget_mib"] = _budget_mb
	ProjectSettings.set_setting("rendering/gaussian_splatting/hlod/route_vram_budget_mb", _budget_mb)
	ProjectSettings.emit_signal("settings_changed")
	root.size = VIEW
	var cam := Camera3D.new()
	cam.fov = 48.0
	cam.position.z = 3.2
	cam.environment = Environment.new()
	cam.environment.background_mode = Environment.BG_COLOR
	cam.environment.background_color = Color.BLACK
	root.add_child(cam)
	cam.make_current()
	var a := _make(START, false)
	var b := _make(NEXT, true)
	# With a render thread, frame_drawn() observes the previous draw at
	# process_frame. Start there, before attaching the first object, so the
	# first observation has a draw to inspect. Still require frame 1.
	if GsRuntimeReport.has_render_thread():
		await process_frame
	root.add_child(_node)
	_deadline = Time.get_ticks_msec() + 60000
	if await _show(a, false) and await _show(b, true):
		_finish("")
