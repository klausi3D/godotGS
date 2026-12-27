extends "res://scripts/qa_test_base.gd"
## A paged world as a game shows it, compared with a committed picture.
##
## The world is made here: a floor, two patterned balls in front of the camera, two rows of columns, and a coloured wall
## 110 m away. It is baked, saved as a paged package and loaded from there, so every splat in the picture was read from the
## disk while the scene ran. The camera flies towards it from far away and stops. At the end the near part is drawn from
## the original splats and the wall from simplified ones. When nothing is loading any more, the picture is compared with
## REFERENCE_NAME by the similarity score of the other QA scenes, with the same threshold.
##
## The camera only moves forward and never turns. Whatever it sees at the end was never closer before, so the detail at
## the end does not depend on when a page arrived.
##
## No reference, or a picture that differs: the scene fails and saves what it saw as <reference>.actual.png beside the
## reference. The CI uploads that file. tests/visual_baselines/README.md says how a reference is made.

const REFERENCE_NAME := "qa_stream_paged_world_1920x1080.png"
## Relative to the project: tests/visual_baselines.
const REFERENCE_DIR := "../../../visual_baselines"
## So far away that only simplified nodes are loaded before the flight.
const CAMERA_FROM := Vector3(0.0, 1.9, 150.0)
const CAMERA_TO := Vector3(0.0, 1.9, 1.5)
## Coarser than the default, so that this small world has two levels of detail in one picture.
const DETAIL_TAU_PX := 4.0
const FLIGHT_FRAMES := 90
## An unchanged cut for this long: longer than a level cross-fade (16 frames).
const SETTLE_FRAMES := 30
## For each of the two waits, by the clock.
const WAIT_MSEC := 20_000
const SH_C0 := 0.28209479177387814

enum Step { FIRST_PICTURE, FLIGHT, SETTLE }

var _world_node: GaussianSplatWorld3D
var _camera: Camera3D
var _package := ""
var _step := Step.FIRST_PICTURE
var _step_deadline := 0
var _flight_frame := 0
var _steady := 0
var _cut := Vector2i(-1, -1)
var _reads_before_flight := 0
var _finished := false

var _positions := PackedVector3Array()
var _scales := PackedVector3Array()
var _colors := PackedFloat32Array()


func _ready() -> void:
	test_name = "Paged World Picture"
	test_duration = 60.0
	warmup_frames = 10
	scores_similarity = true
	_world_node = get_node("World")
	_camera = get_node("Camera3D")
	_camera.position = CAMERA_FROM
	super._ready()


## Centres on a 1/256 m grid: save_hlod_paged() needs centres that survive float reconstruction exactly (#1314).
func _splat(at: Vector3, size: Vector3, color: Color) -> void:
	_positions.append((at * 256.0).round() / 256.0)
	_scales.append(size)
	for channel in [color.r, color.g, color.b]:
		_colors.append((channel - 0.5) / SH_C0)


func _ball(center: Vector3, radius: float, count: int, hue: float) -> void:
	for i in count:
		var h := 1.0 - (2.0 * i + 1.0) / count
		var a := fmod(i * PI * (3.0 - sqrt(5.0)), TAU)
		var ring := int((1.0 - h) * 4.0)
		var patch := (int(a / TAU * 12.0) + ring) % 2
		var q := sqrt(1.0 - h * h)
		_splat(center + radius * Vector3(q * cos(a), h, q * sin(a)), Vector3.ONE * radius * 0.03,
				Color.from_hsv(hue + 0.05 * ring, 0.85, 0.9) if patch == 0 else Color(0.93, 0.9, 0.82))


