extends "test_splat_world_change.gd"

# Manual, independent of the registered Splat World Change scenario. Use the
# same --fixed-fps 60 and hlod_main_view_project. With -- --lower-budget,
# start at 256 MiB, lower to 80 on the running blue world, then exchange once
# after exactly 60 draws (as in _run_paged_exchange). -- --lower-budget-now
# sets the budget and assigns the next world before the very same draw.
# -- --lower-auto uses the disturbed root-viewport history and device limit
# of _run_paged_exchange_disturbed() with its 60-draw lead.
# All modes need tests=yes. They deliberately diagnose zero dark frames
# and no overrun on ANY draw, including repricing. This is stricter than
# test_hlod_route_budget_gpu.cpp N-c4-4, which observes a controlled drain.
const CHANGES := 100
const HOLD := 30
const LARGE_MB := 256
const LIMIT_BYTES := PAGED_BUDGET_MB * 1024 * 1024
const REPEAT_TIMEOUT_MSEC := 300_000
const INNER := Rect2i(64, 64, 128, 128)
const COUNTERS := [
	"main_view_frame_count", "hlod_source_generation", "hlod_budget_g_bytes", "hlod_route_live_bytes",
	"hlod_route_retiring_bytes", "hlod_route_owned_bytes", "hlod_route_peak_bytes", "hlod_route_peak_samples",
	"hlod_world_draw_records",
]

var _view: Viewport
var _node: GaussianSplatWorld3D
var _worlds: Array[GaussianSplatWorld] = []
var _last_draw := -1
var _last_main := -1
var _generation := 0
var _observed := {}
var _faults := {}
var _accepted := false
var _failure := ""
var _armed_draw := -1
var _armed_renderer := 0
var _previous_owned: Variant
var _tail_peaks: Array[int] = []
var _overruns := {}


# Delay the terminal marker and quit until even a failed probe has released
# the node and given the streaming workers time to close their files.
func _fail(reason: String) -> void:
	if _failure.is_empty():
		_failure = reason


func _finalize() -> void:
	# A failed or timed-out exchange also owns its generated files.
	_worlds.clear()
	for path in _paths:
		if FileAccess.file_exists(path) and DirAccess.remove_absolute(ProjectSettings.globalize_path(path)) != OK:
			push_warning("Could not release " + path)


# Report one example per failure kind, but keep counting subsequent bad draws.
func _fault(kind: String, overrun := false) -> void:
	var issues := _overruns if overrun else _faults
	if not issues.has(kind):
		issues[kind] = {"count": 0, "first": _observed.duplicate()}
	issues[kind]["count"] += 1


# Every pixel in the middle half, wholly inside both squares. Same dominance
# and black thresholds as _small_budget_points(). A split blue/green image
# also fails, even when each pixel taken separately has a dominant colour.
func _colour(image: Image) -> int:
	var crop := image.get_region(INNER)
	crop.convert(Image.FORMAT_RGB8)
	var pixels := crop.get_data()
	var blue := 0
	var green := 0
	var dark := 0
	for i in range(0, pixels.size(), 3):
		var r := pixels[i]
		var g := pixels[i + 1]
		var b := pixels[i + 2]
		if g > 0.3 * 255 and g > 2 * maxi(r, b):
			green += 1
		elif b > 0.3 * 255 and b > 2 * maxi(r, g):
			blue += 1
		elif maxi(r, maxi(g, b)) < 0.05 * 255:
			dark += 1
	_observed["blue"] = blue
	_observed["green"] = green
	_observed["black"] = dark
	if blue == INNER.get_area():
		return 2
	if green == INNER.get_area():
		return 1
	return -1


func _sample() -> int:
	var image := _view.get_texture().get_image()
	var renderer := _node.get_renderer()
	var stats := renderer.get_render_stats() if renderer != null else {}
	_observed = {"change": _metrics["started"], "draw": Engine.get_frames_drawn()}
	_observed["renderer"] = renderer.get_instance_id() if renderer != null else null
	_observed["detail"] = {"records": stats.get("hlod_world_draw_records"), "drawn": stats.get("hlod_stream_drawn_nodes"),
			"resident": stats.get("hlod_stream_resident_nodes"), "pages": stats.get("hlod_stream_pages_resident"),
			"capacity": stats.get("hlod_stream_pages_capacity")}
	for key in COUNTERS:
		_observed[key] = stats.get(key)
	_observed["paged"] = stats.get("hlod_stream_paged")
	_observed["active"] = stats.get("hlod_active")
	_observed["g_source"] = stats.get("hlod_budget_g_source")
	_observed["refusals"] = stats.get("hlod_budget_change_refusals")
	_observed["last_refusal"] = stats.get("hlod_budget_change_last_refusal")
	_metrics["last"] = _observed
	if image == null or image.is_empty() or image.get_size() != VIEW:
		return -1
	return _colour(image)


