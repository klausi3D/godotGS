extends "test_hlod_streamed_resize_views.gd"

# A separate target-backed proof. Both fresh worlds use the existing bake,
# floor, light, pixel probes and camera. Only startup may wait for a first
# image. From the first resize every frame has to draw, including the ones
# in which a smaller pool replaces the loaded atlas.
const LIVE_SCENARIO := "Streamed HLOD Live Output"
const SIDE := Vector2i(640, 360)
const WIDE := Vector2i(960, 540)
const LIMIT := BUDGET_MB * 1024 * 1024
const MARKER_SPLATS := 1024
const MARKER_Z := -1.6
const COVERED := Vector3(0, -0.72, 0)
# A smaller view stays in the larger grid until no view has filled it for 10 s (GRID_KEEP_USEC, #1844). Then it gets the pool of a fresh one.
const GRID_KEPT_MSEC := 10_000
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
	var settled_from := Time.get_ticks_msec() + (GRID_KEPT_MSEC if previous == WIDE and size == SIDE else 0)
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
	# The pool of the larger view is not the one a smaller view ends with.
	var kept_pages := int(before.get("hlod_stream_pages_capacity", -1)) if previous == WIDE and size == SIDE else -1
	var last_cut := {}
	var idle := 0
	var scaled := 0
	var peak := 0
	var transferred := 0
	var atlas := {}
	# The pool gives way at most once for the grid of a smaller view (#2012).
	var gave_way := 0
	var pages := int(before.get("hlod_stream_pages_capacity", -1))
	while idle < 10:
		var row := await _shadow_frame(view, node)
		var kept := Time.get_ticks_msec() < settled_from
		var stats := renderer.get_render_stats()
		var at := "%s, frame %d" % [label, frame + 1]
		var in_time := Time.get_ticks_msec() < _deadline
		if not _check(in_time, "" if in_time else "%s: no stable native output before deadline (%s), %s" % [at, row["reason"], _timeout_details(stats, idle)]):
			return false
		if not _check(frame > 0 and stats.get("frame_count") == frame + 1, "%s: missing or stale frame" % at):
			return false
		frame += 1
		if previous == WIDE and size == SIDE:
			gave_way += 1 if int(stats.get("hlod_stream_pages_capacity", -1)) < pages else 0
			pages = int(stats.get("hlod_stream_pages_capacity", -1))
			if not _check(pages > 0 and gave_way <= 1, "%s: the pool gave way %d times for one change of size, now %d pages" % [at, gave_way, pages]):
				return false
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
		var cut := {} if held or kept or stats.get("hlod_stream_pages_capacity") == kept_pages else _cut(stats, row, casting)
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
			"scaled": scaled, "shadow_transfers": transferred, "peak": peak, "pool_gave_way": gave_way}
	return true


# Two blue markers in the same object chunk. A mesh covers only the
# lower marker. Both move every frame while the camera moves separately.
func _moving_markers(view: SubViewport, plate: MeshInstance3D) -> GaussianSplatNode3D:
	var asset := GaussianSplatAsset.new()
	var positions := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var opacity := PackedFloat32Array()
	var dc := PackedFloat32Array()
	for i in MARKER_SPLATS:
		var p := Vector3((i % 8 - 3.5) * 0.01, ((i >> 3) % 4 - 1.5) * 0.01, 0.0)
		if i >= MARKER_SPLATS / 2:
			p += COVERED
		positions.append_array(PackedFloat32Array([p.x, p.y, p.z]))
		rotations.append_array(PackedFloat32Array([0.0, 0.0, 0.0, 1.0]))
		scales.append_array(PackedFloat32Array([0.010, 0.010, 0.010]))
		opacity.append(6.0)
		dc.append_array(PackedFloat32Array([-1.7, -1.7, 1.7]))
	asset.set_splat_count(MARKER_SPLATS)
	asset.set_positions(positions)
	asset.set_rotations(rotations)
	asset.set_scales(scales)
	asset.set_sh_dc_coefficients(dc)
	asset.set_opacity_logits(opacity)
	var marker := GaussianSplatNode3D.new()
	marker.set_splat_asset(asset)
	marker.position = Vector3(-1.42, 0.32, MARKER_Z)
	marker.set_cast_shadow(true)
	marker.set_wind_override_enabled(true)
	marker.set_wind_enabled(true)
	marker.set_wind_strength(0.1)
	marker.set_wind_direction(Vector3(-1.42, 0.5, -1.6).normalized())
	marker.set_wind_frequency(5.0)
	view.add_child(marker)
	var mesh := BoxMesh.new()
	mesh.size = Vector3(1.3, 0.44, 0.06)
	plate.mesh = mesh
	plate.position = Vector3(-1.065, -0.165, -1.2)
	plate.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	view.add_child(plate)
	return marker


