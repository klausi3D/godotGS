extends SceneTree

## Paged-world export probe (#1632).
##
## Runs INSIDE an exported game, launched by `tests/runtime/run_export_smoke.py --paged-world`:
##
##     <exported> <non-headless mode args> --script res://tests/export_paged_world_probe.gd -- --expect=<stream|refusal>
##
## The exported directory holds only the game binary and its PCK (the runner checks that), so the
## V4 paged world below can only come from the pack.
##
## --expect=stream (default): the world must load as a paged world, take the HLOD route
## (hlod_reason == "active"), put visible splats on screen, and -- the part that tells streaming
## from a start image -- complete at least one successful page read AFTER the camera moved from a
## settled first view to a second view. Settled means: the route is active and lit, and the
## successful-read counter (hlod_stream_payload_reads_total) has not moved for a number of frames.
## Both views stand close to the ground at opposite corners and look outwards, so each needs leaves
## the other's frustum excludes: the second view's leaves can only arrive by new reads.
## Once a new read is observed, require five consecutive fresh, active and lit main views.
## No read may fail (hlod_stream_payload_read_failures_total stays 0).
##
## --expect=refusal: the world is stored encrypted in the PCK, which the paged reader refuses
## (v4_encrypted_pack_unsupported). The load must return null. The runner checks the refusal reason
## in the game's error output; a world that loads here was read through a whole-file decrypt, which
## is the silent full load the refusal exists to prevent, and fails.
##
## Local real-scan runs (never in CI) pass `--world=<res path>` and `--camera=bounds`: the camera
## poses are then derived from the world's bounds (both from the
## centre, looking along -X and then +X) instead of the synthetic ground plane's fixed poses.
##
## Every GS type is reached through ClassDB by name, as in export_smoke_probe.gd, so a stock
## template reports the module as missing instead of failing to parse.
##
## Deadlines are wall clock (tests/AGENTS.md); evidence seen by a frame that ended past a deadline
## does not count.

const FAIL_MARKER := "[EXPORT_SMOKE_FAIL]"
const METRICS_MARKER := "[EXPORT_SMOKE_METRICS]"

const WORLD_PATH := "res://tests/fixtures/export_paged_world.gsplatworld"
const REQUIRED_CLASSES: Array[String] = ["GaussianSplatWorld3D", "GaussianSplatWorld"]
const INDIRECT_SH_SCALE_SETTING := "rendering/gaussian_splatting/lighting/indirect_sh_scale"

const FIRST_DEADLINE_SEC := 90.0
const SECOND_DEADLINE_SEC := 90.0
# The first view counts as settled once the read counter has stayed put this long, while active+lit.
const SETTLE_FRAMES := 30
const MIN_SECOND_LIT_FRAMES := 5
const MIN_LIT_SAMPLES := 16
const SAMPLE_STRIDE := 4
const LIT_LUMA := 0.03

const FIRST_POSITION := Vector3(-80.0, 1.5, -80.0)
const FIRST_TARGET := Vector3(-90.0, 0.0, -90.0)
const SECOND_POSITION := Vector3(80.0, 1.5, 80.0)
const SECOND_TARGET := Vector3(90.0, 0.0, 90.0)

const EXIT_OK := 0
const EXIT_GENERIC_FAILURE := 1
const EXIT_MODULE_MISSING := 2
const EXIT_NO_RENDERING_DEVICE := 3

var scene_root: Node3D
var world_node: Node3D
var camera: Camera3D
var renderer = null
var expect := "stream"
var world_path := WORLD_PATH
var camera_mode := "fixed"

var metrics: Dictionary = {
	"probe": "export_paged_world",
	"world_path": WORLD_PATH,
	"expect": "",
	"display_server": "",
	"rendering_device_available": false,
	"missing_classes": [],
	"world_loaded": false,
	"world_paged": false,
	"world_resident_payload": false,
	"hlod_reason": "",
	"hlod_reason_seen_active": false,
	"first_settled": false,
	"first_main_view": -1,
	"first_frames": 0,
	"first_reads": -1,
	"first_lit_samples": 0,
	"second_frames": 0,
	"second_reads": -1,
	"reads_after_move": -1,
	"read_failures": -1,
	"second_lit_frames": 0,
	"second_lit_run": [],
	"second_lit_samples_max": 0,
	"second_drawn_nodes_max": 0,
	"status": "",
	"reason": "",
}


