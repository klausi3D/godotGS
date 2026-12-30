extends "test_standalone_atlas_replacement.gd"

# One asset of 65,280 splats with packed projection payloads requested. A
# packed payload stores the 16-bit number of the draw. One node fits and is
# drawn packed. A second node on the same asset adds no records to the atlas,
# but 130,560 draws no longer fit: both nodes must still show every probe.
const PACKED_KEY := "rendering/gaussian_splatting/pipeline/enable_packed_stage_data"
const SHARED := COUNT - SIDE
const WINDOW := 24


func _scenario() -> String:
	return "Shared Asset Packed Projection"


func _finish(reason: String) -> void:
	_metrics["error"] = reason
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	if reason.is_empty():
		_report.emit_pass()
	else:
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	quit(0 if reason.is_empty() else 1)


func _main() -> void:
	if RenderingServer.get_rendering_device() == null or OS.has_feature("headless"):
		_finish("Native RD required")
		return
	_metrics = {"probes_per_side": PROBE_COUNT}
	root.size = VIEW
	var camera := Camera3D.new()
	camera.fov = 48.0
	camera.position.z = 3.2
	camera.environment = Environment.new()
	camera.environment.background_mode = Environment.BG_COLOR
	camera.environment.background_color = Color.BLACK
	camera.environment.ambient_light_source = Environment.AMBIENT_SOURCE_DISABLED
	root.add_child(camera)
	camera.make_current()
	var m_per_px := 2.0 * camera.position.z * tan(deg_to_rad(camera.fov * 0.5)) / VIEW.y
	_left.splat_asset = _asset(m_per_px, false, -1)
	_right.splat_asset = _left.splat_asset
	_left.position.x = -CENTRE_PX * m_per_px
	_right.position.x = CENTRE_PX * m_per_px
	ProjectSettings.set_setting(PACKED_KEY, true)
	if GsRuntimeReport.has_render_thread():
		await process_frame
	root.add_child(_left)
	var renderer := _left.get_renderer()
	if renderer == null:
		_finish("Missing renderer")
		return
	# The switch is read at start-up. Read it again for this renderer.
	renderer.reload_pipeline_feature_set()
	_deadline = Time.get_ticks_msec() + 60000
	var problem := await _look("one", 1)
	if problem.is_empty():
		root.add_child(_right)
		problem = await _look("two", 2)
	_finish(problem)


# A node may need some time to enter. Wait for it by the clock, not by a number
# of frames. From the first frame with all nodes drawn, every frame of the
# window must show them completely. A frame that ends after the deadline does
# not count.
func _look(phase: String, nodes: int) -> String:
	var checked := 0
	var frame := 0
	var last := "no frame was drawn"
	while Time.get_ticks_msec() < _deadline:
		await GsRuntimeReport.frame_drawn()
		frame += 1
		var image := root.get_texture().get_image()
		var s := _left.get_renderer().get_render_stats()
		var drawn: Dictionary = s.get("object_drawn_splats_by_instance", {})
		var row := {"frame": frame, "left": _patch(image, 320 - CENTRE_PX), "right": _patch(image, 320 + CENTRE_PX),
				"packed": s.get("raster_feature_packed_stage_data"), "reason": s.get("hlod_reason"),
				"records": s.get("hlod_instance_region_records"), "drawn": drawn.values()}
		_metrics[phase] = row
		last = "hlod_reason %s, %d nodes drawn" % [row["reason"], drawn.size()]
		if checked == 0 and (s.get("hlod_reason") != "active" or drawn.size() != nodes):
			continue
		if s.get("hlod_reason") != "active" or row["records"] != SHARED or row["drawn"] != ([SHARED] if nodes == 1 else [SHARED, SHARED]):
			return "%s, frame %d: incomplete draw" % [phase, frame]
		# Without a packed first draw the switch did nothing and the second
		# half would prove nothing.
		if nodes == 1 and row["packed"] != true:
			return "%s, frame %d: packed payloads are not in use" % [phase, frame]
		if row["left"]["red"] != PROBE_COUNT or row["right"]["red" if nodes == 2 else "dark"] != PROBE_COUNT:
			return "%s, frame %d: missing or misplaced splats" % [phase, frame]
		if Time.get_ticks_msec() >= _deadline:
			break
		checked += 1
		_report.ok()
		if checked == WINDOW:
			return ""
	return "%s: timed out after %d frames waiting for %d drawn nodes in %d complete frames, got %d. Last frame: %s" % [
			phase, frame, nodes, WINDOW, checked, last]