func _blue_at(img: Image, at: Vector2) -> int:
	var tally := 0
	for y in range(-2, 3):
		for x in range(-2, 3):
			var uv := Vector2i(at) + Vector2i(x, y)
			if not Rect2i(Vector2i.ZERO, img.get_size()).has_point(uv):
				return -1
			var pixel := img.get_pixelv(uv)
			if pixel.b > 0.15 and pixel.b > 2.0 * maxf(pixel.r, pixel.g):
				tally += 1
	return tally


func _object_price(stats: Dictionary) -> Dictionary:
	return {"reserve": stats.get("hlod_pool_reserve_bytes"), "object": stats.get("hlod_budget_class_o_bytes"),
			"records": stats.get("hlod_world_overlap_budget_records"), "capacity": stats.get("hlod_overlap_capacity_records"),
			"demand": stats.get("hlod_instance_reserve_records")}


func _object_resize(world: GaussianSplatWorld, start: Vector2i) -> bool:
	var view := SubViewport.new()
	view.own_world_3d = true
	view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	view.msaa_3d = Viewport.MSAA_DISABLED
	view.size = start
	get_root().add_child(view)
	var node := _growth_scene(view, world, true)
	var plate := MeshInstance3D.new()
	plate.visible = false
	view.get_camera_3d().position.x = -0.16
	var marker := _moving_markers(view, plate)
	if (await _settle_shadow(view, node, start, "object startup")).is_empty():
		return false
	var renderer := node.get_renderer()
	var startup_cut := {}
	var idle := 0
	while idle < 10:
		var start_row := await _shadow_frame(view, node)
		var current := renderer.get_render_stats()
		var in_time := Time.get_ticks_msec() < _deadline
		if not _check(in_time, "" if in_time else "Object startup: %s" % _timeout_details(current, idle)):
			return false
		var cut := _cut(current, start_row, true) if start_row["drawn"] else {}
		idle = idle + 1 if not cut.is_empty() and cut == startup_cut else 0
		startup_cut = cut
	var camera := view.get_camera_3d()
	var img := view.get_texture().get_image()
	var initial_price := _object_price(renderer.get_render_stats())
	var control := _blue_at(img, camera.unproject_position(marker.position + COVERED))
	if not _check(control > 0, "Covered marker must be visible without the plate"):
		return false
	plate.visible = true
	var samples := {}
	var targets := [WIDE, SIDE] if start == SIDE else [SIDE, WIDE]
	for target in targets:
		var before := renderer.get_render_stats()
		var prior := view.size
		view.size = target
		if prior == WIDE:
			# The larger grid is kept for a while. The frames counted below start shortly before it goes, so that the object and the
			# camera move across the change of the pool, as they do for a growing view.
			var until := Time.get_ticks_msec() + GRID_KEPT_MSEC - 500
			while Time.get_ticks_msec() < until:
				var row := await _shadow_frame(view, node)
				if not _check(row["drawn"] and _shadowed(row), "object %s in the larger grid: %s" % [target, row]):
					return false
			var kept := renderer.get_render_stats()
			if not _check(kept.get("hlod_stream_pages_capacity") == before.get("hlod_stream_pages_capacity")
					and kept.get("hlod_resize_shadow_transfers") == before.get("hlod_resize_shadow_transfers"), "object %s: the pool changed early" % target):
				return false
			before = kept
		var frame := int(before.get("frame_count", -1))
		var initial := frame
		var scaled := 0
		var stable := 0
		var peak := 0
		var last_cut := {}
		var transfers := 0
		var moving := true
		var low := 25
		var object_splats := 0
		var moving_transfers := 0
		var last_light_frame := int(before.get("hlod_light_view_frame", -1))
		while stable < 10:
			var step := frame - initial
			var sign_x := 1.0 if step % 2 == 0 else -1.0
			var prior_camera := camera.position
			var prior_object := marker.position
			# Ends on the side the camera started on: after an odd step.
			moving = step < 12 or (moving and prior == WIDE and (transfers == 0 or step % 2 == 1))
			if moving:
				camera.position.x = sign_x * 0.16
				marker.position.y = 0.5 + sign_x * 0.18
				camera.force_update_transform()
				marker.force_update_transform()
			var row := await _shadow_frame(view, node)
			var stats := renderer.get_render_stats()
			frame += 1
			var at := "object %s step %d" % [target, step]
			var current_frame: bool = Time.get_ticks_msec() < _deadline and stats.get("frame_count") == frame
			if not _check(current_frame, "" if current_frame else "%s: stale frame or deadline (%s)" % [at, _timeout_details(stats, stable)]):
				return false
			if not _check(row["drawn"] and row["streaming"] and stats.get("hlod_budget_admission") == "stream"
					and stats.get("hlod_budget_g_bytes") == LIMIT and 0 < row["owned"] and row["owned"] <= row["peak"] and row["peak"] <= LIMIT
					and row["refused"] == 0 and row["gave_way"] == 0 and stats.get("hlod_resize_cancelled") == 0
					and stats.get("hlod_stream_nonresident_drawn") == 0 and stats.get("hlod_refused_views") == before.get("hlod_refused_views", -1)
					and int(stats.get("hlod_refused_views", -1)) >= 0, "%s: refused or over budget %s" % [at, row]):
				return false
			peak = maxi(peak, int(row["peak"]))
			last_light_frame += 1
			var records := int(stats.get("hlod_instance_draw_records", -1))
			var casters := int(stats.get("shadow_caster_light_view_objects", -1))
			var objects := int(stats.get("shadow_casters_rastered", -1)) - int(stats.get("shadow_caster_world_cut_splats", -1))
			if not _check(stats.get("hlod_instance_visible_objects") == 1 and stats.get("hlod_instance_admitted_objects") == 1
					and stats.get("hlod_instance_refused_objects") == 0 and stats.get("hlod_object_admission_refusals") == 0
					and stats.get("hlod_instance_region_records") == MARKER_SPLATS and stats.get("hlod_instance_reserve_splats") == MARKER_SPLATS
					and records > 0 and stats.get("hlod_light_view_frame") == last_light_frame and last_light_frame > 0
					and stats.get("hlod_light_views_ready") == 4 and stats.get("shadow_caster_world_cut_passes") == 4
					and stats.get("shadow_caster_rows_current") == true and stats.get("shadow_caster_frame") == frame - 1
					and stats.get("shadow_light_frame") == frame - 1
					and stats.get("shadow_caster_passes_cast") == 4 and stats.get("shadow_caster_passes_refused") == 0
					and 0 < casters and casters <= 4 and stats.get("shadow_caster_light_view_objects_refused") == 0
					and int(stats.get("shadow_caster_world_cut_splats", -1)) > 0 and objects >= MARKER_SPLATS
					and objects == MARKER_SPLATS * casters and _shadowed(row),
					"%s: object or caster missing (%d records, %d objects, %d caster splats)" % [at, records, casters, objects]):
				return false
			object_splats = objects if step == 0 else mini(object_splats, objects)
			var held: Variant = stats.get("hlod_resize_scaled")
			if not _check(held is bool and stats.get("stage_metrics_valid") == true
					and stats.get("hlod_resize_target") == target and stats.get("hlod_resize_composited") == held
					and stats.get("hlod_resize_raster") == (prior if held else target)
					and stats.get("stage_composite_status") == "success" and stats.get("stage_composite_depth_test_honored") == true
					and (not held or stats.get("stage_raster_status") == "success"), "%s: no live depth-tested image" % at):
				return false
			img = view.get_texture().get_image()
			var front := _blue_at(img, camera.unproject_position(marker.position))
			var hidden := _blue_at(img, camera.unproject_position(marker.position + COVERED))
			# Stationary camera or stale object rows would put the marker at
			# a different X or Y. Check the opposite positions separately.
			var dx := camera.position - prior_camera if moving else Vector3(camera.position.x * 2.0, 0, 0)
			var dy := prior_object - marker.position if moving else Vector3(0, 1.0 - marker.position.y * 2.0, 0)
			var old_camera := _blue_at(img, camera.unproject_position(marker.position + dx))
			var old_row := _blue_at(img, camera.unproject_position(marker.position + dy))
			var old_frame := _blue_at(img, camera.unproject_position(marker.position + dx + dy))
			if not _check(front > 0 and hidden == 0 and old_camera == 0 and old_row == 0 and old_frame == 0,
					"%s: blue pixels current/hidden/stale camera/row/frame %s" % [at, [front, hidden, old_camera, old_row, old_frame]]):
				return false
			low = mini(low, front)
			if held:
				scaled += 1
			transfers = int(stats.get("hlod_resize_shadow_transfers", -1)) - int(before.get("hlod_resize_shadow_transfers", -1))
			if moving:
				moving_transfers = transfers
			var cut := {} if held or moving else _cut(stats, row, true)
			stable = stable + 1 if not cut.is_empty() and cut == last_cut else 0
			last_cut = cut
		if not _check(int(before.get("hlod_resize_shadow_transfers", -1)) >= 0 and moving_transfers > 0
				and transfers >= moving_transfers and (start != SIDE or target != WIDE or scaled > 0), "No loaded resize transfer with object at %s" % target):
			return false
		var price := _object_price(renderer.get_render_stats())
		if target == start and not _check(price == initial_price and startup_cut == last_cut,
				"Object pose changed price or cut after resize: %s vs %s" % [[initial_price, startup_cut], [price, last_cut]]):
			return false
		var key := "grow" if target == WIDE else "return"
		if start == WIDE:
			key = "regrow" if target == WIDE else "shrink"
		samples[key] = {"frames": frame - initial, "peak": peak, "scaled": scaled,
				"transfers": transfers, "moving_transfers": moving_transfers, "marker_pixels_min": low, "caster_splats_min": object_splats,
				"pages": last_cut["pages"], "price": price, "cut": last_cut}
	_metrics["object" if start == SIDE else "object_reverse"] = {"uncovered": control, "initial_price": initial_price,
			"initial_cut": startup_cut, "samples": samples}
	view.queue_free()
	await process_frame
	return true


func _run() -> void:
	_report = GsRuntimeReport.new(LIVE_SCENARIO)
	_metrics = {"samples": {}}
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RenderingDevice required"):
		return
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
	for start in [SIDE, WIDE]:
		if not await _object_resize(world, start):
			return
	var small: Dictionary = _metrics["object"]
	var large: Dictionary = _metrics["object_reverse"]
	for pair in [[small, large["samples"]["shrink"]], [large, small["samples"]["grow"]]]:
		if not _check(pair[0]["initial_price"] == pair[1]["price"] and pair[0]["initial_cut"] == pair[1]["cut"],
				"Object pose differs across cold starts: %s vs %s" % [pair[0]["initial_price"], pair[1]["price"]]):
			return
	if not _check(Time.get_ticks_msec() < _deadline, "Proof completed after deadline"):
		return
	_metrics["live_output"] = "passed"
	_emit_metrics()
	_report.emit_pass()
	quit(0)