func _valid_counters() -> bool:
	for key in COUNTERS:
		if not _observed[key] is int:
			return false
	var live: int = _observed["hlod_route_live_bytes"]
	var retiring: int = _observed["hlod_route_retiring_bytes"]
	return live > 0 and retiring >= 0 and _observed["hlod_route_owned_bytes"] == live + retiring \
			and _observed["hlod_route_peak_samples"] > 0 and _observed["hlod_route_peak_bytes"] >= live + retiring \
			and _observed["hlod_source_generation"] != 0 and _observed["hlod_world_draw_records"] > 0 \
			and _observed["active"] == true and _observed["paged"] == true


func _warm(budget: int) -> bool:
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	var steady := 0
	while steady < HOLD:
		await GsRuntimeReport.frame_drawn()
		var blue := _sample() == 2
		if not _check(Time.get_ticks_msec() < limit, "blue paged world did not settle at %d bytes" % budget):
			return false
		var ready: bool = blue and _valid_counters() and _observed["hlod_budget_g_bytes"] == budget \
				and _observed["hlod_route_retiring_bytes"] == 0
		steady = steady + 1 if ready else 0
	return _anchor(budget)


func _anchor(budget: int) -> bool:
	_metrics["before"] = _observed
	_last_draw = _observed["draw"]
	_last_main = _observed["main_view_frame_count"]
	_generation = _observed["hlod_source_generation"]
	_previous_owned = _observed["hlod_route_owned_bytes"]
	return _check(_observed["hlod_route_peak_bytes"] <= budget, "initial route peak exceeds its budget")


# Prove the ledger was empty between the two observations. The command queue
# must have executed the reset before get_render_stats() reads it, even when
# that call already rested the render thread earlier in the same process frame.
func _arm_peak() -> bool:
	_armed_draw = -1
	var renderer := _node.get_renderer()
	if not _check(renderer != null and renderer.has_method("test_reset_hlod_route_peak"), "tests=yes peak reset required"):
		return false
	RenderingServer.call_on_render_thread(Callable(renderer, "test_reset_hlod_route_peak"))
	if GsRuntimeReport.has_render_thread():
		RenderingServer.force_sync()
	var reset := renderer.get_render_stats()
	if not _check(reset.get("hlod_route_peak_bytes") == 0 and reset.get("hlod_route_peak_samples") == 0
			and reset.get("main_view_frame_count") == _last_main and Engine.get_frames_drawn() == _last_draw,
			"peak reset missing or draw changed before measurement"):
		return false
	_armed_renderer = renderer.get_instance_id()
	_armed_draw = _last_draw
	_metrics["verified_resets"] += 1
	return true


# Group identical samples into consecutive runs. Keep peaks even for draws
# under the old, still active G. A requested limit is not an admission.
func _record_lowering(colour: int) -> void:
	var phase := "lead" if _metrics["started"] == 0 else "exchange"
	var window: Dictionary = _metrics[phase]
	var samples: Array = window["runs"]
	var row := [_observed["hlod_budget_g_bytes"], _observed["hlod_route_live_bytes"],
			_observed["hlod_route_retiring_bytes"], _observed["hlod_route_owned_bytes"],
			_observed["hlod_route_peak_bytes"], _observed["refusals"], colour, _observed["hlod_route_peak_samples"]]
	if samples.is_empty() or samples[-1][1] != row:
		samples.append([1, row])
	else:
		samples[-1][0] += 1
	window["frames"] += 1
	if row[0] != LIMIT_BYTES:
		window["g_not_at_target"] += 1
	if row[3] is int and row[3] > LIMIT_BYTES:
		window["owned_above_target"] += 1
		window["max_excess_bytes"] = maxi(window["max_excess_bytes"], row[3] - LIMIT_BYTES)
	if row[4] is int:
		window["peak_bytes"] = maxi(window.get("peak_bytes", 0), row[4])
	if row[0] is int and row[4] is int and row[7] is int and row[7] > 0:
		var epochs: Array = window["epochs"]
		if epochs.is_empty() or epochs[-1]["active_g_bytes"] != row[0]:
			epochs.append({"active_g_bytes": row[0], "frames": 0, "samples": 0, "peak_bytes": row[4]})
		var epoch: Dictionary = epochs[-1]
		epoch["frames"] += 1
		epoch["samples"] += row[7]
		epoch["peak_bytes"] = maxi(epoch["peak_bytes"], row[4])


