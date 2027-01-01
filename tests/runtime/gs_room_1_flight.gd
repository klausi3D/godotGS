extends SceneTree

# GS-ROOM-1 flight. One scripted step per draw, regardless of the wall time it took.
# gs_room_1.py owns the verdict and the temporary directory containing the pictures.
const Room := preload("res://room.gd")
const GsRuntimeReport := preload("gs_runtime_report.gd")
const HZ := 60
const SECONDS := {
	"still_sh": 0, "light_shadow": 10, "glass_reflect": 22, "color": 32, "interact": 42,
	"effects": 56, "door": 64, "outdoor": 72, "return": 86,
}
const END := 92
const MAX_GPU_LAG := 3 # Same observation window as GS-COMBINED-1.
# Optional untimed diagnostic run. Include both sides of each world assignment.
const INSPECT := [0, 330, 615, 900, 1140, 1380, 1530, 1590, 1760, 1950, 2070, 2190, 2310,
	2550, 2610, 2870, 3170, 3400, 3520, 3650, 3790, 4000, 4139, 4140, 4141, 4150, 4290,
	4520, 4799, 4800, 4810, 5100, 5279, 5280, 5281, 5290, 5519]
const IDLE_COUNTERS := [
	"hlod_stream_loading_nodes", "hlod_stream_pages_in_flight", "hlod_stream_pages_retiring",
	"hlod_stream_requested_this_frame", "hlod_stream_uploaded_this_frame",
]

# Cumulative per renderer. overflow_drop_events is sticky and covers the binning and raster cap losses,
# also for draws between two readbacks. The record total covers sampled draws only.
const DROP_COUNTERS := [
	"drop_signal_samples", "overflow_drop_events", "raster_tile_cap_drop_events", "sampled_dropped_records_total",
]

var _plan: Dictionary
var _room: Room
var _record := {"schema": "gs-room-1/flight/v1", "complete": false, "problem": "", "frames": [], "phases": {}}
var _sections: Array[Dictionary] = []
var _pending := {} # Submission serial -> timed row awaiting a coherent set of GS pass timestamps.


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> bool:
	_record["problem"] = reason
	push_error("GS-ROOM-1 flight: " + reason)
	return false


func _run() -> void:
	var args := OS.get_cmdline_user_args()
	var index := args.find("--plan") + 1
	if index == 0 or index >= args.size():
		_fail("missing --plan <file>")
		quit(1)
		return
	var parsed: Variant = JSON.parse_string(FileAccess.get_file_as_string(args[index]))
	if not parsed is Dictionary or not parsed.has("out"):
		_fail("invalid flight plan")
		quit(1)
		return
	_plan = parsed
	_record["complete"] = await _fly()
	var file := FileAccess.open(_plan["out"].path_join("flight.json"), FileAccess.WRITE)
	if file == null:
		_fail("cannot write flight.json")
		quit(1)
		return
	file.store_string(JSON.stringify(_record, "", false, true))
	file.close()
	quit(0 if _record["complete"] else 1)


# Resolve scripts before the clock starts. Even a single-section run keeps the
# absolute frame numbers it has in the complete flight.
func _load_sections() -> bool:
	var names := SECONDS.keys()
	for i in names.size():
		var label: String = names[i]
		if _plan["section"] != "" and label != _plan["section"]:
			continue
		var path := "res://flight/" + label + ".gd"
		var script := load(path) as GDScript
		if script == null or not script.can_instantiate():
			return _fail("cannot load " + path)
		var phase: Object = script.new()
		for method in ["setup", "sample", "finish"]:
			if phase == null or not phase.has_method(method):
				return _fail(label + " lacks " + method)
		var stop: int = SECONDS[names[i + 1]] if i + 1 < names.size() else END
		_sections.append({"name": label, "phase": phase, "first": SECONDS[label] * HZ, "stop": stop * HZ})
	if _sections.is_empty():
		return _fail("unknown section")
	var stall := int(_plan["stall_frame"])
	if stall != -1 and (stall < _sections.front()["first"] or stall >= _sections.back()["stop"]):
		return _fail("stall_frame outside flight")
	return true


