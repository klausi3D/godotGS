extends SceneTree

# One million splats on the HLOD route: a paged V4 world, built out of core like a user's large world, about three times the
# size of its pool. The camera flies along it, back, and jumps to the far end. Every frame after the first drawn one shows the
# world from loaded nodes only, detail is evicted and read again, and each stop settles in full detail. The last stop looks along
# the whole world, more than the pool holds: there the cut has to say that a limit cut it short.
# It carries the streaming scale budgets (#943) and one term of 897_907_ready in tests/ci/collect_production_evidence.ps1, where
# it replaces the chunk route's test_gpu_streaming_stress.gd. The limits are that test's tier_1m limits, unchanged.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const StreamingGpuTierBudget := preload("streaming_gpu_tier_budget.gd")

const SKIP_MARKER := GsRuntimeReport.SKIP_MARKER
const SIZE := 1_000_000
const LENGTH := 320.0 # Metres along x; 8 m wide and high.
const VIEW := Vector2i(1280, 720)
# How far the camera sees, in metres. It flies with the whole world in view, where the page limit cuts the detail short. At a stop
# that has to be complete, the view ends where its detail fits the pool.
const FLIGHT_VIEW_FAR := 2.0 * LENGTH
const STOP_VIEW_FAR := 50.0
const POOL_MB := 64 # The world is 1,000,000 x 176 bytes = 168 MiB in GPU layout.
const POOL_SETTING := "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb"
const WALK_FRAMES := 240
const SETTLE_FRAMES := 30 # An unchanged cut for this long: longer than a level cross-fade (16 frames).
const STOP_TIMEOUT_MSEC := 30_000
const TIER := "tier_1m"

var _report := GsRuntimeReport.new("HLOD Streaming Stress")
var _root: Node3D
var _camera: Camera3D
var _world_node: GaussianSplatWorld3D
var _renderer: GaussianSplatRenderer
var _dir := ""
var _failure := ""
var _drawing := false
var _finished := false
var _moving_ms: Array[float] = []
var _last_sort := -1
var _last_route_frame := -1
var _tier := {
	"name": TIER, "dataset_size": SIZE, "enforce": true, "within_budget": false,
	"source_data_status": "missing", "sort_evidence_status": "missing", "fallback_rate_status": "missing", "fallback_rate": null,
	"first_visible_ms": -1.0, "residency_ratio": 0.0, "frame_p95_ms": 0.0, "frame_p95_to_avg_ratio": 0.0,
	"budget_failures": [],
}
var _metrics := {
	"status": "failed", "reason": "", "baseline_tier": TIER, "baseline_passed": false, "tiers": [_tier],
	"frames": 0, "dark_frames": 0, "pages_capacity": 0, "evicted_total": 0, "payload_reads_total": 0,
	"nonresident_drawn_max": 0, "sorted_moving_frames": 0, "slowest_stop_ms": 0.0, "cut_short_at_node": -1, "build_ms": 0,
}


func _init() -> void:
	call_deferred("_run")


func _check(condition: bool, reason: String) -> bool:
	if condition:
		_report.ok()
	elif _failure.is_empty():
		_failure = reason
	return condition


func _dataset() -> GaussianData:
	var rng := RandomNumberGenerator.new()
	rng.seed = 0xFACEB00C
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var dc := PackedFloat32Array()
	var opacities := PackedFloat32Array()
	positions.resize(SIZE)
	scales.resize(SIZE)
	dc.resize(SIZE * 3)
	opacities.resize(SIZE)
	opacities.fill(0.85)
	for i in range(SIZE):
		# In order along x, as an exported world is: the builder then needs no sorted copy.
		positions[i] = Vector3(LENGTH * (i + rng.randf()) / SIZE, rng.randf_range(0.0, 8.0), rng.randf_range(0.0, 8.0))
		scales[i] = Vector3.ONE * rng.randf_range(0.03, 0.12)
		dc[i * 3] = rng.randf()
		dc[i * 3 + 1] = rng.randf()
		dc[i * 3 + 2] = rng.randf()
	var data := GaussianData.new()
	data.resize(SIZE)
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(dc)
	return data


