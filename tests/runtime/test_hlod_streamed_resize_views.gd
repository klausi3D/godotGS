extends SceneTree

# Target-backed proof for the streamed HLOD route's tile grid (D1 resize fix). A streamed world never runs a canonical
# frame after startup, so the grid has to follow each view's size: window resizes, many distinct sizes (the ledgers must
# track live bytes), two views of different sizes in the same frame, a memory refusal, and recovery from it by a smaller view.
# Functional signal only: every frame that claims to be active must also light pixels.
const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Streamed HLOD Resize Views"
const TIMEOUT_MSEC := 150_000
const STARTUP_MSEC := 40_000
# Test hook for the deadline discrimination proof: `-- --startup-msec=N` can only tighten STARTUP_MSEC.
const STARTUP_MSEC_ARG := "--startup-msec="
const MAIN := Vector2i(320, 180)
const SPLATS := 120000
# 7: streams under this budget, so a larger view has to shrink its pool.
const BUDGET_SPLATS := 240000
const BUDGET_MB := 128
const PATH_FRAMES := 180
# 4b: frames the smaller view has to draw again after an over-limit route (see its use).
const RECOVERY_FRAMES := 24
# Section 5: a floor shadow ratio (_shadow_ratio) below this is the splats' shadow. Measured on the RTX 3090 with this floor,
# light and world, 2026-12-15: with the shadow 0.0 (640x360, whole pool) and 0.483 (960x540, shrunk pool, the coarser cut);
# without it 0.923 to 1.093. 0.7 is the middle between the two groups, (0.483 + 0.923) / 2.
const SHADOW_RATIO_MAX := 0.7

var _report := GsRuntimeReport.new(SCENARIO)
var _scene: Node3D
var _node: GaussianSplatWorld3D
var _renderer: GaussianSplatRenderer
var _subvp: SubViewport
var _metrics: Dictionary = {"streamed_resize_status": "not_started"}
var _deadline := 0
var _paged_world: GaussianSplatWorld
var _paged_path := ""
var _failure_started := false


func _init() -> void:
	call_deferred("_run")


func _emit_metrics() -> void:
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics, "", false, true)])


func _cleanup() -> bool:
	if _renderer != null:
		_renderer.test_set_hlod_route_limit_override(0)
		_renderer.test_set_hlod_own_view_grids(false)
	if _node != null:
		_node.clear_world()
	_renderer = null
	_node = null
	if _scene != null:
		_scene.queue_free()
	_scene = null
	_paged_world = null
	if _paged_path.is_empty():
		return true
	# Let scene/director teardown drain the streamer before deleting its source.
	# On Windows an outstanding read may hold the file; keep pumping, without a
	# new timeout or a fixed frame allowance, until the original deadline.
	while not _paged_path.is_empty():
		await RenderingServer.frame_post_draw
		if not FileAccess.file_exists(_paged_path) or DirAccess.remove_absolute(ProjectSettings.globalize_path(_paged_path)) == OK:
			_paged_path = ""
			return true
		if Time.get_ticks_msec() >= _deadline:
			break
	push_error("%s Paged page-store fixture teardown did not release its source file within deadline" % GsRuntimeReport.FAIL_MARKER)
	return false


func _finish_failure() -> void:
	await _cleanup()
	quit(1)


func _fail(reason: String) -> void:
	if _failure_started:
		return
	_failure_started = true
	_metrics["streamed_resize_status"] = "failed"
	_metrics["reason"] = reason
	push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	_emit_metrics()
	_finish_failure.call_deferred()


func _check(condition: bool, reason: String) -> bool:
	if not condition:
		_fail(reason)
		return false
	_report.ok()
	return true


func _lit(image: Image) -> int:
	if image == null or image.is_empty():
		return 0
	var lit := 0
	for y in range(0, image.get_height(), 2):
		for x in range(0, image.get_width(), 2):
			var pixel := image.get_pixel(x, y)
			if pixel.r > 0.0 or pixel.g > 0.0 or pixel.b > 0.0:
				lit += 1
	return lit


# One drawn frame of the renderer: its stats plus the lit pixels of the main window (and of the second view when present).
func _frame() -> Dictionary:
	await RenderingServer.frame_post_draw
	var stats := _renderer.get_render_stats()
	var sample := {
		"active": bool(stats.get("hlod_active", false)),
		"reason": str(stats.get("hlod_reason", "")),
		"streaming": bool(stats.get("hlod_streaming", false)),
		"refused_views": int(stats.get("hlod_refused_views", 0)),
		"last_refusal": str(stats.get("hlod_last_refusal_reason", "")),
		"has_owned": stats.has("hlod_owned_byte_upper_bound"),
		"owned": int(stats.get("hlod_owned_byte_upper_bound", 0)),
		"ready": int(stats.get("hlod_stream_ready_frames", 0)),
		"source_generation": int(stats.get("hlod_source_generation", 0)),
		"has_paged_fields": stats.has("hlod_stream_paged") and stats.has("hlod_stream_page_store_active") and stats.has("hlod_stream_nonresident_drawn") and stats.has("hlod_stream_payload_reads_total"),
		"paged": bool(stats.get("hlod_stream_paged", false)),
		"page_store_active": bool(stats.get("hlod_stream_page_store_active", false)),
		"nonresident_drawn": int(stats.get("hlod_stream_nonresident_drawn", -1)),
		"payload_reads": int(stats.get("hlod_stream_payload_reads_total", 0)),
		# ADR A7a: shared-owner admission. Absent (-1) is never read as a pass.
		"owners": int(stats["hlod_stream_owners"]) if stats.get("hlod_stream_owners") != null else -1,
		"transition_state": int(stats.get("hlod_stream_transition_state", -1)),
		"owner_drawn_evicted": int(stats["hlod_stream_evicted_owner_drawn_total"]) if stats.get("hlod_stream_evicted_owner_drawn_total") != null else -1,
		"owner_starved": int(stats["hlod_stream_owner_starved_passes_total"]) if stats.get("hlod_stream_owner_starved_passes_total") != null else -1,
		"evicted_total": int(stats.get("hlod_stream_evicted_total", -1)),
		"stall_frames": int(stats.get("hlod_stream_stall_frames", -1)),
		"legacy_forced": bool(stats.get("hlod_stream_legacy_shared_owners_forced", false)),
		"pages_capacity": int(stats.get("hlod_stream_pages_capacity", -1)),
		"pages_resident": int(stats.get("hlod_stream_pages_resident", -1)),
		"desired_nodes": int(stats.get("hlod_stream_desired_nodes", -1)),
		"drawn_nodes": int(stats.get("hlod_stream_drawn_nodes", -1)),
		"world_records": int(stats.get("hlod_world_draw_records", -1)),
		"repriced": int(stats.get("hlod_frame_over_budget_repriced_frames", -1)),
		"grid_releases": int(stats.get("hlod_repriced_grid_releases", -1)),
		"scratch_released": int(stats.get("hlod_scratch_sizes_released", -1)),
		"lit": _lit(get_root().get_texture().get_image()),
		"sub_lit": 0,
		"win": get_root().size,
		"grid": _renderer.test_get_hlod_view_grid(),
	}
	if _subvp != null:
		sample["sub_lit"] = _lit(_subvp.get_texture().get_image())
	return sample


func _set_size(size: Vector2i) -> void:
	get_root().size = size


# Runs `count` frames at the current size; the first `settle` are not judged.
func _run_frames(count: int, settle: int) -> Array:
	var rows: Array = []
	for i in range(count):
		if Time.get_ticks_msec() > _deadline:
			_fail("deadline while running frames")
			return []
		var row: Dictionary = await _frame()
		rows.append(row)
	return rows.slice(settle)