func _init() -> void:
	call_deferred("_run")


func _emit(status: String, reason: String) -> void:
	metrics["status"] = status
	metrics["reason"] = reason
	print("%s %s" % [METRICS_MARKER, JSON.stringify(metrics)])


func _fail(reason: String, code: int = EXIT_GENERIC_FAILURE) -> void:
	push_error("%s %s" % [FAIL_MARKER, reason])
	print("%s %s" % [FAIL_MARKER, reason])
	_emit("failed", reason)
	_cleanup()
	quit(code)


func _pass(status: String, reason: String) -> void:
	_emit(status, reason)
	_cleanup()
	quit(EXIT_OK)


func _cleanup() -> void:
	if scene_root != null:
		scene_root.queue_free()
	scene_root = null
	world_node = null
	camera = null
	renderer = null


func _run() -> void:
	for arg in OS.get_cmdline_user_args():
		if str(arg).begins_with("--expect="):
			expect = str(arg).substr("--expect=".length())
		elif str(arg).begins_with("--world="):
			world_path = str(arg).substr("--world=".length())
		elif str(arg).begins_with("--camera="):
			camera_mode = str(arg).substr("--camera=".length())
	metrics["expect"] = expect
	metrics["world_path"] = world_path
	metrics["camera_mode"] = camera_mode
	if expect != "stream" and expect != "refusal":
		_fail("Unknown --expect=%s (stream or refusal)." % expect)
		return
	metrics["display_server"] = DisplayServer.get_name()

	var missing: Array[String] = []
	for gs_class in REQUIRED_CLASSES:
		if not ClassDB.class_exists(gs_class):
			missing.append(gs_class)
	metrics["missing_classes"] = missing
	if not missing.is_empty():
		_fail("gaussian_splatting module missing from export template (absent classes: %s)." % ", ".join(missing), EXIT_MODULE_MISSING)
		return
	if DisplayServer.get_name() == "headless" or OS.has_feature("headless"):
		_fail("Paged-world probe ran on the headless display server; render assertions would be vacuous.", EXIT_NO_RENDERING_DEVICE)
		return
	metrics["rendering_device_available"] = RenderingServer.get_rendering_device() != null
	if not bool(metrics["rendering_device_available"]):
		_fail("No RenderingDevice in the exported binary; render assertions would be vacuous.", EXIT_NO_RENDERING_DEVICE)
		return

	var world = load(world_path)
	metrics["world_loaded"] = world != null
	if expect == "refusal":
		if world != null:
			metrics["world_paged"] = world.has_method("has_hlod_paged_source") and bool(world.has_hlod_paged_source())
			_fail("The paged world loaded from an encrypted PCK entry. Its reader would decrypt the whole file on every open (a silent full load); it must be refused.")
			return
		# The refusal reason itself is in the error output; the runner requires it there.
		_pass("refused", "The paged world in the encrypted PCK entry was refused at load.")
		return

	if world == null:
		_fail("Could not load %s from the exported pack (refused, missing from the PCK, or not imported before export)." % world_path)
		return
	metrics["world_paged"] = bool(world.has_hlod_paged_source())
	metrics["world_resident_payload"] = bool(world.has_resident_gaussian_data())
	if not bool(metrics["world_paged"]) or bool(metrics["world_resident_payload"]):
		_fail("%s did not load as a paged world without a resident payload (paged=%s resident=%s)." % [
			world_path, metrics["world_paged"], metrics["world_resident_payload"]])
		return

	# The test project pins this to 0.0; with no light, splats would be black on black (#992).
	ProjectSettings.set_setting(INDIRECT_SH_SCALE_SETTING, 1.0)
	RenderingServer.set_default_clear_color(Color.BLACK)
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED

	scene_root = Node3D.new()
	get_root().add_child(scene_root)
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	scene_root.add_child(world_environment)
	camera = Camera3D.new()
	camera.fov = 70.0
	camera.near = 0.1
	camera.far = 1000.0
	scene_root.add_child(camera)
	var first_position := FIRST_POSITION
	var first_target := FIRST_TARGET
	var second_position := SECOND_POSITION
	var second_target := SECOND_TARGET
	if camera_mode == "bounds":
		var bounds: AABB = world.get_bounds()
		var centre := bounds.get_center()
		var radius := bounds.size.length() * 0.5
		first_position = centre
		first_target = centre - Vector3(1.0, 0.0, 0.0)
		second_position = centre
		second_target = centre + Vector3(1.0, 0.0, 0.0)
		camera.far = maxf(camera.far, radius * 4.0)
		metrics["world_bounds"] = [bounds.position.x, bounds.position.y, bounds.position.z, bounds.size.x, bounds.size.y, bounds.size.z]
	elif camera_mode != "fixed":
		_fail("Unknown --camera=%s (fixed or bounds)." % camera_mode)
		return
	camera.position = first_position
	camera.look_at(first_target, Vector3.UP)
	camera.make_current()
	world_node = ClassDB.instantiate("GaussianSplatWorld3D")
	if world_node == null:
		_fail("ClassDB.instantiate(\"GaussianSplatWorld3D\") returned null in the exported binary.", EXIT_MODULE_MISSING)
		return
	world_node.set("world", world)
	scene_root.add_child(world_node)

	# Phase 1: the first view settles (active, lit, read counter idle).
	var started := Time.get_ticks_msec()
	var idle := 0
	var last_reads := -1
	var last_view := 0
	while true:
		await _frame_drawn()
		if _past(started, FIRST_DEADLINE_SEC):
			break
		if renderer == null and world_node.has_method("get_renderer"):
			renderer = world_node.get_renderer()
		if renderer == null:
			continue
		metrics["first_frames"] = int(metrics["first_frames"]) + 1
		var row := _sample()
		if not _row_ok(row):
			return
		var lit := int(row["lit"])
		if _lit_view(row, last_view) and int(row["reads"]) == last_reads:
			idle += 1
		else:
			idle = 0
		last_view = maxi(last_view, int(row["main_view"]))
		last_reads = int(row["reads"])
		metrics["first_lit_samples"] = lit
		if idle >= SETTLE_FRAMES and not _past(started, FIRST_DEADLINE_SEC):
			metrics["first_settled"] = true
			metrics["first_main_view"] = last_view
			metrics["first_reads"] = last_reads
			break
	if not bool(metrics["first_settled"]):
		_fail("The first view never settled within %.0fs (hlod_reason=%s, lit samples=%d, reads=%d)." % [
			FIRST_DEADLINE_SEC, metrics["hlod_reason"], int(metrics["first_lit_samples"]), last_reads])
		return

	# Phase 2: move to the opposite corner; new leaves must arrive by successful page reads.
	camera.position = second_position
	camera.look_at(second_target, Vector3.UP)
	started = Time.get_ticks_msec()
	var lit_run: Array = metrics["second_lit_run"]
	while true:
		await _frame_drawn()
		if _past(started, SECOND_DEADLINE_SEC):
			break
		metrics["second_frames"] = int(metrics["second_frames"]) + 1
		var row := _sample()
		if not _row_ok(row):
			return
		metrics["second_reads"] = int(row["reads"])
		metrics["reads_after_move"] = int(row["reads"]) - int(metrics["first_reads"])
		metrics["second_lit_samples_max"] = maxi(int(metrics["second_lit_samples_max"]), int(row["lit"]))
		metrics["second_drawn_nodes_max"] = maxi(int(metrics["second_drawn_nodes_max"]), int(row["drawn"]))
		# A bright fallback before the first new read is not evidence for the
		# streamed view. A dark frame or a telemetry gap breaks the streak.
		if int(row["main_view"]) != last_view + 1:
			lit_run.clear()
		if _lit_view(row, last_view) and int(metrics["reads_after_move"]) > 0:
			lit_run.append({"frame": metrics["second_frames"], "main_view": row["main_view"],
					"drawn": row["drawn"], "reads": row["reads"], "lit": row["lit"]})
		else:
			lit_run.clear()
		last_view = maxi(last_view, int(row["main_view"]))
		metrics["second_lit_frames"] = lit_run.size()
		if _past(started, SECOND_DEADLINE_SEC):
			break
		if lit_run.size() >= MIN_SECOND_LIT_FRAMES:
			_pass("passed", "The PCK-shipped paged world streamed: %d successful page reads after the camera move, hlod_reason=active, %d lit samples." % [
				int(metrics["reads_after_move"]), int(metrics["second_lit_samples_max"])])
			return
	_fail("After the camera move: reads_after_move=%d, lit frames=%d (need >0 and >=%d), hlod_reason=%s, within %.0fs." % [
		int(metrics["reads_after_move"]), lit_run.size(), MIN_SECOND_LIT_FRAMES, metrics["hlod_reason"], SECOND_DEADLINE_SEC])