# This reports measurements, not a verdict on C++ N-c4-4. That test has its
# own object margin and retire window. Here no objects remain at repricing.
func _observe_drain() -> void:
	var drain: Dictionary = _metrics["drain"]
	if drain.is_empty():
		drain["first_active_draw"] = _observed["draw"]
		drain["owned_before"] = _previous_owned
		drain["frames"] = 0
	drain["frames"] += 1
	var peak: int = _observed["hlod_route_peak_bytes"]
	drain["peak_bytes"] = maxi(drain.get("peak_bytes", 0), peak)
	if drain["owned_before"] is int:
		drain["peak_above_before"] = drain["peak_bytes"] > drain["owned_before"]
	drain["end_owned"] = _observed["hlod_route_owned_bytes"]
	drain["end_within_g"] = drain["end_owned"] <= LIMIT_BYTES
	_tail_peaks.append(peak)
	if _tail_peaks.size() > 8:
		_tail_peaks.pop_front()
	if _tail_peaks.size() == 8:
		drain["tail_8_peak_bytes"] = _tail_peaks.max()
		drain["tail_8_within_g"] = drain["tail_8_peak_bytes"] <= LIMIT_BYTES


func _account(colour: int) -> void:
	_metrics["frames"] += 1
	if colour < 0:
		if not _observed.has("black"):
			_fault("missing_image")
		elif _observed["black"] == INNER.get_area():
			_fault("black")
		else:
			_fault("mixed_or_incomplete")
	if _observed["draw"] != _last_draw + 1 or _observed["main_view_frame_count"] != _last_main + 1:
		_fault("nonconsecutive_draw")
	_last_draw = _observed["draw"]
	if _observed["main_view_frame_count"] is int:
		_last_main = _observed["main_view_frame_count"]
	var active_g: Variant = _observed["hlod_budget_g_bytes"]
	var fresh: bool = _armed_draw >= 0 and _armed_draw + 1 == _observed["draw"] and _armed_renderer == _observed["renderer"] \
			and _observed["hlod_route_peak_samples"] is int and _observed["hlod_route_peak_samples"] > 0 \
			and _observed["hlod_route_peak_bytes"] is int and _observed["hlod_route_owned_bytes"] is int
	_armed_draw = -1
	if fresh:
		_metrics["sampled_draws"] += 1
		if _metrics["initial_mib"] != PAGED_BUDGET_MB and active_g == LIMIT_BYTES:
			_observe_drain()
	else:
		_fault("unproven_peak_sample")
	_previous_owned = _observed["hlod_route_owned_bytes"]
	if _metrics["initial_mib"] != PAGED_BUDGET_MB:
		_record_lowering(colour)
		if not _observed["refusals"] is int:
			_fault("missing_refusal_counter")
	if active_g == LIMIT_BYTES:
		_accepted = true
	elif _accepted or active_g != _metrics["before"]["hlod_budget_g_bytes"] or colour == 1:
		_fault("wrong_budget")
	if not _valid_counters():
		_fault("missing_or_inconsistent_counters")
	for key in ["live", "retiring", "owned", "peak"]:
		var field: String = "hlod_route_" + key + "_bytes"
		if _observed[field] is int:
			_metrics["max_bytes"][key] = maxi(_metrics["max_bytes"].get(key, 0), _observed[field])
	if active_g is int:
		if _observed["hlod_route_owned_bytes"] is int and _observed["hlod_route_owned_bytes"] > active_g:
			_fault("live_plus_retiring_over_active_g", true)
		if _observed["hlod_route_peak_bytes"] is int and _observed["hlod_route_peak_bytes"] > active_g:
			_fault("route_peak_over_active_g", true)


