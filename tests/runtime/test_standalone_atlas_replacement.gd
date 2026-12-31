extends SceneTree

# Two nodes initially share one atlas entry. Replace only the right asset at
# frame 27. Run with --path tests/runtime/hlod_main_view_project --fixed-fps 60
# and --script <absolute path to this file> on a native RenderingDevice.
# Append -- regrow to share a larger red asset at frame 56 under 63 MiB.
# With -- fallback, initially cap the atlas itself at 12 MiB, then lift
# that cap for the split. Exercise retirement and regrowth under the same G.
# With -- wide, larger screen footprints need the space for tile sorting.
# With -- limited, keep the 12 MiB atlas limit throughout the same-size run.
# With -- same (63 MiB), switch both nodes together at frames 27 and 56
# to new shared assets of unchanged size, first green and then red.
# With -- approach or -- resize (72 MiB), keep the shared asset, but halve the
# camera distance or enlarge the window at frame 27. The spare atlas space must
# give way to the larger view: both objects draw again within YIELD_FRAMES.
# Add control as a second argument on a build that never takes the space.
# GPU CI runs regrow, same, approach and resize through the scripts
# test_standalone_atlas_regrow.gd, _same_size.gd, _approach.gd and _resize.gd.
# These are the earliest switch frames. Keep checking the same view until
# its asynchronous samples arrive before switching to the next asset.
const GsRuntimeReport := preload("gs_runtime_report.gd")
const ATLAS_LIMIT := "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb"
const VIEW := Vector2i(640, 384)
const SIDE := 256
const COUNT := SIDE * SIDE
const BEFORE := 26
const AFTER := 42
const REGROW_START := 56
const REGROW_END := 104
const EXTRA_ROWS := 60
const MAX_REFUSALS := 3
const YIELD_FRAMES := 12
const YIELD_STEADY := 30
const CENTRE_PX := 80
const PROBE_COUNT := 29 * 29
const LIVE := "hlod_route_live_bytes_by_source"
const RETIRING := "hlod_route_retiring_bytes_by_source"
const FREED := "hlod_route_freed_bytes_by_source"
const SAMPLES := "hlod_route_peak_samples"
const SKIPPED := "hlod_brake_retry_skipped_frames"
const READS := "drop_signal_samples"
const RECORDS := "sampled_overlap_records_total"
const COUNTERS := [
	"main_view_frame_count", "hlod_budget_g_bytes", "hlod_bundle_device_bytes", "hlod_route_owned_bytes",
	"hlod_route_live_bytes", "hlod_route_retiring_bytes", "hlod_route_peak_bytes", SAMPLES, SKIPPED,
	"hlod_emergency_brake_frames", "splat_composite_passes_frame", READS, RECORDS,
]
const LOSSES := [
	"overflow_drop_events", "binning_drop_events", "binning_budget_drop_events", "binning_tile_range_drop_events",
	"raster_tile_cap_drop_events", "sampled_dropped_records_total", "sampled_raster_cap_dropped_records_total",
]

var _left := GaussianSplatNode3D.new()
var _right := GaussianSplatNode3D.new()
var _report := GsRuntimeReport.new(_scenario())
var _renderer_id := 0
var _previous := {}
var _args := _arguments()
var _fallback := _args.has("fallback")
var _regrow := _args.has("regrow") or _fallback
var _wide := _args.has("wide")
var _limited := _args.has("limited")
var _same := _args.has("same") or _limited or _wide
var _three_phases := _regrow or _same
var _approach := _args.has("approach")
var _yield := _approach or _args.has("resize")
var _control := _args.has("control")
var _budget_mb := 63 if _three_phases else (72 if _yield else 65)
var _budget_bytes := _budget_mb * 1048576
var _frame := 0
var _deadline := 0
var _draining := false
var _phase := "a"
var _prior := {}
var _refusals: Array[Dictionary] = []
var _earlier_refusals := 0
var _backoff_seen := false
var _metrics := {"budget_mib": _budget_mb, "probes_per_side": PROBE_COUNT, "a_draws": 0, "b_draws": 0,
		"drain_draws": 0, "fresh_ledger_frames": 0, "backoff_without_measurement": 0}


func _scenario() -> String:
	return "Standalone Atlas Replacement"


func _arguments() -> PackedStringArray:
	return OS.get_cmdline_user_args()


func _init() -> void:
	call_deferred("_main")