func _build_world() -> GaussianSplatWorld:
	for row in range(560):
		for column in range(80):
			var at := Vector3(-8.0 + 0.2 * (column + 0.5), 0.0, 2.0 - 0.2 * (row + 0.5))
			var light := (int(floor(at.x / 2.0)) + int(floor(at.z / 2.0))) % 2 == 0
			_splat(at, Vector3(0.17, 0.02, 0.17), Color(0.62, 0.6, 0.55) if light else Color(0.2, 0.27, 0.24))
	_ball(Vector3(-1.5, 1.0, -5.0), 1.0, 14000, 0.0)
	_ball(Vector3(1.5, 1.0, -5.0), 1.0, 14000, 0.55)
	for i in range(6):
		var foot := Vector3(-4.0 if i % 2 == 0 else 4.0, 0.0, -12.0 - 14.0 * floorf(i / 2.0))
		for k in range(4000):
			var a := fmod(k * PI * (3.0 - sqrt(5.0)), TAU)
			var y := 4.0 * (k + 0.5) / 4000.0
			_splat(foot + Vector3(0.45 * cos(a), y, 0.45 * sin(a)), Vector3.ONE * 0.04,
					Color.from_hsv(0.12 + 0.1 * i, 0.7, 0.85) if int(y * 2.0) % 2 == 0 else Color(0.25, 0.25, 0.3))
	for row in range(125):
		for column in range(350):
			var at := Vector3(-21.0 + 0.12 * (column + 0.5), 0.12 * (row + 0.5), -110.0)
			var tile := Vector2i(int((at.x + 21.0) / 3.5), int(at.y / 3.0))
			_splat(at, Vector3(0.08, 0.08, 0.02), Color.from_hsv(fmod(0.13 * tile.x + 0.29 * tile.y, 1.0), 0.8, 0.9))

	var count := _positions.size()
	var rotations: Array[Quaternion] = []
	rotations.resize(count)
	rotations.fill(Quaternion())
	var opacities := PackedFloat32Array()
	opacities.resize(count)
	opacities.fill(0.98)
	var data := GaussianData.new()
	data.resize(count)
	data.set_positions(_positions)
	data.set_scales(_scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(_colors)
	var source := GaussianSplatWorld.new()
	source.gaussian_data = data
	if source.bake_hlod() != OK:
		return null
	_package = "user://qa_stream_paged_world_%d.gsplatworld" % OS.get_process_id()
	if source.save_hlod_paged(_package) != OK:
		return null
	return ResourceLoader.load(_package, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatWorld


func _on_test_start() -> void:
	if OS.has_feature("headless") or DisplayServer.get_name() == "headless":
		result_metrics["skipped"] = true
		_finish(true, SKIP_MARKER + " Requires non-headless viewport.")
		return
	var world := _build_world()
	if world == null or not world.has_hlod_paged_source() or world.has_resident_gaussian_data():
		_finish(false, "the world could not be baked, saved and loaded as a paged package")
		return
	result_metrics["source_splat_count"] = _positions.size()
	_world_node.world = world
	_world_node.set_hlod_tau_px(DETAIL_TAU_PX)
	_world_node.apply_world()
	_enter(Step.FIRST_PICTURE)


func _enter(step: Step) -> void:
	_step = step
	_step_deadline = Time.get_ticks_msec() + WAIT_MSEC
	_steady = 0
	_cut = Vector2i(-1, -1)


func _on_test_frame(_delta: float) -> void:
	if _finished:
		return
	if _out_of_time():
		_finish(false, _out_of_time_message())
		return
	if _step == Step.FLIGHT:
		_flight_frame += 1
		_camera.position = CAMERA_FROM.lerp(CAMERA_TO, float(_flight_frame) / FLIGHT_FRAMES)
		if _flight_frame == FLIGHT_FRAMES:
			_enter(Step.SETTLE)
		return
	var renderer := _world_node.get_renderer()
	var stats: Dictionary = renderer.get_render_stats() if renderer != null else {}
	# The deadline comes first: a world that comes to rest too late has failed.
	if Time.get_ticks_msec() >= _step_deadline:
		_finish(false, "%s: the world did not come to rest in %d ms (active %s, reason '%s', loading %s, wanted %s, pages %s of %s)" % [
			"before the flight" if _step == Step.FIRST_PICTURE else "after the flight", WAIT_MSEC,
			stats.get("hlod_active", "?"), stats.get("hlod_reason", "?"), stats.get("hlod_stream_loading_nodes", "?"),
			stats.get("hlod_stream_desired_nodes", "?"), stats.get("hlod_stream_pages_resident", "?"),
			stats.get("hlod_stream_pages_capacity", "?")])
		return
	if not _settled(stats):
		return
	if _step == Step.FIRST_PICTURE:
		_reads_before_flight = int(stats["hlod_stream_payload_reads_total"])
		_enter(Step.FLIGHT)
		return
	_judge(stats)


## The base class checks test_duration only after a frame, so a frame that ends the test has to check it itself.
func _out_of_time() -> bool:
	return Time.get_ticks_msec() / 1000.0 - start_time >= test_duration


func _out_of_time_message() -> String:
	return "no picture was judged within %.0f s" % test_duration


## Nothing is loading or wanted, and the cut has not changed for SETTLE_FRAMES frames.
func _settled(stats: Dictionary) -> bool:
	var cut := Vector2i(int(stats.get("hlod_selected_nodes", 0)), int(stats.get("hlod_selected_splats", 0)))
	var idle := bool(stats.get("hlod_active", false)) and cut.y > 0 \
			and int(stats.get("hlod_stream_loading_nodes", -1)) == 0 and int(stats.get("hlod_stream_desired_nodes", -1)) == 0
	_steady = _steady + 1 if idle and cut == _cut else 0
	_cut = cut
	return _steady >= SETTLE_FRAMES


func _judge(stats: Dictionary) -> void:
	var reads := int(stats["hlod_stream_payload_reads_total"]) - _reads_before_flight
	var paged := bool(stats.get("hlod_streaming", false)) and bool(stats.get("hlod_stream_paged", false))
	result_metrics["reads_during_flight"] = reads
	result_metrics["selected_splats"] = _cut.y
	result_metrics["selected_parents"] = int(stats.get("hlod_selected_parents", -1))
	result_metrics["streamed_from_package"] = paged

	var image := capture_viewport()
	var blank := describe_blank_capture(image, "the picture")
	if not blank.is_empty():
		_finish(false, blank)
		return
	image.convert(Image.FORMAT_RGB8)
	var path := ProjectSettings.globalize_path("res://").path_join(REFERENCE_DIR).simplify_path().path_join(REFERENCE_NAME)
	var actual := path.get_basename() + ".actual.png"
	if FileAccess.file_exists(actual):
		DirAccess.remove_absolute(actual)

	var problem := ""
	if not paged:
		problem = "the world is not streamed from its package"
	elif reads <= 0:
		problem = "nothing was read during the flight, so the picture does not prove that detail follows the camera"
	elif int(result_metrics["selected_parents"]) <= 0:
		problem = "the far part is not drawn from simplified nodes, so the picture shows one level of detail only"
	elif not FileAccess.file_exists(path):
		problem = "there is no reference picture %s" % path
	else:
		problem = _compare(Image.load_from_file(path), image)
	if problem.is_empty() and _out_of_time():
		problem = _out_of_time_message()
	if problem.is_empty():
		_finish(true, "SSIM %.4f to the reference (threshold %.4f), %d reads during the flight" % [
			result_metrics["ssim_min"], SSIM_MIN_SIMILARITY, reads])
		return
	var saved := image.save_png(actual)
	_finish(false, "%s; %s" % [problem, "the picture is %s" % actual if saved == OK else "the picture could not be saved (error %d)" % saved])


## "" when the picture matches the reference, otherwise what is wrong.
func _compare(reference: Image, image: Image) -> String:
	var unscorable := describe_unscorable_pair(reference, image, "the reference", "the picture")
	if not unscorable.is_empty():
		return unscorable
	var ssim := calculate_ssim(reference, image)
	if is_nan(ssim):
		return describe_capture_failure(reference, image, "the reference", "the picture")
	result_metrics["ssim_min"] = ssim
	result_metrics["ssim_threshold"] = SSIM_MIN_SIMILARITY
	return "" if ssim >= SSIM_MIN_SIMILARITY else "SSIM %.4f to the reference is below %.4f" % [ssim, SSIM_MIN_SIMILARITY]


func _finish(passed: bool, message: String) -> void:
	if _finished:
		return
	_finished = true
	_test_result = passed
	_test_message = message
	_finish_test()


## The base class also calls this when test_duration is over. A picture that was never judged is a failure.
func _on_test_complete() -> void:
	if not _finished:
		_finished = true
		_test_result = false
		_test_message = _out_of_time_message()
	_world_node.clear_world()
	_world_node.world = null


func _exit_tree() -> void:
	if not _package.is_empty():
		DirAccess.remove_absolute(ProjectSettings.globalize_path(_package))