var _last_row_text := ""
var _last_row: Dictionary = {}


# The 1-based index of the first of up to `limit` frames that is streamed, active and lit; 0 when none is.
func _first_drawn(limit: int) -> int:
	for i in range(limit):
		var rows := await _run_frames(1, 0)
		if rows.is_empty():
			return 0
		var row: Dictionary = rows[0]
		_last_row = row
		_last_row_text = "at %s, reason %s, active %s, streaming %s, lit %d" % [row["win"], row["reason"], row["active"], row["streaming"], row["lit"]]
		if bool(row["streaming"]) and bool(row["active"]) and int(row["lit"]) > 0:
			return i + 1
	return 0


func _all_drawn(rows: Array, label: String) -> bool:
	if not _check(not rows.is_empty(), "%s: no frames" % label):
		return false
	for row in rows:
		if not _check(bool(row["streaming"]), "%s: world is not streamed (at %s, reason %s, active %s, lit %d)" % [label, row["win"], row["reason"], row["active"], row["lit"]]):
			return false
		if not _check(bool(row["has_owned"]) and int(row["owned"]) > 0, "%s: route bytes stat missing or zero" % label):
			return false
		if not _check(bool(row["active"]) and int(row["lit"]) > 0, "%s: frame not active+lit at %s (reason %s, lit %d)" % [label, row["win"], row["reason"], row["lit"]]):
			return false
	# Every size change of this scenario must replace the tile grid (_own_grids). Two views of different sizes take turns in it.
	return _subvp != null or _check_own_grid(rows[-1]["grid"], rows[-1]["win"], label)


# This scenario is about grids that are replaced: views that grow, shrink and grow again. The route keeps a larger grid for a smaller view
# (#1844), and nothing would be replaced here. So each renderer is told to give every view a grid of its own size.
# What ships, the kept grid, is covered by "Streamed HLOD Live Output", "Streamed HLOD Changing Resolution" and the RouteBudget cases.
func _own_grids(renderer: GaussianSplatRenderer, enabled: bool) -> bool:
	if not _check(renderer != null and renderer.has_method("test_set_hlod_own_view_grids"), "forcing premise: no test_set_hlod_own_view_grids"):
		return false
	renderer.test_set_hlod_own_view_grids(enabled)
	return true


# After a size change that settled: the grid has the size of the view. The one before had the size of the view before, so it was replaced.
func _check_own_grid(grid: Vector2i, size: Vector2i, label: String) -> bool:
	return _check(grid == size, "%s: forcing premise: the view of %s is drawn into a grid of %s" % [label, size, grid])


func _build_world(count := SPLATS) -> GaussianSplatWorld:
	var rng := RandomNumberGenerator.new()
	rng.seed = 7
	var data := GaussianData.new()
	data.resize(count)
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	var coefficients := PackedFloat32Array()
	for i in range(count):
		var p := Vector3(rng.randfn(0.0, 1.2), rng.randfn(0.0, 0.8), rng.randfn(0.0, 1.2))
		# Dyadic positions: the HLOD exact-reconstruction check (hlod_center_reconstruction_not_exact) needs values the
		# lattice represents exactly.
		p = Vector3(roundf(p.x * 32.0) / 32.0, roundf(p.y * 32.0) / 32.0, roundf(p.z * 32.0) / 32.0)
		positions.append(p + Vector3(0.0, 0.0, -6.0))
		scales.append(Vector3(0.0625, 0.0625, 0.0625))
		rotations.append(Quaternion())
		opacities.append(0.9)
		coefficients.append_array(PackedFloat32Array([0.75, 0.625, 0.5]))
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(coefficients)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if world.bake_hlod() != OK or not world.has_hlod_tree():
		return null
	return world