# A plain world file, then the V4 package from the out-of-core builder: 1,000,000 splats are above the in-core bake's limit.
func _build_world() -> GaussianSplatWorld:
	var begin := Time.get_ticks_msec()
	_dir = "user://hlod_streaming_stress_%d" % OS.get_process_id()
	if not _check(DirAccess.make_dir_recursive_absolute(ProjectSettings.globalize_path(_dir)) == OK, "no scratch directory"):
		return null
	var data := _dataset()
	var plain := GaussianSplatWorld.new()
	plain.set_gaussian_data(data)
	plain.set_bounds(data.get_aabb())
	if not _check(plain.save_to_file(_dir + "/plain.gsplatworld") == OK, "the plain world could not be saved"):
		return null
	var report := GaussianSplatHlodAutoTree.build(ProjectSettings.globalize_path(_dir + "/plain.gsplatworld"),
			ProjectSettings.globalize_path(_dir + "/world.gsplatworld"), {
		"scratch_dir": ProjectSettings.globalize_path(_dir), "source_fingerprint": "0".repeat(64),
		"worker_count": 4, "max_tile_splats": 65536, "codec": "none",
		"limits": {"max_ram_bytes": 2 << 30, "max_scratch_bytes": 2 << 30, "max_output_bytes": 1 << 30, "deadline_sec": 240.0},
	})
	_metrics["build_ms"] = Time.get_ticks_msec() - begin
	if not _check(int(report.get("error", FAILED)) == OK, "the tree builder failed: %s" % report.get("reason", "?")):
		return null
	var world := ResourceLoader.load(_dir + "/world.gsplatworld", "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatWorld
	if not _check(world != null and world.has_hlod_paged_source() and not world.has_resident_gaussian_data(), "the package did not load as a paged world"):
		return null
	_tier["source_data_status"] = "available"
	return world


func _look_from(x: float) -> void:
	_camera.look_at_from_position(Vector3(x, 5.0, 4.0), Vector3(x + 40.0, 3.0, 4.0))


# One frame. After the first drawn one, every frame must show the world, from loaded nodes only.
func _frame(label: String) -> Dictionary:
	await RenderingServer.frame_post_draw
	var stats := _renderer.get_render_stats()
	# The stats keep the last drawn frame's values while the route does not run; only its frame counter then stands still.
	var route_frame := int(stats.get("hlod_stream_frames", -1))
	var drawn := bool(stats.get("hlod_active", false)) and int(stats.get("hlod_world_draw_records", 0)) > 0 \
			and int(stats.get("visible_splats", 0)) > 0 and route_frame > _last_route_frame
	_last_route_frame = route_frame
	_metrics["frames"] += 1
	_metrics["evicted_total"] = int(stats.get("hlod_stream_evicted_total", -1))
	_metrics["payload_reads_total"] = int(stats.get("hlod_stream_payload_reads_total", -1))
	_metrics["nonresident_drawn_max"] = maxi(_metrics["nonresident_drawn_max"], int(stats.get("hlod_stream_nonresident_drawn", 1)))
	if _drawing:
		if not drawn:
			_metrics["dark_frames"] += 1
		_check(drawn, "%s: frame %d draws no world (%s)" % [label, _metrics["frames"], stats.get("hlod_reason", "")])
		_check(bool(stats.get("hlod_streaming", false)) and bool(stats.get("hlod_stream_paged", false)), "%s: the world is not streamed from its package" % label)
		_check(int(stats.get("hlod_stream_nonresident_drawn", -1)) == 0, "%s: a drawn node was not loaded" % label)
		_check(int(stats.get("hlod_stream_permanently_failed_nodes", -1)) == 0, "%s: a node failed to load" % label)
	_drawing = _drawing or drawn
	stats["drawn"] = drawn
	return stats


# Selected nodes over selected ones and refinements the cut had to do without; the worst value over all stops.
func _record_residency(selected: int, missed: Variant) -> void:
	if missed is PackedInt32Array and selected + missed.size() > 0:
		var ratio := float(selected) / float(selected + (missed as PackedInt32Array).size())
		_tier["residency_ratio"] = ratio if float(_tier["residency_ratio"]) == 0.0 else minf(_tier["residency_ratio"], ratio)


# Frames until the cut is complete and did not change for SETTLE_FRAMES frames: nothing loading, nothing wanted, nothing named
# as missed, and no page, splat or record limit that ended it early. A limit leaves neither a demand nor a miss, only the refused
# node and hlod_cut_budget_bound. A value that is not there counts as not complete.
# With cut_short, the control: the whole world in view, at rest, has to report exactly that limit.
func _settle(label: String, cut_short := false) -> void:
	_camera.far = FLIGHT_VIEW_FAR if cut_short else STOP_VIEW_FAR
	var begin := Time.get_ticks_msec()
	var steady := 0
	var cut := Vector2i(-1, -1)
	while _failure.is_empty():
		var stats: Dictionary = await _frame(label)
		# Before the steady window is accepted: a stall inside its last frame counts too.
		var elapsed := Time.get_ticks_msec() - begin
		var now := Vector2i(int(stats.get("hlod_selected_nodes", 0)), int(stats.get("hlod_selected_splats", 0)))
		var missed: Variant = stats.get("hlod_cut_residency_missed")
		var refused: Variant = stats.get("hlod_cut_first_cap_refused_node")
		if elapsed > STOP_TIMEOUT_MSEC:
			_record_residency(now.x, missed)
			_check(false, "%s: not settled in %d ms (wanted %s, loading %s, nodes %s, refinements missing %s, refused at node %s, limit reached %s)" % [label, STOP_TIMEOUT_MSEC,
					stats.get("hlod_stream_desired_nodes", "?"), stats.get("hlod_stream_loading_nodes", "?"), now.x,
					missed.size() if missed is PackedInt32Array else "not measured", refused if refused != null else "not measured",
					stats.get("hlod_cut_budget_bound", "not measured")])
			return
		var wanted := int(stats.get("hlod_stream_desired_nodes", -1))
		var complete: bool = missed is PackedInt32Array and (missed as PackedInt32Array).is_empty() \
				and refused is int and int(refused) == -1 and stats.get("hlod_cut_budget_bound") is bool and not stats["hlod_cut_budget_bound"]
		var idle: bool = int(stats.get("hlod_stream_loading_nodes", -1)) == 0 and wanted == 0 and (complete or cut_short)
		steady = steady + 1 if bool(stats["drawn"]) and idle and now == cut else 0
		cut = now
		if steady >= SETTLE_FRAMES and cut_short:
			_metrics["cut_short_at_node"] = refused if refused != null else -1
			_check(refused is int and int(refused) >= 0 and stats.get("hlod_cut_budget_bound") is bool and stats["hlod_cut_budget_bound"],
					"%s: the detail cannot fit the pool, but the cut does not say that a limit cut it short (refused at node %s, limit reached %s, nodes %s)" % [label,
					refused, stats.get("hlod_cut_budget_bound"), now.x])
			return
		if steady >= SETTLE_FRAMES:
			_record_residency(now.x, missed)
			_metrics["slowest_stop_ms"] = maxf(_metrics["slowest_stop_ms"], elapsed)
			var image := get_root().get_texture().get_image()
			_check(image != null and not image.is_invisible() and image.get_pixel(VIEW.x / 2, VIEW.y / 2).get_luminance() > 0.0, "%s: the middle of the image is black" % label)
			return


func _walk(label: String, from: float, to: float) -> void:
	_camera.far = FLIGHT_VIEW_FAR
	var last := Time.get_ticks_usec()
	for i in range(WALK_FRAMES):
		_look_from(lerpf(from, to, float(i + 1) / WALK_FRAMES))
		var stats: Dictionary = await _frame(label)
		var now := Time.get_ticks_usec()
		# The frame in which the renderer last ran its depth sort: it has to move on with every frame of a moving camera.
		var sorted_in := int(stats.get("sort_dispatch_frame", -1))
		if _check(sorted_in > _last_sort and int(stats.get("sort_dispatches_frame", 0)) > 0, "%s: moving frame %d was drawn without a depth sort" % [label, i]):
			_metrics["sorted_moving_frames"] += 1
		_last_sort = sorted_in
		_moving_ms.append((now - last) / 1000.0)
		last = now
		if not _failure.is_empty():
			return


func _run_scenario() -> void:
	# Without a project an editor binary opens the project manager. It lights the pixel the picture check reads and waits
	# between frames, which changes the frame times.
	if not _check(FileAccess.file_exists("res://project.godot"), "no project: the project manager is on the screen"):
		return
	get_root().size = VIEW
	RenderingServer.set_default_clear_color(Color.BLACK)
	_root = Node3D.new()
	get_root().add_child(_root)
	_camera = Camera3D.new()
	_root.add_child(_camera)
	_camera.far = FLIGHT_VIEW_FAR
	_camera.make_current()
	_look_from(0.0)
	var world := _build_world()
	if world == null:
		return
	_world_node = GaussianSplatWorld3D.new()
	_root.add_child(_world_node)
	_world_node.set_world(world)
	_world_node.set_hlod_tau_px(0.5)
	var begin := Time.get_ticks_msec()
	_world_node.apply_world()
	_renderer = _world_node.get_renderer()
	if not _check(_renderer != null, "the world node has no renderer"):
		return
	while not _drawing and Time.get_ticks_msec() - begin < STOP_TIMEOUT_MSEC:
		await _frame("first frame")
	_tier["first_visible_ms"] = float(Time.get_ticks_msec() - begin)
	if not _check(_drawing and _tier["first_visible_ms"] <= STOP_TIMEOUT_MSEC, "the world did not appear in %d ms" % STOP_TIMEOUT_MSEC):
		return

	var far := LENGTH - 45.0
	await _settle("start")
	await _walk("way out", 0.0, far)
	await _settle("far end")
	var evicted := int(_metrics["evicted_total"])
	var reads := int(_metrics["payload_reads_total"])
	await _walk("way back", far, 0.0)
	await _settle("return")
	_look_from(far)
	await _settle("after a jump")
	_look_from(0.0)
	await _settle("whole world in view", true)
	if not _failure.is_empty():
		return
	var stats := _renderer.get_render_stats()
	_metrics["pages_capacity"] = int(stats.get("hlod_stream_pages_capacity", 0))
	_check(evicted > 0, "nothing was evicted on the way out, so the world fits its pool and the run proves nothing")
	_check(int(_metrics["payload_reads_total"]) > reads, "the evicted detail was not read again")
	if _check(int(_metrics["sorted_moving_frames"]) == 2 * WALK_FRAMES, "not every moving frame was sorted"):
		_tier["sort_evidence_status"] = "available"
	_judge_budget()
	_finished = true


func _judge_budget() -> void:
	var limits := StreamingGpuTierBudget.tier_1m_budget()
	_moving_ms.sort()
	var average := 0.0
	for ms in _moving_ms:
		average += ms / _moving_ms.size()
	_tier["frame_p95_ms"] = _moving_ms[int(0.95 * (_moving_ms.size() - 1))]
	_tier["frame_p95_to_avg_ratio"] = float(_tier["frame_p95_ms"]) / average
	_tier["fallback_rate"] = float(_metrics["dark_frames"]) / float(_metrics["frames"])
	_tier["fallback_rate_status"] = "available"
	var over: Array = _tier["budget_failures"]
	if float(_tier["first_visible_ms"]) > float(limits["max_first_visible_ms"]):
		over.append("first_visible_exceeded")
	if float(_tier["frame_p95_ms"]) > float(limits["max_frame_p95_ms"]):
		over.append("frame_p95_exceeded")
	if float(_tier["frame_p95_to_avg_ratio"]) > float(limits["max_frame_p95_to_avg_ratio"]):
		over.append("frame_p95_to_avg_ratio_high")
	if float(_tier["residency_ratio"]) < float(limits["min_residency_ratio"]):
		over.append("residency_ratio_low")
		_check(false, "the stops kept %.2f of their wanted nodes loaded" % _tier["residency_ratio"])
	# As in the chunk test (#883): a timing breach is reported and makes baseline_passed false, but does not fail the run.
	_tier["within_budget"] = over.is_empty()
	_metrics["baseline_passed"] = over.is_empty()
	if not over.is_empty():
		print("[RUNTIME_ADVISORY] budget exceeded: %s" % ", ".join(over))


func _cleanup() -> void:
	_renderer = null
	if _world_node != null:
		_world_node.clear_world()
	_world_node = null
	if _root != null:
		_root.queue_free()
	var deadline := Time.get_ticks_msec() + STOP_TIMEOUT_MSEC
	# The streamer may still hold the package open for an outstanding read; frames drain it.
	while not _dir.is_empty():
		await RenderingServer.frame_post_draw
		var path := ProjectSettings.globalize_path(_dir)
		for file in DirAccess.get_files_at(path):
			DirAccess.remove_absolute(path.path_join(file))
		if DirAccess.remove_absolute(path) == OK:
			_dir = ""
		elif Time.get_ticks_msec() > deadline:
			push_error("%s the scratch directory could not be removed" % GsRuntimeReport.FAIL_MARKER)
			return


func _run() -> void:
	if OS.has_feature("headless") or DisplayServer.get_name() == "headless":
		var skip_reason := "HLOD streaming stress requires a rendering device (non-headless run)."
		print("%s %s" % [SKIP_MARKER, skip_reason])
		quit(0)
		return
	var previous: Variant = ProjectSettings.get_setting(POOL_SETTING)
	ProjectSettings.set_setting(POOL_SETTING, POOL_MB)
	await _run_scenario()
	await _cleanup()
	ProjectSettings.set_setting(POOL_SETTING, previous)
	# A script error ends a function early without a failed check, so the flight has to prove that it ran to its end.
	_check(_finished, "the flight did not run to its end")
	_metrics["status"] = "passed" if _failure.is_empty() else "failed"
	_metrics["reason"] = _failure
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	if _failure.is_empty():
		_report.emit_pass()
		quit(0)
	else:
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, _failure])
		quit(1)