# For the control, account for every draw from the budget write, including
# frames where the old world has refused the new budget. Never wait for
# acceptance to initiate the exchange.
func _lower(lead: int) -> bool:
	_metrics["run_columns"] = ["active_g_bytes", "live", "retiring", "owned", "peak", "refusals", "colour", "peak_samples"]
	for phase in ["lead", "exchange"]:
		_metrics[phase] = {"runs": [], "epochs": [], "frames": 0, "g_not_at_target": 0, "owned_above_target": 0, "max_excess_bytes": 0}
	_set_budget(PAGED_BUDGET_MB)
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	for i in range(lead):
		await GsRuntimeReport.frame_drawn()
		var colour := _sample()
		_account(colour)
		if colour != 2 or _observed["hlod_source_generation"] != _generation:
			_fault("blue_lost_while_lowering")
		if not _arm_peak():
			return false
		if not _check(Time.get_ticks_msec() < limit, "60 draws before assignment timed out"):
			return false
	if lead > 0:
		_metrics["before_assignment"] = _observed
	return true


# Different cuts can occupy precisely the same storage. A positive delta
# with a different cut blocks a clean result but does not establish a leak.
func _compare_memory(start: Dictionary, finish: Dictionary) -> void:
	var pair := {"from": start, "to": finish, "same_detail": start["detail"] == finish["detail"]}
	_metrics["comparisons"].append(pair)
	var increasing := false
	for key in ["live", "owned"]:
		pair[key + "_delta"] = finish[key] - start[key]
		if pair[key + "_delta"] > 0:
			increasing = true
	for item in [start, finish]:
		for value in item["detail"].values():
			if not value is int or value <= 0:
				pair["result"] = "missing_detail"
				_fault("missing_detail")
				return
	if increasing:
		pair["result"] = "increased_at_same_detail" if pair["same_detail"] else "inconclusive_different_detail"
		_fault(pair["result"])
	else:
		pair["result"] = "no_growth"


func _endpoint(row: Dictionary) -> Dictionary:
	return {"change": row["change"], "draw": row["draw"], "detail": row["detail"],
			"live": row["hlod_route_live_bytes"], "owned": row["hlod_route_owned_bytes"]}


# Each destination has a 30-frame hold, including the initial blue view.
func _settled_memory(index: int, target: int) -> void:
	if not _valid_counters():
		_fault("missing_settled_memory")
		return
	var history: Dictionary = _metrics["settled"]
	var side := "green" if target == 1 else "blue"
	var end := _endpoint(_observed)
	if not history.has(side):
		history[side] = {"first": end, "count": 0}
	var entry: Dictionary = history[side]
	entry["last"] = end
	entry["count"] += 1
	if index >= CHANGES - 1:
		_compare_memory(entry["first"], end)
	if index == CHANGES:
		_compare_memory(_endpoint(_metrics["before"]), end)


func _change(index: int) -> bool:
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	var target := 1 if index % 2 == 1 else 2
	_metrics["started"] = index
	_node.world = _worlds[index % 2]
	var frames := 0
	var first := -1
	var steady := 0
	var incoming := 0
	while steady < HOLD:
		var says_shown := await _drawn_as_shown(_node)
		if not _failure.is_empty():
			return false
		var colour := _sample()
		_account(colour)
		frames += 1
		if colour == target and first < 0:
			first = frames
			if _observed["hlod_source_generation"] is int:
				incoming = _observed["hlod_source_generation"]
			if incoming == 0 or incoming == _generation:
				_fault("unchanged_source")
		if first >= 0 and colour != target:
			_fault("incoming_disappeared")
		if says_shown != (colour == target):
			_fault("status_disagrees_with_image")
		if _observed["hlod_source_generation"] != (incoming if first >= 0 else _generation):
			_fault("wrong_source_generation")
		if not _still_comes("80 MiB change %d" % index, _node, limit):
			return false
		var settled: bool = colour == target and says_shown and incoming != 0 and incoming != _generation \
				and _observed["hlod_source_generation"] == incoming and _observed["hlod_route_retiring_bytes"] == 0
		steady = steady + 1 if settled else 0
		if (steady < HOLD or index < _metrics["requested"]) and not _arm_peak():
			return false
	if _metrics["requested"] == CHANGES:
		_settled_memory(index, target)
	_generation = incoming
	_metrics["completed"] += 1
	_metrics["first_new_draws"].append(first)
	return true