func _asset(m_per_px: float, green: bool, extra_rows := 0) -> GaussianSplatAsset:
	# Two 128px fields on the same axial plane, sampled at half-pixel pitch.
	# Short radii keep the splat/tile overlaps low. DC only.
	var positions := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colours := PackedFloat32Array()
	var opacity := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var radius := 0.018 if _wide else 0.0075
	var dc := PackedFloat32Array([-2.0, 2.0, -2.0] if green else [2.0, -2.0, -2.0])
	# In regrow, C repeats the first 60 rows at unchanged screen extent.
	for y in range(SIDE + extra_rows):
		for x in range(SIDE):
			positions.append_array([(x - 128) * 0.5 * m_per_px, (y % SIDE - 128) * 0.5 * m_per_px, 0.0])
			rotations.append_array([1.0, 0.0, 0.0, 0.0])
			colours.append_array(dc)
			opacity.append(5.0)
			scales.append_array([radius, radius, 0.000002])
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(COUNT + extra_rows * SIDE)
	asset.set_positions(positions)
	asset.set_rotations(rotations)
	asset.set_scales(scales)
	asset.set_sh_dc_coefficients(colours)
	asset.set_opacity_logits(opacity)
	return asset


func _patch(image: Image, x_centre: int, y_centre := 192) -> Dictionary:
	var red := 0
	var green := 0
	var dark := 0
	for y in range(y_centre - 56, y_centre + 57, 4):
		for x in range(x_centre - 56, x_centre + 57, 4):
			var c := image.get_pixel(x, y)
			red += int(c.r >= 0.5 and maxf(c.g, c.b) <= 0.1)
			green += int(c.g >= 0.5 and maxf(c.r, c.b) <= 0.1)
			dark += int(c.v < 0.1)
	return {"red": red, "green": green, "dark": dark, "centre": image.get_pixel(x_centre, y_centre).to_html()}


func _finish(reason: String) -> void:
	if reason.is_empty() and not _yield and (not _metrics.has("a_last") or not _metrics.has("b_scratch") \
			or (_three_phases and not _metrics.has("c_scratch")) or _metrics["drain_draws"] == 0):
		reason = "Missing draw window, scratch evidence or final readbacks"
	_metrics["error"] = reason
	_metrics["refusals"] = _refusals
	_metrics["refusal_count"] = _refusals.size()
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	if reason.is_empty():
		_report.emit_pass()
	else:
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	quit(0 if reason.is_empty() else 1)


func _source_sum(sources: Variant) -> int:
	if not sources is Dictionary or not sources.has("bundle"):
		return -1
	var total := 0
	for value in sources.values():
		if not value is int or value < 0 or value > _budget_bytes:
			return -1
		total += value
	return total


func _ledger(s: Dictionary, refused: bool) -> String:
	for key in COUNTERS:
		if not s.get(key) is int or s[key] < 0:
			return "Missing counter " + key
	for key in LOSSES:
		if not s.get(key) is int or s[key] != 0:
			return "Missing loss counter or lost records: " + key
	var live: int = s["hlod_route_live_bytes"]
	var retiring: int = s["hlod_route_retiring_bytes"]
	var owned: int = s["hlod_route_owned_bytes"]
	var peak: int = s["hlod_route_peak_bytes"]
	if s["hlod_budget_g_bytes"] != _budget_bytes or live <= 0 or live + retiring != owned or owned > peak or peak > _budget_bytes \
			or _source_sum(s.get(LIVE)) != live or _source_sum(s.get(RETIRING)) != retiring \
			or s[LIVE]["bundle"] != s["hlod_bundle_device_bytes"]:
		return "Inconsistent ledger or over budget"
	if not s[LIVE].has("hlod_scratch") or not s[RETIRING].has("hlod_scratch") \
			or not s.get(FREED) is Dictionary or not s[FREED].get("hlod_scratch") is int \
			or s[FREED]["hlod_scratch"] < _previous.get(FREED, {}).get("hlod_scratch", 0):
		return "Missing scratch ledger or reset free counter"
	for key in [SAMPLES, READS, RECORDS, "hlod_route_peak_bytes", SKIPPED]:
		if s[key] < _previous.get(key, 0):
			return "Counter reset: " + key
	if s[SAMPLES] > _previous.get(SAMPLES, 0):
		_metrics["fresh_ledger_frames"] += 1
	else:
		# A skipped retry reuses the preceding refusal's ledger. It cannot
		# establish a new refusal or prove that the route recovered.
		if not refused or _refusals.size() == _earlier_refusals or _backoff_seen \
				or s[SKIPPED] != _previous[SKIPPED] + 1 or s[LIVE] != _previous[LIVE] \
				or s[RETIRING] != _previous[RETIRING] or s[FREED] != _previous[FREED] \
				or peak != _previous["hlod_route_peak_bytes"]:
			return "Stale ledger without a matching skipped retry"
		_backoff_seen = true
		_metrics["backoff_without_measurement"] += 1
	return ""


