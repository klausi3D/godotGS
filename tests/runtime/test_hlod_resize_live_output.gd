extends "test_hlod_streamed_resize_views.gd"

# A separate target-backed proof. Both fresh worlds use the existing bake,
# floor, light, pixel probes and camera. Only startup may wait for a first
# image. From the first resize every frame has to draw, including the ones
# in which a smaller pool replaces the loaded atlas.
const LIVE_SCENARIO := "Streamed HLOD Live Output"
const SIDE := Vector2i(640, 360)
const WIDE := Vector2i(960, 540)
const LIMIT := BUDGET_MB * 1024 * 1024
const BUSY_KEYS := [
	"hlod_stream_loading_nodes", "hlod_stream_desired_nodes", "hlod_stream_pages_in_flight",
	"hlod_stream_pages_retiring", "hlod_stream_requested_this_frame", "hlod_stream_uploaded_this_frame",
	"hlod_route_retiring_bytes", "hlod_stream_pending_count", "hlod_stream_ready_count",
	"hlod_stream_payload_reads_in_flight", "hlod_stream_loading_count", "hlod_stream_live_reservations",
	"hlod_stream_blocked_groups", "hlod_stream_fragmented_groups", "hlod_stream_retry_later_waiting_nodes",
	"hlod_stream_failed_nodes", "hlod_stream_uploaded_bytes_this_frame",
]


var _waiting_for := "first observation"


func _timeout_details(stats: Dictionary, idle: int) -> String:
	var keys := [
		"hlod_stream_pages_capacity", "hlod_stream_pages_resident", "hlod_stream_pages_free",
		"hlod_stream_placement_reserve_pages", "hlod_stream_demanded_closure_pages",
		"hlod_stream_registered_views", "hlod_stream_owners", "hlod_light_view_cascade_target_pages",
		"hlod_light_view_cascade_reserve_pages", "hlod_light_view_cascade_desired",
		"hlod_light_view_cascade_needed_pages",
		"hlod_resize_target", "hlod_resize_raster", "hlod_resize_scaled", "hlod_drawn_node_digest",
		"hlod_light_view_cascade_drawn_digest", "hlod_selected_splats", "hlod_world_overlap_budget_records",
		"hlod_overlap_capacity_records",
	]
	var observed := {}
	for key in keys + BUSY_KEYS:
		observed[key] = stats.get(key, "missing")
	return "last wait: %s, stable frames: %d, current: %s" % [_waiting_for, idle, observed]


func _current_shadow(stats: Dictionary, frame: int, casting: bool, light_id: int) -> bool:
	if not casting:
		return (stats.get("hlod_light_view_records") == 0 and stats.get("hlod_light_views_ready") == 0
				and (stats.get("shadow_caster_frame") != frame - 1 or stats.get("shadow_casters_rastered") == 0))
	var passes: Dictionary = stats.get("shadow_light_pass_kinds", {})
	var kind: Dictionary = passes.get(light_id, {})
	var per_light: Dictionary = stats.get("shadow_casters_rastered_per_light", {})
	var rastered := int(stats.get("shadow_casters_rastered", -1))
	return (stats.get("shadow_caster_frame") == frame - 1 and stats.get("shadow_light_frame") == frame - 1
			and stats.get("hlod_light_views_ready") == 4 and stats.get("shadow_caster_passes_cast") == 4
			and stats.get("shadow_caster_world_cut_passes") == 4 and stats.get("shadow_caster_passes_refused") == 0
			and passes.size() == 1 and kind.get("type") == "directional" and kind.get("passes") == 4
			and kind.get("cast_passes") == 4 and kind.get("ortho_passes") == 4
			and kind.get("no_caster_passes") == 0 and kind.get("proven_empty_passes") == 0
			and stats.get("shadow_caster_faces_proven_empty") == 0 and rastered > 0
			and per_light.size() == 1 and per_light.get(light_id) == rastered
			and stats.get("shadow_caster_world_cut_splats") == rastered)