func _fly() -> bool:
	if not _plan.has_all(["worlds", "section", "deck", "free", "stall_frame", "warmup_timeout_ms", "pictures", "shell", "object"]):
		return _fail("incomplete flight plan")
	# A separate render thread defers frame_post_draw to the message queue.
	# There the submission serial can already belong to a different picture.
	if GsRuntimeReport.has_render_thread():
		return _fail("flight needs --render-thread safe for synchronous frame_post_draw")
	if not _load_sections():
		return false
	Engine.max_fps = 0 if _plan["free"] else (30 if _plan["deck"] else HZ)
	RenderingServer.viewport_set_measure_render_time(root.get_viewport_rid(), true)
	_room = load("res://room.tscn").instantiate()
	_room.playing = false
	_room.keep_world_node = not _plan.get("recreate_world", false)
	_record["keep_world_node"] = _room.keep_world_node
	_record["inspection"] = _plan.get("inspect", false)
	if _record["inspection"] and _plan.get("private", false):
		return _fail("inspection pictures require generated content")
	_room.files = PackedStringArray(_plan["worlds"])
	root.add_child(_room)
	if not _room.problem.is_empty():
		return _fail("cannot prepare the two worlds")
	if _plan["section"] in ["outdoor", "return"]:
		var yard_deadline := Time.get_ticks_msec() + int(_plan["warmup_timeout_ms"])
		_room.enter(1)
		while _room.pending_level >= 0:
			if Time.get_ticks_msec() >= yard_deadline:
				return _fail("timeout entering the yard")
			await RenderingServer.frame_post_draw
		if not _room.problem.is_empty():
			return _fail("cannot enter the yard")
	_record.merge({
		"adapter": RenderingServer.get_video_adapter_name(), "render_thread": GsRuntimeReport.has_render_thread(),
		"commit": Engine.get_version_info()["hash"], "size": [root.size.x, root.size.y],
		"fps_cap": Engine.max_fps, "section": _plan["section"], "scene_hz": HZ,
		"stall_frame": int(_plan["stall_frame"]), "frame_basis": "post_draw_to_post_draw",
	})
	var full: bool = _plan["section"] == ""
	var started := Time.get_ticks_usec()
	var start := _room.camera.transform
	if not await _picture("start", full):
		return false
	_record["warmup_ms"] = (Time.get_ticks_usec() - started) / 1000.0
	if _plan.get("deck_probe", false):
		_record["preset_before"] = _preset_active()
	if not await _measure():
		return false
	if _plan.get("deck_probe", false):
		_record["preset_after"] = _preset_active()
	await _drain()
	if not await _drain_drops():
		return false
	if not full:
		return true
	if _room.level != 0 or not _room.camera.transform.is_equal_approx(start):
		return _fail("return missed the starting pose")
	if not await _picture("return", true):
		return false
	await process_frame
	return await _exhibit()


# Read back the optional probe's effective settings outside the timed interval.
# Device identity and presentation cadence are outside this measurement.
func _preset_active() -> bool:
	return (RenderingServer.get_current_rendering_driver_name() == "vulkan"
			and RenderingServer.get_current_rendering_method() == "forward_plus"
			and root.size == Vector2i(1280, 800) and root.scaling_3d_scale == 1.0
			and root.msaa_3d == Viewport.MSAA_DISABLED
			and Engine.max_fps == (0 if _plan["free"] else 30))


func _exhibit() -> bool:
	# Same view and inset as GS-ROOM-1's exhibit check.
	_room.window.visible = false
	_room.pane.visible = false
	_room.particles.visible = false
	_room.character.visible = false
	_room.camera.position = Vector3(-0.6, 1.2, 2.1)
	_room.camera.rotation = Vector3.ZERO
	if not await _picture("exhibit", true):
		return false
	var inner := Room.WINDOW.grow(-0.05)
	var a := _room.camera.unproject_position(Vector3(inner.position.x, inner.end.y, Room.WINDOW_Z))
	var b := _room.camera.unproject_position(Vector3(inner.end.x, inner.position.y, Room.WINDOW_Z))
	var rect := Rect2(a, b - a).intersection(Rect2(Vector2.ZERO, Vector2(root.size)))
	_record["exhibit_rect"] = [int(rect.position.x), int(rect.position.y), int(rect.end.x), int(rect.end.y)]
	await process_frame
	# Vary only the splats. Rebuilding the room here could also change the
	# character, lights or particles and count that as a visible exhibit.
	var shell := Room.baked(_plan["shell"])
	if shell.is_empty():
		return _fail("cannot prepare the empty room")
	var replacement := GaussianSplatWorld3D.new()
	replacement.world = ResourceLoader.load(shell, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)
	if replacement.world == null:
		replacement.free()
		return _fail("cannot load the empty room")
	_room.world.get_parent().remove_child(_room.world)
	_room.world.queue_free()
	_room.world = replacement
	_room.stage.add_child(replacement)
	return await _picture("shell", true)