func _refused(s: Dictionary, row: Dictionary) -> String:
	if not _fallback:
		return "Replacement must draw without a refusal"
	if _phase == "a" or _metrics[_phase + "_draws"] != 0 or _refusals.size() - _earlier_refusals >= MAX_REFUSALS:
		return "Refusal outside the initial replacement window"
	if s.get("hlod_reason") != "hlod_candidate_memory_limit" \
			or s.get("hlod_emergency_brake_reason") != "hlod_emergency_brake:candidate_memory_limit" \
			or s.get("hlod_emergency_brake_action") != "empty" or s["splat_composite_passes_frame"] != 0 \
			or s["main_view_frame_count"] != _previous["main_view_frame_count"] or s["hlod_bundle_device_bytes"] != 0 \
			or _prior["bundle"] <= 0 or s[RETIRING]["bundle"] != _prior["bundle"]:
		return "Missing candidate refusal or original retiring bundle"
	# No main view ran. Per-instance draw counters are absent on this path.
	if s.get("object_drawn_splats_by_instance", {}) != {} or row["left"]["dark"] != PROBE_COUNT \
			or row["right"]["dark"] != PROBE_COUNT:
		return "Unexpected draw or stale pixels during refusal"
	_refusals.append(row)
	return ""


func _draw(s: Dictionary, row: Dictionary) -> String:
	var assets := 2 if _phase == "b" and not _same else 1
	var count := 80896 if _phase == "c" and _regrow else COUNT
	if s.get("hlod_reason") != "active" or s.get("route_skip_reason") != "none" \
			or s["main_view_frame_count"] != row["frame"] - _refusals.size() or s["splat_composite_passes_frame"] != 1 \
			or s.get("dropped_sources") != 0 or s.get("sort_input_sources") != ["objects"] \
			or s.get("hlod_instance_assets") != assets or s.get("hlod_instance_region_records") != assets * count \
			or s.get("hlod_instance_admitted_objects") != 2 or s.get("hlod_instance_refused_objects") != 0:
		return "Incomplete atlas, source or main view"
	if row["drawn_left"] != count or row["drawn_right"] != count \
			or row["left"]["green" if _same and _phase == "b" else "red"] != PROBE_COUNT \
			or row["right"]["green" if _phase == "b" else "red"] != PROBE_COUNT:
		return "Missing draw or incorrect colour"
	var bundle: int = s["hlod_bundle_device_bytes"]
	if bundle <= 0 or row["live_scratch"] <= 0:
		return "Missing live bundle or scratch"
	var reserved: Variant = s.get("hlod_object_tail_reserved_records")
	if _wide or _limited or (_fallback and _phase == "a"):
		if reserved != 0:
			return "Unexpected spare atlas at the expense of the first view"
	elif not _fallback and _phase != "a" and reserved != 2 * COUNT:
		return "Missing paid atlas space for the shared pair"
	if not _fallback:
		var initial: Dictionary = _metrics.get("a_first", row)
		if row["live_scratch"] != initial["live_scratch"] or row["retiring_scratch"] != 0 \
				or row["freed_scratch"] != initial["freed_scratch"]:
			return "Scratch changed inside the shared reserve"
	elif _phase == "b" and row["live_scratch"] >= _prior["live_scratch"]:
		return "Scratch did not shrink for B"
	elif _phase == "c" and row["live_scratch"] <= _prior["live_scratch"]:
		return "Scratch did not grow for C"
	if _metrics[_phase + "_draws"] == 0:
		_metrics[_phase + "_first"] = row
		# Only this transition's refusals are priced against the new bundle.
		# Other buffers may also retire alongside the preceding bundle.
		for i in range(_earlier_refusals, _refusals.size()):
			var pending := _refusals[i]
			var together: int = pending["owned"] + bundle
			pending["with_replacement"] = together
			if together <= _budget_bytes:
				return "Replacement already fit beside the retiring bundle"
	_metrics["drain_draws" if _draining else _phase + "_draws"] += 1
	return ""