# Mirror the original disturbed sequence on the root viewport. Do not warm
# for another frame after _shown(): the resource history at the write matters.
func _disturb() -> bool:
	Engine.physics_ticks_per_second = 30
	Engine.physics_jitter_fix = 0.0
	root.use_taa = false
	root.msaa_3d = Viewport.MSAA_DISABLED
	ProjectSettings.set_setting("rendering/gaussian_splatting/animation/wind_enabled", false)
	ProjectSettings.emit_signal("settings_changed")
	_view = root
	_stage = Node3D.new()
	root.add_child(_stage)
	_camera = _add_view(_stage)
	_metrics["frames_until_shown"] = {}
	var worlds: Array[GaussianSplatWorld] = []
	for color in COLORS:
		var world := _tiles(color)
		if not _check(world != null and world.has_hlod_paged_source() and not world.has_resident_gaussian_data(),
				"expected a paged file for each world"):
			return false
		worlds.append(world)
	_paged = false
	var memory := _resource(COLORS[0], EXCHANGE_WORLD)
	_paged = true
	if not _check(memory != null, "in-memory world could not be built"):
		return false
	var node := GaussianSplatWorld3D.new()
	_stage.add_child(node)
	for drawn in ["a world in memory", "a paged world"]:
		node.world = memory if drawn == "a world in memory" else worlds[0]
		node.set_meta("color", 0)
		if not await _shown("before the objects, " + drawn, node):
			return false
		for i in range(30):
			await GsRuntimeReport.frame_drawn()
		# A splat object comes two frames after the assignment, and goes again in the next exchange.
		var objects: Array[GaussianSplatNode3D] = []
		var comes := func(frame: int) -> void:
			if frame == 2:
				objects.append(_object())
				_stage.add_child(objects[0])
		if await _never_empty("paged, an object comes beside " + drawn, 0, 1, func() -> void: node.world = worlds[1], comes) < 0:
			return false
		var goes := func(frame: int) -> void:
			if frame == 2:
				objects.pop_back().queue_free()
		if await _never_empty("paged, an object goes beside " + drawn, 1, 2, func() -> void: node.world = worlds[2], goes) < 0:
			return false
		node.world = null
		if not await _turns("between the worlds, " + drawn, -1, 4):
			return false
	# The coarsest level cannot be read: the drawn world goes, as with a world that nobody loaded ahead, and does not stand for ever.
	node.world = worlds[0]
	node.set_meta("color", 0)
	if not await _shown("before the unreadable world", node):
		return false
	var damaged := _tiles(COLORS[1])
	if not _check(damaged != null and damaged.has_hlod_paged_source(), "missing world to damage"):
		return false
	var file := FileAccess.open(_paths[-1], FileAccess.READ_WRITE)
	if not _check(file != null, "the file of a world cannot be damaged"):
		return false
	var zeros := PackedByteArray()
	zeros.resize(int(file.get_length() / 2))
	file.seek(file.get_length() - zeros.size())
	file.store_buffer(zeros)
	var written := file.get_error()
	file.close()
	if not _check(written == OK, "failed to damage the temporary world"):
		return false
	node.world = damaged
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	while _seen(get_root()) == 0:
		await GsRuntimeReport.frame_drawn()
		if not _check(Time.get_ticks_msec() < limit, "the drawn world stays although the next one cannot be read"):
			return false
	node.world = worlds[2]
	node.set_meta("color", 2)
	if not await _shown("after the unreadable world", node):
		return false
	_node = node
	_worlds = [worlds[2], worlds[1]]
	if not _check(_sample() == 2 and _valid_counters(), "missing blue paged baseline after disturbance"):
		return false
	_metrics["disturbed"] = _small_budget_stats(node)
	if not _check(_observed["g_source"] == "device_limit" and _observed["hlod_budget_g_bytes"] > LIMIT_BYTES
			and _observed["hlod_route_live_bytes"] > LIMIT_BYTES, "auto budget or live bytes not above 80 MiB"):
		return false
	return _anchor(_observed["hlod_budget_g_bytes"])