func _cut(stats: Dictionary, row: Dictionary, casting: bool) -> Dictionary:
	for key in BUSY_KEYS:
		if stats.get(key) != 0:
			_waiting_for = key
			return {}
	var digest := str(stats.get("hlod_drawn_node_digest", ""))
	if digest.length() != 16 or int(row["splats"]) <= 0 or int(row["pages"]) <= 0:
		_waiting_for = "nonempty measured main cut"
		return {}
	var reserve := int(stats.get("hlod_stream_placement_reserve_pages", -1))
	var pages := int(row["pages"])
	var resident := int(stats.get("hlod_stream_pages_resident", -1))
	var free_pages := int(stats.get("hlod_stream_pages_free", -1))
	var closure := int(stats.get("hlod_stream_demanded_closure_pages", -1))
	var capacity := int(stats.get("hlod_overlap_capacity_records", -1))
	var records := int(stats.get("hlod_world_overlap_budget_records", -1))
	# ADR 6.6 charges placement room once against the required union.
	# Evictable pages count in the physical ledger, not in that union.
	if free_pages < 0 or resident + free_pages != pages:
		_waiting_for = "physical atlas accounting"
		return {}
	if not (reserve > 0 and closure > 0 and closure <= resident and closure + reserve <= pages
			and 0 < records and records <= capacity and stats.get("hlod_stream_registered_views") == (5 if casting else 1)):
		_waiting_for = "camera closure, placement reserve, overlap budget or view registration"
		return {}
	var cascades: Array = []
	var targets: Array = []
	if casting:
		var hashes: Variant = stats.get("hlod_light_view_cascade_drawn_digest")
		var desired: Variant = stats.get("hlod_light_view_cascade_desired")
		if not (hashes is Array) or hashes.size() != 4 or desired != [0, 0, 0, 0]:
			_waiting_for = "cascade digests or requests"
			return {}
		targets = stats.get("hlod_light_view_cascade_target_pages", [])
		var reserves: Array = stats.get("hlod_light_view_cascade_reserve_pages", [])
		if (targets.size() != 4 or reserves.size() != 4 or stats.get("hlod_stream_owners") != 5
				or stats.get("hlod_light_view_cascade_needed_pages") != targets):
			_waiting_for = "four measured cascade targets and five owners"
			return {}
		# Camera, then each near-to-far cascade adds its distinct pages.
		var required := closure
		for i in 4:
			if not (hashes[i] is String) or hashes[i].length() != 16:
				_waiting_for = "digest of cascade %d" % i
				return {}
			if (reserves[i] != reserve or not (targets[i] is int) or targets[i] < required
					or targets[i] > resident or targets[i] + reserve > pages):
				_waiting_for = "target or reserve of cascade %d" % i
				return {}
			required = targets[i]
			cascades.append(hashes[i])
	# R_F is intentionally a high water mark. Compare the active record
	# budget and physical capacity, which directly constrain this cut.
	return {"pages": pages, "reserve": reserve, "closure": closure, "targets": targets, "capacity": capacity, "records": records,
			"splats": row["splats"], "digest": digest, "cascades": cascades}


func _observe(view: SubViewport, node: GaussianSplatWorld3D, size: Vector2i, casting: bool, label: String, startup: bool) -> bool:
	var previous := view.size
	view.size = size
	if startup and (await _settle_shadow(view, node, size, label)).is_empty():
		return false
	var renderer := node.get_renderer()
	var before := renderer.get_render_stats()
	var light_id := 0
	for child in view.get_children():
		if child is DirectionalLight3D:
			light_id = child.get_instance().get_id()
	if not _check(light_id != 0, "%s: missing directional light" % label):
		return false
	var light_frame := int(before.get("hlod_light_view_frame", -1))
	var frame := int(before.get("frame_count", -1))
	var prior_transfers := int(before.get("hlod_resize_shadow_transfers", -1))
	var first := frame
	var last_cut := {}
	var idle := 0
	var scaled := 0
	var peak := 0
	var transferred := 0
	var atlas := {}
	while idle < 10:
		var row := await _shadow_frame(view, node)
		var stats := renderer.get_render_stats()
		var at := "%s, frame %d" % [label, frame + 1]
		var in_time := Time.get_ticks_msec() < _deadline
		if not _check(in_time, "" if in_time else "%s: no stable native output before deadline (%s), %s" % [at, row["reason"], _timeout_details(stats, idle)]):
			return false
		if not _check(frame > 0 and stats.get("frame_count") == frame + 1, "%s: missing or stale frame" % at):
			return false
		frame += 1
		if not _check(row["drawn"] and row["streaming"] and stats.get("hlod_budget_admission") == "stream", "%s: world did not draw (%s)" % [at, row]):
			return false
		if not _check(stats.get("hlod_budget_g_bytes") == LIMIT and 0 < row["owned"] and row["owned"] <= row["peak"] and row["peak"] <= LIMIT, "%s: bad ledger (%s)" % [at, row]):
			return false
		peak = maxi(peak, int(row["peak"]))
		if not _check(row["refused"] == 0 and row["gave_way"] == 0 and stats.get("hlod_resize_cancelled") == 0
				and stats.get("hlod_stream_nonresident_drawn") == 0 and stats.get("hlod_refused_views") == before.get("hlod_refused_views", -1)
				and int(stats.get("hlod_refused_views", -1)) >= 0, "%s: refusal or cancelled transfer (%s)" % [at, row]):
			return false
		if casting:
			if not _check(light_frame >= 0 and stats.get("hlod_light_view_frame") == light_frame + 1, "%s: missing or stale cascade frame" % at):
				return false
			light_frame += 1
		if not _check(float(row["ratio"]) >= 0.0 and _shadowed(row) == casting and _current_shadow(stats, frame, casting, light_id), "%s: wrong floor shadow or caster passes (%s)" % [at, row]):
			return false
		if not _check(stats.get("stage_metrics_valid") == true and stats.get("stage_composite_status") == "success"
				and stats.get("stage_composite_depth_test_honored") == true and stats.get("hlod_resize_target") == size, "%s: missing full target composite with depth" % at):
			return false
		var held: Variant = stats.get("hlod_resize_scaled")
		if not _check(held is bool and stats.get("hlod_resize_composited") == held, "%s: missing live raster evidence" % at):
			return false
		if held:
			if not _check(not startup and stats.get("hlod_resize_raster") == previous and previous != size
					and stats.get("stage_raster_status") == "success", "%s: held grid did not render this frame" % at):
				return false
			scaled += 1
		elif not _check(stats.get("hlod_resize_raster") == size, "%s: wrong native grid" % at):
			return false
		transferred = int(stats.get("hlod_resize_shadow_transfers", -1)) - prior_transfers
		if not _check(prior_transfers >= 0 and transferred >= 0, "%s: missing shadow transfer count" % at):
			return false
		_waiting_for = "native raster" if held else "unchanged camera and cascade cuts"
		var cut := {} if held else _cut(stats, row, casting)
		idle = idle + 1 if not cut.is_empty() and cut == last_cut else 0
		last_cut = cut
		atlas = {"resident": stats.get("hlod_stream_pages_resident"), "free": stats.get("hlod_stream_pages_free")}
	if not startup:
		if not _check((transferred > 0) == casting, "%s: unexpected shadow handoff count %d" % [label, transferred]):
			return false
		if previous == SIDE and not _check(scaled > 0 and int(last_cut["pages"]) < int(before.get("hlod_stream_pages_capacity", -1)), "%s: growth never exercised budget pressure" % label):
			return false
		if previous == WIDE and not _check(int(before.get("hlod_stream_pages_capacity", -1)) > 0 and int(last_cut["pages"]) > int(before["hlod_stream_pages_capacity"]), "%s: pool never grew back" % label):
			return false
	_metrics["samples"][label] = {"cut": last_cut, "atlas": atlas, "frames": frame - first, "native_idle": idle,
			"scaled": scaled, "shadow_transfers": transferred, "peak": peak}
	return true