func _observe(frame: int) -> String:
	var image := root.get_texture().get_image()
	var renderer := _left.get_renderer()
	if image == null or image.get_size() != VIEW or renderer == null or _right.get_renderer() != renderer:
		return "Missing image or shared renderer"
	if frame == 1:
		_renderer_id = renderer.get_instance_id()
	var shared := _same or _phase != "b"
	if renderer.get_instance_id() != _renderer_id or (_left.splat_asset == _right.splat_asset) != shared:
		return "Renderer or asset identity mismatch"
	if _same and (_left.splat_asset == null or _left.splat_asset.get_instance_id() != _metrics["asset_ids"][_phase]):
		return "Wrong shared asset for " + _phase
	var s := renderer.get_render_stats()
	var drawn: Dictionary = s.get("object_drawn_splats_by_instance", {})
	var row := {"frame": frame, "phase": _phase, "main": s.get("main_view_frame_count"), "reason": s.get("hlod_reason"),
			"left": _patch(image, 320 - CENTRE_PX), "right": _patch(image, 320 + CENTRE_PX),
			"drawn_left": drawn.get(_left.get_instance_id()), "drawn_right": drawn.get(_right.get_instance_id()),
			"owned": s.get("hlod_route_owned_bytes"), "peak": s.get("hlod_route_peak_bytes"),
			"reserved": s.get("hlod_object_tail_reserved_records"), "overlap": s.get("hlod_overlap_capacity_records"),
			"bundle": s.get("hlod_bundle_device_bytes"), "retiring": s.get("hlod_route_retiring_bytes"),
			"ledger_samples": s.get(SAMPLES), "readbacks": s.get(READS), "records": s.get(RECORDS)}
	if _same:
		row["assets"] = s.get("hlod_instance_assets")
		row["region_records"] = s.get("hlod_instance_region_records")
	_metrics["last"] = row
	if not s.get("hlod_active") is bool or image.get_pixel(10, 10).v >= 0.1 or image.get_pixel(320, 192).v >= 0.1:
		return "Missing route state or invalid background"
	var refused: bool = not s["hlod_active"]
	var problem := _ledger(s, refused)
	if not problem.is_empty():
		return problem
	row["retiring_bundle"] = s[RETIRING]["bundle"]
	row["live_scratch"] = s[LIVE]["hlod_scratch"]
	row["retiring_scratch"] = s[RETIRING]["hlod_scratch"]
	row["freed_scratch"] = s[FREED]["hlod_scratch"]
	row["fresh_ledger"] = s[SAMPLES] > _previous.get(SAMPLES, 0)
	row["skipped_retries"] = s[SKIPPED]
	if s["hlod_emergency_brake_frames"] != _refusals.size() + int(refused):
		return "Unaccounted emergency brake"
	if not _fallback and not refused and (drawn.size() != 2 or s[SKIPPED] != 0):
		return "Expected exactly two draws and no skipped retries"
	problem = _refused(s, row) if refused else _draw(s, row)
	if not problem.is_empty():
		return problem
	_previous = s
	_report.ok()
	return ""