func _probe() -> bool:
	_deadline = Time.get_ticks_msec() + REPEAT_TIMEOUT_MSEC
	_report = GsRuntimeReport.new("Paged World Change Repeat")
	var args := OS.get_cmdline_user_args()
	var immediate := "--lower-budget-now" in args
	var automatic := "--lower-auto" in args
	var lower := automatic or immediate or "--lower-budget" in args
	var initial := 0 if automatic else (LARGE_MB if lower else PAGED_BUDGET_MB)
	var changes := 1 if lower else CHANGES
	_metrics = {"requested": changes, "started": 0, "completed": 0, "frames": 0, "faults": _faults,
			"first_new_draws": [], "initial_mib": initial, "requested_budget_bytes": LIMIT_BYTES,
			"render_thread": GsRuntimeReport.has_render_thread(), "pixels_per_frame": INNER.get_area(),
			"max_bytes": {}, "settled": {}, "hold_frames": HOLD, "comparisons": [], "sampled_draws": 0, "verified_resets": 0,
			"drain": {}, "strict_diagnostic": {"overruns": _overruns, "status": "incomplete",
					"rule": "No dark frames or bytes above active G even during drain. Separate from C++ N-c4-4."}}
	if not _check(args.is_empty() or (args.size() == 1 and lower), "expected no arguments, --lower-budget, --lower-budget-now or --lower-auto"):
		return false
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD required"):
		return false
	root.size = VIEW
	_set_budget(initial)
	if automatic:
		if not await _disturb():
			return false
	else:
		var view := SubViewport.new()
		view.own_world_3d = true
		view.size = VIEW
		view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
		root.add_child(view)
		_view = view
		_add_view(_view)
		_worlds = [_tiles(COLORS[2]), _tiles(COLORS[1])]
		for world in _worlds:
			if not _check(world != null and world.has_hlod_paged_source() and not world.has_resident_gaussian_data(),
					"expected a paged file for each world"):
				return false
		_node = GaussianSplatWorld3D.new()
		_node.world = _worlds[0]
		_view.add_child(_node)
		if not await _warm(initial * 1024 * 1024):
			return false
	if not _arm_peak():
		return false
	if lower and not await _lower(0 if immediate else 60):
		return false
	for index in range(1, changes + 1):
		if not await _change(index):
			return false
	if not lower:
		for side in ["green", "blue"]:
			if not _check(_metrics["settled"].get(side, {}).get("count", 0) * 2 == CHANGES,
					"incomplete settled memory series for " + side):
				return false
		if not _check(_metrics["comparisons"].size() == 3, "missing growth comparison"):
			return false
	if not _check(_metrics["sampled_draws"] == _metrics["frames"] and _metrics["verified_resets"] == _metrics["frames"],
			"missing fresh per-draw peaks"):
		return false
	if lower and not _check(_metrics["lead"]["frames"] == (0 if immediate else 60)
			and _metrics["exchange"]["frames"] >= HOLD, "incomplete budget observation"):
		return false
	if not _check(_metrics["completed"] == changes and _metrics["frames"] >= HOLD * changes
			and _metrics["frames"] == Engine.get_frames_drawn() - _metrics["before"]["draw"]
			and _metrics["max_bytes"].size() == 4 and _accepted, "paged exchanges incomplete"):
		return false
	_metrics["strict_diagnostic"]["status"] = "passed" if _overruns.is_empty() and _faults.is_empty() else "failed"
	if not _check(_faults.is_empty(), "paged exchanges faulty or comparison inconclusive"):
		return false
	return _check(_overruns.is_empty(), "strict diagnostic: bytes over active G (no drain allowance)")


func _run() -> void:
	var passed := await _probe()
	if is_instance_valid(_stage):
		_stage.queue_free()
	elif is_instance_valid(_view) and _view != root:
		_view.queue_free()
	_worlds.clear()
	# Keep a separate cleanup allowance when measurement itself timed out.
	var limit := Time.get_ticks_msec() + WAIT_MSEC
	while not _paths.is_empty() and Time.get_ticks_msec() < limit:
		await GsRuntimeReport.frame_drawn()
		for path in _paths.duplicate():
			if DirAccess.remove_absolute(ProjectSettings.globalize_path(path)) == OK:
				_paths.erase(path)
	_metrics["unreleased_files"] = _paths.size()
	if not _paths.is_empty():
		_failure += " paged world file still open"
	if not passed or not _failure.is_empty():
		super._fail(_failure if not _failure.is_empty() else "probe did not complete")
		return
	_metrics["world_change_status"] = "passed"
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_report.emit_pass()
	quit(0)