func _stats() -> Dictionary:
	var renderer: Object = _room.world.get_renderer()
	return {} if renderer == null else renderer.get_render_stats()


func _ready_to_capture(stats: Dictionary) -> bool:
	if int(stats.get("world_drawn_splats", 0)) <= 0 or int(stats.get("hlod_stream_pages_resident", 0)) <= 0:
		return false
	for key in IDLE_COUNTERS:
		if stats.get(key) != 0:
			return false
	return true


# Outside the timed window only. Require the image to be stable while the
# streamer is idle, with the same lower bounds as the fixed GS-ROOM-1 pictures.
func _picture(label: String, save: bool) -> bool:
	var deadline := Time.get_ticks_msec() + int(_plan["warmup_timeout_ms"])
	var last := PackedByteArray()
	var equal := 0
	var since := 0
	while Time.get_ticks_msec() < deadline:
		await GsRuntimeReport.frame_drawn()
		if not _ready_to_capture(_stats()):
			equal = 0
			continue
		var image := root.get_texture().get_image()
		if image == null or image.is_empty():
			return _fail("no image at " + label)
		image.convert(Image.FORMAT_RGB8)
		var pixels := image.get_data()
		var now := Time.get_ticks_msec()
		if now >= deadline:
			break
		if equal == 0 or pixels != last:
			last = pixels
			since = now
			equal = 0
		equal += 1
		if equal >= 5 and now - since >= 300:
			if save and image.save_png(_plan["pictures"].path_join(label + ".png")) != OK:
				return _fail("cannot save " + label)
			return true
	return _fail(label + ": timeout waiting for drawn splats, idle resident pages and a stable picture")


func _measure() -> bool:
	# The anchor draw and all earlier submissions are outside the population.
	await RenderingServer.frame_post_draw
	var previous := Time.get_ticks_usec()
	_record["start_usec"] = previous
	var drawn := Engine.get_frames_drawn()
	_record["submission_before"] = _stats().get("production_metrics", {}).get("gs_game_1_submission_frame")
	# Only read counters inside the rendering callback. Mutate the scene tree
	# in the next process tick. No draw separates finish from the next setup.
	await process_frame
	for section in _sections:
		var phase: Object = section["phase"]
		var label: String = section["name"]
		phase.setup(_room, _plan)
		if not _room.problem.is_empty():
			return _fail(label + ": setup failed")
		for frame in range(section["first"], section["stop"]):
			var local_frame: int = frame - section["first"]
			phase.sample(_room, local_frame)
			if not _room.problem.is_empty():
				return _fail(label + ": sample failed at frame %d" % frame)
			if frame == int(_plan["stall_frame"]):
				var stall_start := Time.get_ticks_usec()
				OS.delay_msec(80)
				var stall_end := Time.get_ticks_usec()
				if _plan.get("deck_probe", false):
					# Sleep may return early on a timer tick. Wait for the measured
					# interval, keeping both timestamps inside this draw.
					while stall_end - stall_start < 80_000:
						OS.delay_usec(80_000 - (stall_end - stall_start))
						stall_end = Time.get_ticks_usec()
					_record["stall_start_usec"] = stall_start
					_record["stall_end_usec"] = stall_end
			await RenderingServer.frame_post_draw
			var boundary := Time.get_ticks_usec()
			var count := Engine.get_frames_drawn()
			if count != drawn + 1 or boundary <= previous:
				return _fail("non-consecutive draw at frame %d" % frame)
			var row := {
				"frame": frame, "phase": label, "local_frame": local_frame, "level": _room.level,
				"boundary_usec": boundary, "frame_ms": (boundary - previous) / 1000.0, "drawn_frames": count - drawn,
				"submission": null, "gpu_frame": null, "gpu_ms": null, "gpu_valid": false,
			}
			previous = boundary
			drawn = count
			_record["frames"].append(row)
			_sample_stats(row)
			if _plan.get("inspect", false) and frame in INSPECT:
				var picture := root.get_texture().get_image()
				if picture == null or picture.is_empty() or picture.save_png(_plan["pictures"].path_join("scene_%04d.png" % frame)) != OK:
					return _fail("cannot capture inspection frame %d" % frame)
			await process_frame
		var result: Variant = phase.finish(_room)
		if not result is Dictionary:
			return _fail(label + ": missing phase result")
		_record["phases"][label] = result
		if result.get("complete") != true or not _room.problem.is_empty():
			return _fail(label + ": incomplete phase")
	_record["end_usec"] = previous
	return true