func _run_paged_page_store_proof(world: GaussianSplatWorld) -> bool:
	# save_hlod_paged(path) exposes no codec argument and writes codec-none.
	# The targetless GPU doctest covers GSQ; this arm proves the native publisher.
	_paged_path = "user://hlod_page_store_resize_%d_%d.gsplatworld" % [OS.get_process_id(), Time.get_ticks_usec()]
	if not _check(world.save_hlod_paged(_paged_path) == OK, "Paged page-store fixture save_hlod_paged failed"):
		return false
	_paged_world = ResourceLoader.load(_paged_path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatWorld
	if not _check(_paged_world != null and _paged_world.has_hlod_paged_source() and not _paged_world.has_resident_gaussian_data(), "Paged page-store fixture did not reload as a V4 paged world"):
		return false
	var previous_source := int(_renderer.get_render_stats().get("hlod_source_generation", 0))
	_node.world = _paged_world # The setter reapplies the world through the real publisher.
	var observed_source := false
	var sampled := 0
	var stable := 0
	var reads := 0
	var last: Dictionary = {}
	while Time.get_ticks_msec() < _deadline:
		var row: Dictionary = await _frame()
		# A completed sample must meet the bound, including the readiness sample.
		if Time.get_ticks_msec() >= _deadline:
			break
		if not observed_source:
			# Do not mislabel the preceding resident world's last observation as
			# a paged frame. Judge every frame once the new bundle is published,
			# including loading frames before any node is ready to draw.
			if int(row["source_generation"]) == 0 or int(row["source_generation"]) == previous_source:
				continue
			observed_source = true
		sampled += 1
		last = row
		if not _check(bool(row["has_paged_fields"]), "Paged frame is missing mandatory page-store/streaming renderer stats"):
			return false
		if not _check(bool(row["paged"]), "Paged frame lost hlod_stream_paged"):
			return false
		if not _check(bool(row["page_store_active"]), "Paged frame is not using ResourceState's active PayloadPageStore"):
			return false
		if not _check(int(row["nonresident_drawn"]) == 0, "Paged frame drew a nonresident HLOD node"):
			return false
		reads = maxi(reads, int(row["payload_reads"]))
		stable = stable + 1 if bool(row["active"]) and int(row["lit"]) > 0 and reads > 0 else 0
		if stable >= 3:
			break
	_metrics["paged_page_store"] = {"codec": "none", "sampled_frames": sampled, "payload_reads": reads, "last_frame": last}
	if not _check(Time.get_ticks_msec() < _deadline, "Paged page-store route never reached active, lit frames with payload reads within deadline"):
		return false
	if not _check(observed_source and sampled > 0 and reads > 0 and stable >= 3, "Paged page-store route did not publish a new source, read payloads, and finish active and lit"):
		return false
	return true


func _run_two_owner_path(camera: Camera3D, subcam: Camera3D) -> bool:
	var frames := 0
	var sub_lit_frames := 0
	var owner_frames := 0
	var max_stall := 0
	var max_owner_drawn_evicted := 0
	var max_desired := 0
	var max_drawn := 0
	var states := {}
	# The second view looks closely at the left half of the cloud, the main view orbits the right half: different,
	# overlapping cuts (both share the coarse ancestors).
	subcam.position = Vector3(-2.2, 0.0, -3.5)
	subcam.look_at(Vector3(-1.5, 0.0, -6.0), Vector3.UP)
	if not await _settle_two_views("two-owner path start"):
		return false
	var start: Dictionary = await _frame()
	var start_evicted := int(start["evicted_total"])
	for i in range(PATH_FRAMES):
		if not _check(Time.get_ticks_msec() < _deadline, "deadline during the two-owner camera path"):
			return false
		var t := TAU * float(i) / float(PATH_FRAMES)
		camera.position = Vector3(1.5 + 2.0 * sin(t), 0.3 * sin(2.0 * t), -6.0 + 2.0 * cos(t))
		camera.look_at(Vector3(1.5, 0.0, -6.0), Vector3.UP)
		var row: Dictionary = await _frame()
		# The deadline binds every sample (tests/AGENTS.md, PR #881).
		if not _check(Time.get_ticks_msec() < _deadline, "deadline during the two-owner camera path"):
			return false
		frames += 1
		if not _check(bool(row["active"]) and int(row["lit"]) > 0, "two-owner path frame %d: main view not active+lit (reason %s)" % [i, row["reason"]]):
			return false
		if int(row["sub_lit"]) > 0:
			sub_lit_frames += 1
		if not _check(int(row["nonresident_drawn"]) == 0, "two-owner path frame %d: a drawn node was not resident" % i):
			return false
		if not _check(int(row["owners"]) >= 0 and int(row["owner_drawn_evicted"]) >= 0, "two-owner path frame %d: shared-owner stats missing" % i):
			return false
		if int(row["owners"]) >= 2:
			owner_frames += 1
		states[int(row["transition_state"])] = true
		max_stall = maxi(max_stall, int(row["stall_frames"]))
		max_desired = maxi(max_desired, int(row["desired_nodes"]))
		max_drawn = maxi(max_drawn, int(row["drawn_nodes"]))
		max_owner_drawn_evicted = maxi(max_owner_drawn_evicted, int(row["owner_drawn_evicted"]))
	var last: Dictionary = await _frame()
	_metrics["two_owner_path"] = {"frames": frames, "sub_lit_frames": sub_lit_frames, "owner_frames": owner_frames,
		"transition_states": states.keys(), "max_stall_frames": max_stall, "owner_drawn_evicted": max_owner_drawn_evicted,
		"evicted_during_path": int(last["evicted_total"]) - start_evicted, "owner_starved_passes": int(last["owner_starved"]),
		"legacy_forced": bool(last["legacy_forced"]), "pages_capacity": int(last["pages_capacity"]),
		"pages_resident": int(last["pages_resident"]), "max_desired_nodes": max_desired, "max_drawn_nodes": max_drawn}
	if not _check(sub_lit_frames == frames, "two-owner path: second view blank in %d of %d frames" % [frames - sub_lit_frames, frames]):
		return false
	if not _check(owner_frames == frames, "two-owner path: shared-owner admission served %d of %d frames" % [owner_frames, frames]):
		return false
	if not _check(not states.has(3), "two-owner path: the legacy shared-owner path (unsupported_owners) was taken"):
		return false
	if not _check(max_owner_drawn_evicted == 0, "two-owner path: %d nodes another view's latest cut draws were evicted" % max_owner_drawn_evicted):
		return false
	if not _check(max_stall < 60, "two-owner path: demand stalled for %d frames (LOADING livelock)" % max_stall):
		return false
	# evicted_during_path is reported, not required: the view caps keep this small tree's two cuts inside the atlas, so
	# the owner-hold zero rule is proven by the CPU doctest (two owners keep each other's drawn and transition nodes).
	camera.transform = Transform3D.IDENTITY # Later sections run from the startup pose.
	return await _settle_two_views("two-owner path end")


# Samples of the world's splats: they are tinted, the floor of section 5 is grey under a white light.
func _tinted(image: Image) -> int:
	var count := 0
	for y in range(0, image.get_height(), 4):
		for x in range(0, image.get_width(), 4):
			var pixel := image.get_pixel(x, y)
			if pixel.r > 0.05 and pixel.r > pixel.b * 1.15:
				count += 1
	return count


# Mean brightness of the floor where the cloud's shadow falls over that of the mirrored floor beside it: about 1 without the
# shadow, about 0 with it. -1: the lit floor itself is not there.
func _shadow_ratio(image: Image, camera: Camera3D) -> float:
	var means: Array[float] = []
	for point in [Vector3(4.0, -2.5, -6.0), Vector3(-4.0, -2.5, -6.0)]:
		var at := Vector2i(camera.unproject_position(point))
		var sum := 0.0
		for y in range(-3, 4):
			for x in range(-3, 4):
				sum += image.get_pixelv(at + Vector2i(x, y)).get_luminance()
		means.append(sum / 49.0)
	return means[0] / means[1] if means[1] > 0.02 else -1.0


# The splats' shadow is on the floor in this frame (_shadow_frame).
func _shadowed(row: Dictionary) -> bool:
	return float(row["ratio"]) >= 0.0 and float(row["ratio"]) < SHADOW_RATIO_MAX


# One drawn frame of section 5: the world is drawn (stats and tinted pixels), and the floor's shadow ratio.
func _shadow_frame(view: SubViewport, node: GaussianSplatWorld3D) -> Dictionary:
	await RenderingServer.frame_post_draw
	var renderer := node.get_renderer()
	var stats := renderer.get_render_stats() if renderer != null else {}
	var image := view.get_texture().get_image()
	var empty := image == null or image.is_empty()
	return {
		"drawn": not empty and bool(stats.get("hlod_active", false)) and int(stats.get("hlod_world_draw_records", 0)) > 0 and _tinted(image) > 0,
		"ratio": -1.0 if empty else _shadow_ratio(image, view.get_camera_3d()),
		"streaming": bool(stats.get("hlod_streaming", false)),
		"reason": str(stats.get("hlod_reason", "")),
		"owned": int(stats.get("hlod_owned_byte_upper_bound", 0)),
		"pages": int(stats.get("hlod_stream_pages_capacity", -1)),
		"refused": int(stats.get("hlod_shadow_rows_contract_refusals", -1)),
		"gave_way": int(stats.get("hlod_shadow_rows_gave_way_frames", -1)),
		"repriced": int(stats.get("hlod_view_growth_repriced_frames", -1)),
		"peak": int(stats.get("hlod_route_peak_bytes", -1)),
		"splats": int(stats.get("hlod_selected_splats", -1)),
		"grid": renderer.test_get_hlod_view_grid() if renderer != null else Vector2i(),
	}


# The last of 10 drawn frames in a row at `size`; empty (and failed) when the deadline came first.
func _settle_shadow(view: SubViewport, node: GaussianSplatWorld3D, size: Vector2i, label: String) -> Dictionary:
	view.size = size
	var drawn := 0
	var row: Dictionary = {}
	while drawn < 10:
		row = await _shadow_frame(view, node)
		if not _check(Time.get_ticks_msec() < _deadline, "%s: the world did not draw before the deadline (reason %s)" % [label, row["reason"]]):
			return {}
		drawn = drawn + 1 if bool(row["drawn"]) else 0
	return row


# The same in a scene of this scenario, where the view must have got a grid of its own. The scenarios that extend this script keep theirs.
func _settle_own_grid(view: SubViewport, node: GaussianSplatWorld3D, size: Vector2i, label: String) -> Dictionary:
	if not _own_grids(node.get_renderer(), true):
		return {}
	var row := await _settle_shadow(view, node, size, label)
	return row if not row.is_empty() and _check_own_grid(row["grid"], size, label) else {}


# #1714: a larger view whose grid needs half of the pool's bytes, while a shadow light latches the world's shadow rows before
# the publication. Only the publication knows that need, so it was refused over the latched rows in every frame and the world
# stayed dark for good. The same step without cast_shadow, in the same run, is the measure: at most one dark frame more (the
# refused one), and the splats' shadow on the floor is back.
# One step, each arm in a World3D and with a renderer of its own: a route that was re-priced before stays dark after such a
# step without any shadow light too (#1716, repeated growth). Shown under this test's 16 MB atlas limit only: without it, under
# the project's route budget alone, one such step leaves the world dark without a shadow light too (#1716).
func _run_growth_under_shadow_light(world: GaussianSplatWorld, page_bytes: int) -> bool:
	var dark_without := -1
	var report := {}
	for casting in [false, true]:
		var arm := "growth with cast_shadow" if casting else "growth without cast_shadow"
		var view := SubViewport.new()
		view.own_world_3d = true
		view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
		view.msaa_3d = Viewport.MSAA_DISABLED
		get_root().add_child(view)
		var row := await _growth_step(view, world, casting, arm, page_bytes)
		view.queue_free()
		if row.is_empty():
			return false
		report[arm] = row
		_metrics["shadow_light_growth"] = report
		if not casting:
			dark_without = int(row["dark"])
			continue
		if not _check(int(row["refused"]) > 0, "%s: forcing premise: no publication was refused over latched shadow rows" % arm):
			return false
		if not _check(int(row["dark"]) <= dark_without + 1, "%s: %d dark frames, %d without cast_shadow" % [arm, row["dark"], dark_without]):
			return false
		if not _check(int(row["shadow_frames"]) == 8, "%s: the splats' shadow is on the floor in %d of the last 8 frames (ratio %f)" % [arm, row["shadow_frames"], row["shadow_ratio"]]):
			return false
	return true


# A camera, a lit floor with a shadow light, and the world, in `view`'s own World3D.
func _growth_scene(view: SubViewport, world: GaussianSplatWorld, casting: bool) -> GaussianSplatWorld3D:
	var camera := Camera3D.new()
	camera.fov = 70.0
	camera.near = 0.1
	camera.far = 100.0
	view.add_child(camera)
	camera.make_current()
	var material := StandardMaterial3D.new()
	material.albedo_color = Color(0.6, 0.6, 0.6)
	material.roughness = 1.0
	var plane := PlaneMesh.new()
	plane.size = Vector2(20, 20)
	plane.material = material
	var ground := MeshInstance3D.new()
	ground.mesh = plane
	ground.position = Vector3(0, -2.5, -6)
	view.add_child(ground)
	var light := DirectionalLight3D.new()
	light.light_energy = 0.8
	light.directional_shadow_max_distance = 40.0
	light.shadow_enabled = true
	view.add_child(light)
	light.look_at_from_position(Vector3.ZERO, Vector3(1.6, -1.0, 0.0), Vector3.FORWARD)
	var node := GaussianSplatWorld3D.new()
	node.set_auto_apply_on_ready(false)
	node.world = world
	node.set_hlod_tau_px(8.0)
	view.add_child(node)
	node.set_cast_shadow(casting)
	node.apply_world()
	return node


# The step of one arm: its measurements, or empty (and failed).
func _growth_step(view: SubViewport, world: GaussianSplatWorld, casting: bool, arm: String, page_bytes: int) -> Dictionary:
	const SMALL := Vector2i(640, 360)
	const LARGE := Vector2i(960, 540)
	const STABLE_FRAMES := 8
	var node := _growth_scene(view, world, casting)
	var wide := await _settle_own_grid(view, node, LARGE, arm + ", larger view without a limit")
	if wide.is_empty():
		return {}
	var small := await _settle_own_grid(view, node, SMALL, arm + ", small view without a limit")
	if small.is_empty():
		return {}
	if not _check(bool(small["streaming"]), "%s: forcing premise: the world does not stream" % arm):
		return {}
	# The shadow is the splats': present only while the world casts. Both directions, or the caller's check sees nothing.
	if not _check(float(small["ratio"]) >= 0.0 and (float(small["ratio"]) < SHADOW_RATIO_MAX) == casting, "%s: floor shadow ratio %f before the growth" % [arm, small["ratio"]]):
		return {}
	var limit := maxi(int(small["owned"]) + 512 * 1024, int(wide["owned"]) - int(small["pages"]) * page_bytes / 2)
	if not _check(limit < int(wide["owned"]), "%s: forcing premise: the limit %d holds the larger view with its whole pool (%d)" % [arm, limit, wide["owned"]]):
		return {}
	var renderer := node.get_renderer()
	renderer.test_set_hlod_route_limit_override(limit)
	view.size = LARGE
	var dark := 0
	var last_dark := -1
	var shadow_frames := 0
	var row: Dictionary = {}
	var frames := 0
	# Streaming workers bring the world back, so this waits for the state, bound by the deadline; a frame that shows it but ended
	# past the deadline does not count.
	while true:
		row = await _shadow_frame(view, node)
		var missing := ""
		if not bool(row["drawn"]):
			dark += 1
			last_dark = frames
			missing = "the world never drew again"
		elif casting and not _shadowed(row):
			missing = "the world drew, but the splats' shadow never returned to the floor"
		frames += 1
		if not _check(Time.get_ticks_msec() < _deadline, "%s: deadline after the growth: %s (%d frames, %d dark, last dark %d, ratio %f, reason %s)" % [arm,
				missing if missing != "" else "the world was back only in a frame that ended past it", frames, dark, last_dark, row["ratio"], row["reason"]]):
			return {}
		if missing == "":
			break
	# From there on every frame counts, without another try.
	for i in range(STABLE_FRAMES):
		row = await _shadow_frame(view, node)
		if not _check(Time.get_ticks_msec() < _deadline, "%s: deadline in stable frame %d of %d" % [arm, i + 1, STABLE_FRAMES]):
			return {}
		if not bool(row["drawn"]):
			dark += 1
			last_dark = frames
		if _shadowed(row):
			shadow_frames += 1
		frames += 1
	renderer.test_set_hlod_route_limit_override(0)
	_own_grids(renderer, false)
	if not _check_own_grid(row["grid"], LARGE, arm + ", after the growth"):
		return {}
	if not _check(last_dark < frames - STABLE_FRAMES, "%s: the world was back and went dark again (dark %d of %d, last %d, reason %s)" % [arm, dark, frames, last_dark, row["reason"]]):
		return {}
	if not _check(int(row["pages"]) > 0 and int(row["pages"]) < int(small["pages"]), "%s: the pool did not shrink: %d -> %d pages" % [arm, small["pages"], row["pages"]]):
		return {}
	if not _check(int(row["owned"]) <= limit, "%s: route bytes %d over the limit %d" % [arm, row["owned"], limit]):
		return {}
	return {"frames": frames, "dark": dark, "last_dark": last_dark, "shadow_frames": shadow_frames, "shadow_ratio": row["ratio"], "pages_before": small["pages"],
		"pages": row["pages"], "owned": row["owned"], "limit": limit, "refused": int(row["refused"]) - int(small["refused"]),
		"gave_way": int(row["gave_way"]) - int(small["gave_way"])}


# The splats the world selects once its streamer has loaded all it wants; -1 (and failed) when the deadline came first. Workers load
# the nodes, so no frame count shows that: for 10 drawn frames in a row nothing loads, is in flight, retires, is requested or is
# uploaded, and the cut stays the same.
func _settled_cut(view: SubViewport, node: GaussianSplatWorld3D, label: String) -> int:
	const BUSY := ["hlod_stream_loading_nodes", "hlod_stream_pages_in_flight", "hlod_stream_pages_retiring", "hlod_stream_requested_this_frame", "hlod_stream_uploaded_this_frame"]
	var idle := 0
	var frames := 0
	var splats := -1
	var busy := {}
	while idle < 10:
		var row := await _shadow_frame(view, node)
		frames += 1
		var stats := node.get_renderer().get_render_stats()
		busy = {}
		for key in BUSY:
			var value := int(stats.get(key, -1)) # A stat that is missing is not idle.
			if value != 0:
				busy[key] = value
		var same := int(row["splats"]) == splats
		splats = int(row["splats"])
		idle = idle + 1 if bool(row["drawn"]) and splats > 0 and same and busy.is_empty() else 0
		if not _check(Time.get_ticks_msec() < _deadline, "%s: the streamer was not idle before the deadline (%d splats, %s, reason %s)" % [label, splats, busy, row["reason"]]):
			return -1
	_metrics["settled_cut_frames_max"] = maxi(int(_metrics.get("settled_cut_frames_max", 0)), frames)
	return splats


# The splats a world selects when it starts at `size`, in a World3D of its own; -1 (and failed) when it never drew.
func _fresh_cut(world: GaussianSplatWorld, casting: bool, size: Vector2i, arm: String) -> int:
	var view := SubViewport.new()
	view.own_world_3d = true
	view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	view.msaa_3d = Viewport.MSAA_DISABLED
	view.size = size
	get_root().add_child(view)
	var node := _growth_scene(view, world, casting)
	var row := await _settle_own_grid(view, node, size, arm + ", fresh start at the larger size")
	if row.is_empty():
		return -1
	var splats := await _settled_cut(view, node, arm + ", fresh start at the larger size")
	view.queue_free()
	await process_frame
	if splats < 0 or not _check(bool(row["streaming"]), "%s: forcing premise: the fresh start does not stream (%s)" % [arm, row]):
		return -1
	return splats


# #1716: the view grows, shrinks, grows again and is dragged, under one byte limit. The pool was priced without what the larger view
# still allocates (its grid, its compositor scratch, the projection buffer a resize releases), once its re-pricing had released the
# bundle or, under the project's route budget alone, from the first step on: the world stayed dark for good. `budget_mb` 0: the
# tight limit of 4a under the 16 MB atlas override. Otherwise only the project's route budget, G as a project has it.
# - After the last size change the world is back within 7 frames, 8 under a shadow light (#1714's refused frame). A re-pricing
#   releases the bundle and brakes; the brake retries after 1, 2 and 4 attempts, so 1, 3 and 7 frames later, and the released
#   bytes are gone after the frame delay + 1 (at most 4): the third retry at the latest finds the room.
# - One re-pricing at most belongs to the last size: the pool built after it leaves this size its room. Two under a shadow light:
#   the attempt that is refused over the fixed shadow rows has counted its re-pricing already, and the next frame repeats it.
# - The route's bytes stay under the limit at every one of the route's own measurements, not only between frames.
# The dark frames DURING a drag are reported, not bounded.
func _run_growth_sequence(world: GaussianSplatWorld, page_bytes: int, budget_mb: int) -> bool:
	const SMALL := Vector2i(640, 360)
	const LARGE := Vector2i(960, 540)
	const STEP_FRAMES := 40
	const DRAG_FRAMES := 60
	const RETURN_FRAMES := 7
	var report := {}
	for casting in [false, true]:
		var arm := "%s, %s cast_shadow" % ["16 MB atlas" if budget_mb == 0 else "route budget %d MB" % budget_mb, "with" if casting else "without"]
		var view := SubViewport.new()
		view.own_world_3d = true
		view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
		view.msaa_3d = Viewport.MSAA_DISABLED
		view.size = SMALL
		get_root().add_child(view)
		var node := _growth_scene(view, world, casting)
		var limit := budget_mb * 1024 * 1024
		var wide_owned := 0
		var fresh_splats := -1
		if budget_mb > 0:
			fresh_splats = await _fresh_cut(world, casting, LARGE, arm)
			if fresh_splats < 0:
				return false
		if budget_mb == 0:
			var wide := await _settle_own_grid(view, node, LARGE, arm + ", larger view without a limit")
			if wide.is_empty():
				return false
			wide_owned = int(wide["owned"])
		var small := await _settle_own_grid(view, node, SMALL, arm + ", small view")
		if small.is_empty():
			return false
		if not _check(bool(small["streaming"]), "%s: forcing premise: the world does not stream" % arm):
			return false
		var renderer := node.get_renderer()
		if budget_mb == 0:
			limit = maxi(int(small["owned"]) + 512 * 1024, wide_owned - int(small["pages"]) * page_bytes / 2)
			if not _check(limit < wide_owned, "%s: forcing premise: the limit %d holds the larger view with its whole pool (%d)" % [arm, limit, wide_owned]):
				return false
			renderer.test_set_hlod_route_limit_override(limit)
		renderer.test_reset_hlod_route_peak()
		var steps: Array = []
		for step in ["grow", "shrink", "grow again", "shrink again", "drag"]:
			var drag_dark := 0
			var row: Dictionary = {}
			if step == "drag":
				for i in range(1, DRAG_FRAMES):
					view.size = SMALL + (LARGE - SMALL) * i / DRAG_FRAMES
					row = await _shadow_frame(view, node)
					drag_dark += 0 if bool(row["drawn"]) else 1
			var repriced := int(node.get_renderer().get_render_stats().get("hlod_view_growth_repriced_frames", -1))
			if not _check(repriced >= 0, "%s: no hlod_view_growth_repriced_frames" % arm):
				return false
			view.size = SMALL if str(step).begins_with("shrink") else LARGE
			var dark := 0
			var last_dark := -1
			var first_pages := 0 # Of the pool that ended the darkness.
			for i in range(STEP_FRAMES):
				row = await _shadow_frame(view, node)
				if bool(row["drawn"]) and last_dark >= 0 and first_pages == 0:
					first_pages = int(row["pages"])
				if not _check(Time.get_ticks_msec() < _deadline, "%s, %s: deadline" % [arm, step]):
					return false
				if not bool(row["drawn"]):
					dark += 1
					last_dark = i
			repriced = int(row["repriced"]) - repriced
			var over := int(row["peak"]) - limit
			steps.append({"step": step, "dark": dark, "last_dark": last_dark, "drag_dark": drag_dark, "repriced": repriced, "first_pages": first_pages, "pages": row["pages"], "splats": row["splats"], "fresh_splats": fresh_splats,
				"peak_over_limit": over, "shadow_ratio": row["ratio"]})
			report[arm] = steps
			_metrics["view_growth_%d" % budget_mb] = report
			if step == "grow" and not _check(repriced > 0, "%s: forcing premise: the first step did not re-price the pool" % arm):
				return false
			if not _check(last_dark < RETURN_FRAMES + int(casting), "%s, %s: the world did not return (dark %d of %d, last %d, reason %s)" % [arm, step, dark, STEP_FRAMES, last_dark, row["reason"]]):
				return false
			if not _check_own_grid(row["grid"], view.size, "%s, %s" % [arm, step]):
				return false
			if not _check(repriced <= 1 + int(casting), "%s, %s: %d re-pricings after the last size change" % [arm, step, repriced]):
				return false
			if not _check(int(row["peak"]) > 0 and over <= 0, "%s, %s: route peak %d over the limit %d" % [arm, step, row["peak"], limit]):
				return false
			# The same view under the same budget: a world that was enlarged is not coarser than one started at that size.
			# Both cuts are taken once their streamer is idle; the return within a few frames is checked above on its own.
			if budget_mb > 0 and view.size == LARGE:
				var splats := await _settled_cut(view, node, "%s, %s" % [arm, step])
				if splats < 0:
					return false
				steps[-1]["splats"] = splats
				if not _check(splats == fresh_splats, "%s, %s: the cut has %d splats, %d after a fresh start at this size" % [arm, step, splats, fresh_splats]):
					return false
			if not _check((float(row["ratio"]) < SHADOW_RATIO_MAX) == casting, "%s, %s: floor shadow ratio %f" % [arm, step, row["ratio"]]):
				return false
		# A settings menu applies the resolution and the quality in one frame: the view changes its size while a pool of the new
		# layout waits for its root. Under the project's budget the world draws in every frame of it.
		if budget_mb > 0:
			for quantized in [true, false]:
				GaussianSplatRenderer.test_set_per_chunk_quantization(quantized)
				view.size = SMALL if quantized else LARGE
				var dark := 0
				var reasons := {}
				for i in range(STEP_FRAMES):
					var row := await _shadow_frame(view, node)
					if not bool(row["drawn"]):
						dark += 1
						reasons[str(row["reason"])] = i
				steps.append({"step": "size and quality", "quantized": quantized, "dark": dark, "reasons": reasons})
				if not _check(dark == 0, "%s: size and quantization %s together: %d dark frames %s" % [arm, quantized, dark, reasons]):
					return false
		var released := int(renderer.get_render_stats().get("hlod_scratch_sizes_released", -1))
		if not _check(released > 0, "%s: no compositor scratch of an old size was released (%d)" % [arm, released]):
			return false
		# Under the project's budget the first step's pool is built while most of the old one still retires. It is refined once
		# that is gone, without another dark frame (bounded above): the world may not stay at that pool's detail.
		if budget_mb > 0 and not _check(int(steps[0]["pages"]) > int(steps[0]["first_pages"]), "%s: the pool built beside the retiring one was never refined (%d pages)" % [arm, steps[0]["pages"]]):
			return false
		renderer.test_set_hlod_route_limit_override(0)
		_own_grids(renderer, false)
		view.queue_free()
		await process_frame
	return true


# Pumps until both views draw for 5 consecutive frames, bound by the scenario deadline (each sample checked).
func _settle_two_views(label: String) -> bool:
	var stable := 0
	while stable < 5:
		var row: Dictionary = await _frame()
		if not _check(Time.get_ticks_msec() < _deadline, "%s: both views did not draw again before the deadline" % label):
			return false
		stable = stable + 1 if bool(row["active"]) and int(row["lit"]) > 0 and int(row["sub_lit"]) > 0 else 0
	return true


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	var rd := RenderingServer.get_rendering_device()
	if not _check(rd != null and not OS.has_feature("headless"), "Native RD runtime required"):
		return
	ProjectSettings.set_setting("rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled", true)
	ProjectSettings.set_setting("rendering/gaussian_splatting/streaming/route_policy", 0)
	ProjectSettings.set_setting("rendering/gaussian_splatting/instance_pipeline/enabled", true)
	ProjectSettings.set_setting("rendering/gaussian_splatting/sorting/force_cpu_sort", false)
	ProjectSettings.set_setting("rendering/gaussian_splatting/compression/per_chunk_quantization", 0)
	# A small atlas budget makes the 60k-splat tree stream (the whole tree does not fit).
	ProjectSettings.set_setting("rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 16)
	ProjectSettings.emit_signal("settings_changed")
	_set_size(MAIN)
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	RenderingServer.set_default_clear_color(Color.BLACK)
	var world := _build_world()
	if not _check(world != null, "Synthetic HLOD bake failed"):
		return
	_scene = Node3D.new()
	get_root().add_child(_scene)
	var camera := Camera3D.new()
	camera.fov = 70.0
	camera.near = 0.1
	camera.far = 100.0
	_scene.add_child(camera)
	camera.make_current()
	_node = GaussianSplatWorld3D.new()
	_node.set_auto_apply_on_ready(false)
	_node.world = world
	_node.set_hlod_tau_px(8.0)
	_scene.add_child(_node)
	_node.apply_world()

	# Startup: wait until the streamed route draws at the startup size.
	var drawn := 0
	var startup_msec := STARTUP_MSEC
	for arg in OS.get_cmdline_user_args():
		if str(arg).begins_with(STARTUP_MSEC_ARG):
			# Tighten-only: the hook can never loosen the default deadline.
			startup_msec = mini(int(str(arg).substr(STARTUP_MSEC_ARG.length())), STARTUP_MSEC)
	var startup_begin := Time.get_ticks_msec()
	var startup_deadline := startup_begin + startup_msec
	var startup_expired := false
	while drawn < 5 and Time.get_ticks_msec() < startup_deadline:
		_metrics["startup_last_entry_msec"] = Time.get_ticks_msec() - startup_begin
		await RenderingServer.frame_post_draw
		_renderer = _node.get_renderer()
		if _renderer == null:
			continue
		var row: Dictionary = await _frame()
		# The deadline must bind the pass: a sample that finished past it is not startup evidence, however
		# early its iteration began (tests/AGENTS.md, PR #881).
		if Time.get_ticks_msec() >= startup_deadline:
			startup_expired = true
			break
		drawn = drawn + 1 if (bool(row["active"]) and int(row["lit"]) > 0) else 0
		_metrics["startup_reason"] = row["reason"]
	_metrics["startup_elapsed_msec"] = Time.get_ticks_msec() - startup_begin
	if drawn < 5 and _renderer != null:
		var diag := {}
		for key in _renderer.get_render_stats():
			if str(key).begins_with("hlod_") and not str(key).begins_with("hlod_stream_payload"):
				diag[key] = _renderer.get_render_stats()[key]
		_metrics["startup_hlod_stats"] = diag
		var all_stats := _renderer.get_render_stats()
		for key in ["frame_count", "sorted_splats", "visible_splats", "rendered_splat_count", "overlap_records", "global_overlap_capacity", "stage_raster_status", "stage_raster_reason", "stage_sort_status", "stage_cull_status", "route_uid"]:
			diag[key] = all_stats.get(key, "missing")
		diag["rendered_content"] = _renderer.has_rendered_content()
		diag["engine_frames"] = Engine.get_frames_drawn()
	if not _check(not startup_expired, "Startup deadline (%d ms) expired while awaiting the readiness sample (%d lit samples counted)" % [startup_msec, drawn]):
		return
	if not _check(drawn >= 5, "Streamed route did not draw at the startup size (last reason %s)" % _metrics.get("startup_reason", "")):
		return
	if not _own_grids(_renderer, true):
		return
	var rows: Array = await _run_frames(8, 0)
	if not _all_drawn(rows, "startup"):
		return
	var baseline_refused := int(rows[-1]["refused_views"])

	# #1466: the streamed atlas has no payload at creation (the node streamer pages it in), so creating it must not stage
	# a host vector of its size. Its world pages are 176 B records here (per_chunk_quantization is 0 above). The tables and
	# the instance rows do carry a payload, so the staged count is positive: zero would mean the counter is not wired.
	var bundle_stats := _renderer.get_render_stats()
	if not _check(bundle_stats.has("hlod_bundle_host_staged_bytes") and bundle_stats.has("hlod_bundle_device_bytes") and bundle_stats.has("hlod_stream_atlas_records"),
			"Streamed bundle host-staging stats are missing"):
		return
	var staged_bytes := int(bundle_stats["hlod_bundle_host_staged_bytes"])
	var device_bytes := int(bundle_stats["hlod_bundle_device_bytes"])
	var atlas_bytes := int(bundle_stats["hlod_stream_atlas_records"]) * 176
	_metrics["bundle_host_staged_bytes"] = staged_bytes
	_metrics["bundle_device_bytes"] = device_bytes
	_metrics["bundle_stream_atlas_bytes"] = atlas_bytes
	if not _check(bool(bundle_stats.get("hlod_streaming", false)) and atlas_bytes > 0 and staged_bytes > 0,
			"Streamed bundle host-staging sample is not a live streamed bundle (atlas %d B, staged %d B)" % [atlas_bytes, staged_bytes]):
		return
	if not _check(staged_bytes + atlas_bytes <= device_bytes,
			"Streamed atlas was staged from host memory: %d B staged of a %d B bundle whose streamed atlas is %d B" % [staged_bytes, device_bytes, atlas_bytes]):
		return
	# BV-17: the streamed atlas is priced against the override (16 MiB above), named as such, and holds no more than it.
	var limit_bytes := int(bundle_stats.get("hlod_stream_atlas_limit_bytes", -1))
	var limit_bound := String(bundle_stats.get("hlod_stream_atlas_limit_bound", ""))
	_metrics["stream_atlas_limit_bytes"] = limit_bytes
	_metrics["stream_atlas_limit_bound"] = limit_bound
	if not _check(limit_bound == "override" and limit_bytes == 16 * 1024 * 1024 and atlas_bytes <= limit_bytes,
			"Streamed atlas limit is not the 16 MiB override (limit %d B, bound '%s', atlas %d B)" % [limit_bytes, limit_bound, atlas_bytes]):
		return

	# 1. A held resize (the F1 repro): drawn at a size other than the startup size, and again at the startup size.
	_set_size(Vector2i(256, 144))
	rows = await _run_frames(14, 4)
	if not _all_drawn(rows, "held resize 256x144"):
		return
	_set_size(MAIN)
	rows = await _run_frames(14, 4)
	if not _all_drawn(rows, "return to startup size"):
		return

	# 2. Many distinct sizes: the texture ledgers (tile and compositor) follow live bytes, so the route is never refused
	# for good by a ledger that only grew.
	var owned_peak := 0
	var owned_first := int(rows[-1]["owned"])
	for i in range(30):
		var size := Vector2i(192 + 8 * (i % 9), 108 + 6 * ((i * 5) % 11))
		_set_size(size)
		rows = await _run_frames(6, 3)
		if not _all_drawn(rows, "size sweep %s" % size):
			return
		owned_peak = max(owned_peak, int(rows[-1]["owned"]))
	_set_size(MAIN)
	rows = await _run_frames(12, 4)
	if not _all_drawn(rows, "after the sweep"):
		return
	var owned_after := int(rows[-1]["owned"])
	_metrics["owned_first"] = owned_first
	_metrics["owned_peak_after_sweep"] = owned_peak
	_metrics["owned_after_sweep"] = owned_after
	# The ledgers follow LIVE bytes: back at the startup size the route holds what it held at the start (a ledger that only
	# adds discarded textures grows by about one scratch per distinct size, several MB over this sweep).
	if not _check(owned_peak <= owned_first + 2 * 1024 * 1024, "Route bytes grew across the size sweep: %d -> %d" % [owned_first, owned_peak]):
		return
	if not _check(abs(owned_after - owned_first) <= 1024 * 1024, "Route bytes at the startup size differ after the sweep: %d -> %d" % [owned_first, owned_after]):
		return

	# 3. Two views of different sizes in the same frame (the F4 repro): both draw, every frame, and none is refused.
	_subvp = SubViewport.new()
	_subvp.size = Vector2i(160, 90)
	_subvp.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	_subvp.msaa_3d = Viewport.MSAA_DISABLED
	_scene.add_child(_subvp)
	var subcam := Camera3D.new()
	subcam.fov = 60.0
	subcam.near = 0.1
	subcam.far = 100.0
	_subvp.add_child(subcam)
	subcam.make_current()
	rows = await _run_frames(16, 4)
	if not _all_drawn(rows, "two views, main"):
		return
	var sub_lit_frames := 0
	for row in rows:
		if int(row["sub_lit"]) > 0:
			sub_lit_frames += 1
	_metrics["two_view_sub_lit_frames"] = sub_lit_frames
	_metrics["two_view_frames"] = rows.size()
	if not _check(sub_lit_frames == rows.size(), "Second view blank in %d of %d frames" % [rows.size() - sub_lit_frames, rows.size()]):
		return
	if not _check(int(rows[-1]["refused_views"]) == baseline_refused, "A view was refused while both views fit (refused %d, baseline %d, last %s)" % [rows[-1]["refused_views"], baseline_refused, rows[-1]["last_refusal"]]):
		return
	# #1716: the compositor scratch of sizes no view uses any more is released at a size change, and two views of different sizes
	# change the size twice per frame. Neither may lose its own: both were used in this frame or the one before.
	# That the counter exists and counts is checked in the growth sequence, where sizes do go out of use.
	if not _check(int(rows[-1]["scratch_released"]) == int(rows[0]["scratch_released"]),
			"two views: compositor scratch was released while both draw (%d -> %d)" % [rows[0]["scratch_released"], rows[-1]["scratch_released"]]):
		return
	# 3b. ADR A7a: the two views are two owners of the one streamed tree. The main camera flies a path through the
	# cloud while the second view stays: both draw every frame (no LOADING livelock), no drawn node is ever non-resident
	# (H1), no node either view's latest cut draws is evicted by the other's requests, and both are served by shared-owner
	# admission with transition leases, never by the legacy path.
	if not await _run_two_owner_path(camera, subcam):
		return
	_subvp.render_target_update_mode = SubViewport.UPDATE_DISABLED
	_scene.remove_child(_subvp)
	_subvp.free()
	_subvp = null

	# 4. A larger view the route's limit cannot hold next to its pool draws coarser (the pool shrinks), and a smaller view
	# recovers from a route pushed over its limit.
	_set_size(Vector2i(640, 360))
	rows = await _run_frames(10, 4)
	if not _all_drawn(rows, "large view"):
		return
	var large_owned := int(rows[-1]["owned"])
	var large_pool := int(rows[-1]["pages_capacity"])
	var repriced_before := int(rows[-1]["repriced"])
	if not _check(large_pool > 0 and repriced_before >= 0, "pool or re-pricing stat missing (pages %d, re-priced %d)" % [large_pool, repriced_before]):
		return
	# The bytes the larger grid adds, measured without a limit (the pool is the same: its atlas is bound by the override).
	_set_size(Vector2i(960, 540))
	rows = await _run_frames(8, 4)
	if not _all_drawn(rows, "larger view without a limit"):
		return
	var wide_owned := int(rows[-1]["owned"])
	_set_size(Vector2i(640, 360))
	rows = await _run_frames(8, 4)
	if not _all_drawn(rows, "large view again"):
		return
	large_owned = int(rows[-1]["owned"])
	repriced_before = int(rows[-1]["repriced"])
	# 4a. PR-11a-3c4 (plan sections 2.4 and 5.1, C-B3): the limit leaves no room for the larger grid next to the whole pool:
	# half the pool's bytes must go. The route's own bytes over G are not held: the publication re-prices the pool against
	# G, the pool shrinks and the larger view draws the world coarser (lit pixels, world draw records). Only the frame
	# whose grid grew is refused (hlod_view_size_memory_limit: the pool shrinks first, at the next publication) and the frames
	# the re-priced streamer loads the cut in (hlod_stream_loading, a cut is drawn only complete); they are unjudged here.
	var page_bytes := 1024 * 176 # One page of 176 B records (per_chunk_quantization is 0 above).
	var limit_4a := maxi(large_owned + 512 * 1024, wide_owned - large_pool * page_bytes / 2)
	_metrics["owned_640x360"] = large_owned
	_metrics["owned_960x540"] = wide_owned
	_metrics["limit_4a"] = limit_4a
	if not _check(limit_4a < wide_owned, "forcing premise: the limit %d holds the larger view with its whole pool (%d)" % [limit_4a, wide_owned]):
		return
	_renderer.test_set_hlod_route_limit_override(limit_4a)
	_set_size(Vector2i(960, 540))
	rows = await _run_frames(30, 20)
	if not _all_drawn(rows, "larger view under the limit (the pool shrinks)"):
		return
	for row in rows:
		if not _check(int(row["world_records"]) > 0, "larger view: no world draw records (reason %s)" % row["reason"]):
			return
	var shrunk_pool := int(rows[-1]["pages_capacity"])
	_metrics["pool_pages_before_larger_view"] = large_pool
	_metrics["pool_pages_larger_view"] = shrunk_pool
	_metrics["repriced_frames_larger_view"] = int(rows[-1]["repriced"]) - repriced_before
	if not _check(shrunk_pool > 0 and shrunk_pool < large_pool, "the pool did not shrink for the larger view: %d -> %d pages" % [large_pool, shrunk_pool]):
		return
	if not _check(int(rows[-1]["repriced"]) > repriced_before, "the larger view was not re-priced (hlod_frame_over_budget_repriced_frames)"):
		return
	if not _check(int(rows[-1]["owned"]) <= limit_4a, "route bytes %d over the limit %d after the re-pricing" % [rows[-1]["owned"], limit_4a]):
		return
	# 4b. A route over a limit that not even its root fits next to the 640x360 grid (half the bytes the 160x90 grid saves are
	# taken off a frame without any pool): the re-pricing fails, the view is refused by name and draws nothing (this scene
	# has no objects: the brake is empty), and the failed re-pricing releases the tile grid (#1619 pattern): an empty brake runs
	# no view that would provision it again (review M2 of PR #1677 keeps the requested view's grid only when the brake draws
	# objects; owner decision 17, 2026-12-12). A smaller view then provisions a grid of its own size, the pool is priced next to it, and it draws again
	# instead of being refused for good.
	_renderer.test_set_hlod_route_limit_override(0)
	_set_size(Vector2i(160, 90))
	rows = await _run_frames(8, 4)
	if not _all_drawn(rows, "small view without a limit"):
		return
	var small_owned := int(rows[-1]["owned"])
	_set_size(Vector2i(640, 360))
	rows = await _run_frames(8, 4)
	if not _all_drawn(rows, "large view before the over-limit route"):
		return
	large_owned = int(rows[-1]["owned"])
	var pool_bytes := int(rows[-1]["pages_capacity"]) * page_bytes
	var grid_saving := large_owned - small_owned
	var limit_4b := large_owned - pool_bytes - grid_saving / 2
	var releases_before := int(rows[-1]["grid_releases"])
	repriced_before = int(rows[-1]["repriced"])
	_metrics["owned_160x90"] = small_owned
	_metrics["limit_4b"] = limit_4b
	if not _check(grid_saving > 0 and limit_4b > 0 and releases_before >= 0, "forcing premise: grid saving %d B, limit %d, grid releases stat %d" % [grid_saving, limit_4b, releases_before]):
		return
	_renderer.test_set_hlod_route_limit_override(limit_4b)
	rows = await _run_frames(8, 4)
	for row in rows:
		if not _check(not bool(row["active"]) and int(row["lit"]) == 0 and not str(row["reason"]).is_empty(), "the over-limit same-size view must be refused by name and draw nothing (active %s, reason %s, lit %d)" % [row["active"], row["reason"], row["lit"]]):
			return
	_metrics["repriced_frames_over_limit"] = int(rows[-1]["repriced"]) - repriced_before
	_metrics["grid_releases_over_limit"] = int(rows[-1]["grid_releases"]) - releases_before
	if not _check(int(rows[-1]["repriced"]) > repriced_before and int(rows[-1]["grid_releases"]) > releases_before, "the over-limit route was not re-priced or its failed re-pricing kept the grid (re-priced +%d, grid releases +%d)" % [int(rows[-1]["repriced"]) - repriced_before, int(rows[-1]["grid_releases"]) - releases_before]):
		return
	_set_size(Vector2i(160, 90))
	# The smaller view recovers on one of two paths, and which one a device takes depends on a few hundred KB of margin
	# (the GPU driver's texture sizes, the OS's minimum window width): the pool the over-limit view priced already fits
	# next to the smaller grid (it draws within the frame delay), or that pool is re-priced too, its bundle retires
	# within the frame delay with its bytes still held against G (K2, review H1), and the attempts in between are refused
	# (hlod_existing_atlas_limit) and backed off 1, 2, 4, 8 attempts (P-M6). A fixed 4-frame settle passed the first path
	# only (streaming-gpu-ci run 49044581378 on the RTX 3080, and locally with limit_4b 256 KB lower: drawn from frame 9).
	# Both must recover: the first drawn frame within RECOVERY_FRAMES (backoff attempts at 2, 3, 5, 9, 17: a retire of up
	# to 8 frames), then every frame after it streamed and lit, under the limit. A view refused for good stays red.
	var recovery := await _first_drawn(RECOVERY_FRAMES)
	_metrics["smaller_view_recovery_frames"] = recovery
	if not _check(recovery > 0, "smaller view after an over-limit route: no streamed, lit frame within %d frames (last: %s)" % [RECOVERY_FRAMES, _last_row_text]):
		return
	rows = await _run_frames(8, 0)
	if not _all_drawn(rows, "smaller view after an over-limit route"):
		return
	# Review L1 (PR #1677, final round): every frame from the first drawn one on stays under the limit, not only the last.
	for row in [_last_row] + rows:
		if not _check(int(row["owned"]) <= limit_4b, "route bytes %d over the limit %d in the smaller view (at %s)" % [row["owned"], limit_4b, row["win"]]):
			return
	_renderer.test_set_hlod_route_limit_override(0)
	_set_size(MAIN)
	rows = await _run_frames(12, 4)
	if not _all_drawn(rows, "recovered at the startup size"):
		return

	# D3-2: a newly loaded V4 world must use ResourceState's runtime page store.
	if not await _run_paged_page_store_proof(world):
		return

	if not await _cleanup():
		_fail("Paged page-store fixture cleanup failed")
		return
	# 5. The larger view of 4a under a shadow light the world casts into (#1714), in scenes of their own.
	if not await _run_growth_under_shadow_light(world, page_bytes):
		return
	# 6. The view grows and shrinks repeatedly and is dragged (#1716).
	if not await _run_growth_sequence(world, page_bytes, 0):
		return
	# 7. The same under the project's route budget alone, without the atlas override and without a test limit. A larger world: the
	# one above fits such a budget as a whole.
	ProjectSettings.set_setting("rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0)
	ProjectSettings.set_setting("rendering/gaussian_splatting/hlod/route_vram_budget_mb", BUDGET_MB)
	var budget_world := _build_world(BUDGET_SPLATS)
	if not _check(budget_world != null, "Synthetic HLOD bake failed (larger world)"):
		return
	if not await _run_growth_sequence(budget_world, page_bytes, BUDGET_MB):
		return
	if not _check(Time.get_ticks_msec() < _deadline, "Proof completed after its deadline"):
		return
	_metrics["streamed_resize_status"] = "passed"
	_emit_metrics()
	_report.emit_pass()
	quit(0)