func _run() -> void:
	_report = GsRuntimeReport.new(LIVE_SCENARIO)
	_metrics = {"samples": {}}
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RenderingDevice required"):
		return
	ProjectSettings.set_setting("rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled", true)
	ProjectSettings.set_setting("rendering/gaussian_splatting/streaming/route_policy", 0)
	ProjectSettings.set_setting("rendering/gaussian_splatting/instance_pipeline/enabled", true)
	ProjectSettings.set_setting("rendering/gaussian_splatting/sorting/force_cpu_sort", false)
	ProjectSettings.set_setting("rendering/gaussian_splatting/compression/per_chunk_quantization", 0)
	ProjectSettings.set_setting("rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0)
	ProjectSettings.set_setting("rendering/gaussian_splatting/hlod/route_vram_budget_mb", BUDGET_MB)
	ProjectSettings.emit_signal("settings_changed")
	_set_size(MAIN)
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	RenderingServer.set_default_clear_color(Color.BLACK)
	var world := _build_world(BUDGET_SPLATS)
	if not _check(world != null, "Synthetic HLOD bake failed"):
		return
	for casting in [false, true]:
		var suffix := "_on" if casting else "_off"
		for start in [SIDE, WIDE]:
			var view := SubViewport.new()
			view.own_world_3d = true
			view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
			view.msaa_3d = Viewport.MSAA_DISABLED
			view.size = start
			get_root().add_child(view)
			var node := _growth_scene(view, world, casting)
			var steps := {"small": SIDE, "grow": WIDE, "return": SIDE} if start == SIDE else {"large": WIDE, "shrink": SIDE}
			for step in steps:
				if not await _observe(view, node, steps[step], casting, step + suffix, step in ["small", "large"]):
					return
			view.queue_free()
			await process_frame
		var samples: Dictionary = _metrics["samples"]
		for pair in [["small", "shrink"], ["small", "return"], ["large", "grow"]]:
			if not _check(samples[pair[0] + suffix]["cut"] == samples[pair[1] + suffix]["cut"], "%s: path-dependent cut %s" % [suffix, pair]):
				return
	if not _check(Time.get_ticks_msec() < _deadline, "Proof completed after deadline"):
		return
	_metrics["live_output"] = "passed"
	_emit_metrics()
	_report.emit_pass()
	quit(0)