func _sample_stats(row: Dictionary) -> void:
	var stats := _stats()
	row["drawn_splats"] = stats.get("world_drawn_splats")
	row["source_generation"] = stats.get("hlod_source_generation")
	if int(row["drawn_splats"] if row["drawn_splats"] != null else 0) <= 0 or row["source_generation"] == 0:
		row["world_state"] = {
			"route": stats.get("hlod_reason"), "producer": stats.get("hlod_world_producer_reason"),
			"absent_frames": stats.get("hlod_world_absent_frames"), "budget": stats.get("hlod_budget_g_bytes"),
		}
	row["pending_level"] = _room.pending_level
	row["pages_resident"] = stats.get("hlod_stream_pages_resident")
	row["pages_in_flight"] = stats.get("hlod_stream_pages_in_flight")
	row["dropped_sources"] = stats.get("dropped_sources")
	# Zero drops is meaningful only across an increase of drop_signal_samples.
	for key in DROP_COUNTERS:
		row[key] = stats.get(key)
	var memory := RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_VIDEO_MEM_USED)
	row["memory_mib"] = memory / 1048576.0 if memory > 0 else null
	# Latest viewport times have no frame ID or validity flag. They may lag and
	# are never used to fill a missing per-submission GS measurement.
	var gpu := RenderingServer.viewport_get_measured_render_time_gpu(root.get_viewport_rid())
	var cpu := RenderingServer.viewport_get_measured_render_time_cpu(root.get_viewport_rid())
	row["viewport_gpu_ms"] = gpu if gpu > 0.0 and is_finite(gpu) else null
	row["viewport_cpu_ms"] = cpu if cpu > 0.0 and is_finite(cpu) else null
	_observe_gpu(stats, row, true)


func _observe_gpu(stats: Dictionary, observation: Dictionary, measured: bool) -> void:
	# Keep the raw observation on the draw reporting it. Python independently
	# checks the join to the measured submission, including the three tail draws.
	var timing: Dictionary = stats.get("production_metrics", {})
	var submission: Variant = timing.get("gs_game_1_submission_frame")
	observation["submission"] = submission
	for key in ["gpu_timing_frame_serial", "gpu_timing_frames_behind", "gpu_coherent_frame_serial", "gpu_frame_valid"]:
		observation[key] = timing.get(key)
	var valid: bool = timing.get("gpu_frame_valid") == true
	var ms: Variant = timing.get("gpu_frame_ms") if valid else null
	observation["gpu_frame_ms"] = ms
	if not submission is int:
		return
	if measured:
		_pending[submission] = observation
	var serial: Variant = timing.get("gpu_timing_frame_serial")
	var lag: Variant = timing.get("gpu_timing_frames_behind")
	if not valid or not _pending.has(serial) or serial != timing.get("gpu_coherent_frame_serial"):
		return
	if not lag is int or lag < 0 or lag > MAX_GPU_LAG or submission - serial != lag:
		return
	if ms == null or not is_finite(float(ms)) or ms < 0:
		return
	var row: Dictionary = _pending[serial]
	row["gpu_frame"] = serial
	row["gpu_ms"] = ms
	row["gpu_valid"] = true
	_pending.erase(serial)


# Observe the entire admissible reporting window, even if all samples arrived
# early. A stale or misidentified last result must remain visible to the verdict.
func _drain() -> void:
	_record["timing_cooldown"] = []
	for i in MAX_GPU_LAG:
		await RenderingServer.frame_post_draw
		var observation := {}
		_observe_gpu(_stats(), observation, false)
		_record["timing_cooldown"].append(observation)


# Loss readbacks are asynchronous, one at a time. The first to complete after the
# last timed draw may have been copied before it. The second was copied after it.
func _drain_drops() -> bool:
	var last: Variant = _record["frames"].back()["drop_signal_samples"]
	if not last is int:
		return _fail("no loss readback counter at the last draw")
	var deadline := Time.get_ticks_msec() + int(_plan["warmup_timeout_ms"])
	while true:
		await RenderingServer.frame_post_draw
		var stats := _stats()
		var tail := {}
		for key in DROP_COUNTERS:
			tail[key] = stats.get(key)
		_record["drop_tail"] = tail
		if Time.get_ticks_msec() >= deadline:
			break
		if tail["drop_signal_samples"] is int and tail["drop_signal_samples"] >= last + 2:
			return true
	return _fail("timeout waiting for two loss readbacks after the last draw")