func _main() -> void:
	if RenderingServer.get_rendering_device() == null or OS.has_feature("headless"):
		_finish("Native RD required")
		return
	if _args.size() > 1 + int(_yield and _control) \
			or (not _three_phases and not _yield and not _args.is_empty()):
		_finish("Expected no argument, same, limited, wide, regrow, fallback, approach [control] or resize [control]")
		return
	if _three_phases:
		_metrics["c_draws"] = 0
	ProjectSettings.set_setting("rendering/gaussian_splatting/hlod/route_vram_budget_mb", _budget_mb)
	if _fallback or _limited:
		ProjectSettings.set_setting(ATLAS_LIMIT, 12)
	ProjectSettings.emit_signal("settings_changed")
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
	var initial := _asset(m_per_px, false)
	var third: GaussianSplatAsset = _asset(m_per_px, false, EXTRA_ROWS if _regrow else 0) if _three_phases else null
	var replacement := _asset(m_per_px, true)
	if _same:
		_metrics["mode"] = _args[0]
		if initial == replacement or initial == third or replacement == third:
			_finish("Expected three distinct shared assets")
			return
		_metrics["asset_ids"] = {"a": initial.get_instance_id(), "b": replacement.get_instance_id(),
				"c": third.get_instance_id()}
	_left.position.x = -CENTRE_PX * m_per_px
	_right.position.x = CENTRE_PX * m_per_px
	_left.splat_asset = initial
	_right.splat_asset = initial
	if GsRuntimeReport.has_render_thread():
		await process_frame
	root.add_child(_left)
	root.add_child(_right)
	_deadline = Time.get_ticks_msec() + 60000
	var problem := await _window("a", BEFORE)
	if _yield:
		_finish(await _larger_view(camera) if problem.is_empty() else problem)
		return
	if problem.is_empty():
		if _same:
			_left.splat_asset = replacement
		if _fallback:
			ProjectSettings.set_setting(ATLAS_LIMIT, 0)
			ProjectSettings.emit_signal("settings_changed")
		_right.splat_asset = replacement
		problem = await _window("b", REGROW_START - 1 - BEFORE if _three_phases else AFTER)
	if problem.is_empty() and _three_phases:
		_left.splat_asset = third
		_right.splat_asset = third
		problem = await _window("c", REGROW_END - REGROW_START + 1)
	if problem.is_empty():
		problem = await _drain()
	_finish(problem)


# The mandatory storage of a larger view comes before the optional atlas space.
func _larger_view(camera: Camera3D) -> String:
	var reserved: Variant = _metrics["last"]["reserved"]
	_metrics["mode"] = _args
	_metrics["reserved_before"] = reserved
	if not reserved is int or reserved != (0 if _control else 2 * COUNT):
		return "Premise: unexpected spare atlas space before the larger view"
	var view := VIEW
	var centre := CENTRE_PX
	if _approach:
		camera.position.z *= 0.5
		centre *= 2
	else:
		view = Vector2i(656, 400)
		centre = roundi(centre * float(view.y) / VIEW.y)
		root.size = view
	var gap := 0
	var steady := 0
	var reasons := {}
	while steady < YIELD_STEADY and Time.get_ticks_msec() < _deadline:
		await GsRuntimeReport.frame_drawn()
		_frame += 1
		var image := root.get_texture().get_image()
		var s := _left.get_renderer().get_render_stats()
		if image == null or image.get_size() != view:
			return "Wrong image size"
		if not s.get("hlod_route_peak_bytes") is int or s["hlod_route_peak_bytes"] > _budget_bytes or s.get("hlod_budget_g_bytes") != _budget_bytes:
			return "Frame %d: over budget or no ledger" % _frame
		var left := _patch(image, view.x / 2 - centre, view.y / 2)
		var right := _patch(image, view.x / 2 + centre, view.y / 2)
		var losses := 0
		for key in LOSSES:
			if not s.get(key) is int:
				return "Missing loss counter " + key
			losses += s[key]
		var complete: bool = left["red"] == PROBE_COUNT and right["red"] == PROBE_COUNT and s.get("hlod_active") == true
		_metrics["view_last"] = {"frame": _frame, "left": left, "right": right, "reason": s.get("hlod_reason"), "losses": losses,
				"reserved": s.get("hlod_object_tail_reserved_records"), "overlap": s.get("hlod_overlap_capacity_records"),
				"owned": s.get("hlod_route_owned_bytes"), "peak": s["hlod_route_peak_bytes"], "rebuild": s.get("hlod_last_rebuild_reason")}
		if complete:
			steady += 1
			_report.ok()
			continue
		if steady > 0:
			return "Frame %d: a complete view was lost again" % _frame
		gap += 1
		var key := str(s.get("hlod_reason"))
		reasons[key] = reasons.get(key, 0) + 1
		_metrics["gap_frames"] = gap
		_metrics["gap_reasons"] = reasons
		if gap > YIELD_FRAMES:
			return "Both objects did not draw again within %d frames" % YIELD_FRAMES
	return "" if steady >= YIELD_STEADY else "Timed out"