# Same boundary as GsRuntimeReport.frame_drawn(). The exported PCK cannot
# preload the runtime harness outside its project.
func _frame_drawn() -> Signal:
	return RenderingServer.frame_post_draw if RenderingServer.is_on_render_thread() else process_frame


func _lit_view(row: Dictionary, previous_view: int) -> bool:
	return (bool(row["has_fields"]) and bool(row["active"]) and bool(row["paged"])
			and int(row["main_view"]) > previous_view and int(row["drawn"]) > 0
			and int(row["lit"]) >= MIN_LIT_SAMPLES)


func _past(started_ms: int, budget_sec: float) -> bool:
	return Time.get_ticks_msec() - started_ms >= int(budget_sec * 1000.0)


func _sample() -> Dictionary:
	var stats: Dictionary = renderer.get_render_stats() if renderer.has_method("get_render_stats") else {}
	var reason := str(stats.get("hlod_reason", ""))
	metrics["hlod_reason"] = reason
	if reason == "active":
		metrics["hlod_reason_seen_active"] = true
	var failures := int(stats.get("hlod_stream_payload_read_failures_total", -1))
	metrics["read_failures"] = failures
	return {
		"has_fields": stats.has("hlod_stream_payload_reads_total") and stats.has("hlod_stream_payload_read_failures_total"),
		"active": reason == "active" and bool(stats.get("hlod_active", false)),
		"paged": bool(stats.get("hlod_stream_paged", false)),
		"reads": int(stats.get("hlod_stream_payload_reads_total", -1)),
		"failures": failures,
		"main_view": int(stats.get("main_view_frame_count", -1)),
		"drawn": int(stats.get("hlod_stream_drawn_nodes", -1)),
		"lit": _lit_samples(),
	}


# A failed read is never tolerated. A frame without BOTH read counters is not failed here, but it never counts: the
# settle and the pass both require has_fields, so missing telemetry cannot stand in for zero failures.
func _row_ok(row: Dictionary) -> bool:
	if not bool(row["has_fields"]):
		return true
	if int(row["failures"]) != 0:
		_fail("A page read failed in the exported game (hlod_stream_payload_read_failures_total=%d)." % int(row["failures"]))
		return false
	if not bool(row["paged"]) and bool(row["active"]):
		_fail("The HLOD route is active but does not report a paged source (hlod_stream_paged=false).")
		return false
	return true


func _lit_samples() -> int:
	var texture := get_root().get_texture()
	if texture == null:
		return 0
	var image: Image = texture.get_image()
	if image == null or image.is_empty():
		return 0
	image.convert(Image.FORMAT_RGBA8)
	var lit := 0
	for y in range(0, image.get_height(), SAMPLE_STRIDE):
		for x in range(0, image.get_width(), SAMPLE_STRIDE):
			var c := image.get_pixel(x, y)
			if 0.299 * c.r + 0.587 * c.g + 0.114 * c.b > LIT_LUMA:
				lit += 1
	return lit