func _window(phase: String, minimum: int) -> String:
	_phase = phase
	_prior = _metrics.get("last", {})
	_earlier_refusals = _refusals.size()
	_backoff_seen = false
	var start := _frame
	var first_read := {}
	while Time.get_ticks_msec() < _deadline:
		await GsRuntimeReport.frame_drawn()
		_frame += 1
		var problem := _observe(_frame)
		if not problem.is_empty():
			return "Frame %d: %s" % [_frame, problem]
		if not _metrics.has(phase + "_first"):
			continue
		var first: Dictionary = _metrics[phase + "_first"]
		# A read already in flight can refer to the preceding asset. Demand
		# a positive records delta after that first completion as well.
		if first_read.is_empty() and _previous[READS] > first["readbacks"]:
			first_read = {"frame": _frame, "readbacks": _previous[READS], "records": _previous[RECORDS]}
			_metrics[phase + "_first_read"] = first_read
		if _frame - start < minimum or first_read.is_empty() or _previous[READS] <= first_read["readbacks"] \
				or _previous[RECORDS] <= first_read["records"] or _previous["hlod_route_retiring_bytes"] != 0:
			continue
		if Time.get_ticks_msec() >= _deadline:
			break
		# CPU draw counts cannot prove the extra rows reached the GPU.
		# C repeats 60 of 256 rows at identical positions. Require at least
		# 20% more tile records per fresh sample than A after the first read.
		var samples: int = _previous[READS] - first_read["readbacks"]
		var records: int = _previous[RECORDS] - first_read["records"]
		var per_sample := float(records) / samples
		_metrics[phase + "_records_per_sample"] = per_sample
		if phase == "c" and _regrow and per_sample < 1.20 * _metrics["a_records_per_sample"]:
			return "Missing GPU overlap growth for the larger object"
		var refused := _refusals.size() - _earlier_refusals
		if _metrics[phase + "_draws"] + refused != _frame - start:
			return "Incomplete draw window in " + phase
		_metrics[phase + "_last"] = _metrics["last"]
		_metrics[phase + "_refusals"] = refused
		_metrics[phase + "_steady_owned_bytes"] = _previous["hlod_route_owned_bytes"]
		if phase != "a":
			return _scratch_transition(_metrics["last"])
		return ""
	return "Timed out waiting for checked draws, fresh overlap records and retirement in " + phase


func _scratch_transition(last: Dictionary) -> String:
	# Both endpoints have zero retiring bytes. The monotonic free counter
	# still sees releases that completed between observations.
	var delta: int = last["live_scratch"] - _prior["live_scratch"]
	var expired: int = last["freed_scratch"] - _prior["freed_scratch"]
	var retiring_peak := 0
	for i in range(_earlier_refusals, _refusals.size()):
		var pending := _refusals[i]
		retiring_peak = maxi(retiring_peak, pending["retiring_scratch"])
		var released: int = pending["freed_scratch"] - _prior["freed_scratch"]
		if released < maxi(pending["retiring_scratch"], _prior["live_scratch"] - pending["live_scratch"]):
			return "Unaccounted scratch retirement"
	_metrics[_phase + "_scratch"] = {"live_delta": delta, "expired_bytes": expired,
			"retiring_peak_during_refusal": retiring_peak}
	if expired < maxi(-delta, retiring_peak):
		return "Missing evidence for released scratch"
	return ""


func _drain() -> String:
	# One sticky readback can already be in flight. Two more completions
	# cover the final measured draw. Keep checking both fields until then.
	var final_phase := "c" if _three_phases else "b"
	if _phase != final_phase or not _metrics.has(final_phase + "_last"):
		return "Incomplete replacement sequence"
	var last: Dictionary = _metrics[final_phase + "_last"]
	var first_read := {}
	_draining = true
	while Time.get_ticks_msec() < _deadline:
		await GsRuntimeReport.frame_drawn()
		_frame += 1
		var problem := _observe(_frame)
		if not problem.is_empty():
			return "Frame %d: %s" % [_frame, problem]
		if not _fallback:
			if first_read.is_empty() and _previous[READS] > last["readbacks"]:
				first_read = _metrics["last"]
				_metrics["first_drain_read"] = first_read
			if first_read.is_empty() or _previous[READS] <= first_read["readbacks"] or _previous[RECORDS] <= first_read["records"]:
				continue
		if _previous[READS] >= last["readbacks"] + 2 and _previous[RECORDS] > last["records"] \
				and _previous["hlod_route_retiring_bytes"] == 0 and Time.get_ticks_msec() < _deadline:
			return ""
	return "Timed out waiting for final overlap readbacks"
