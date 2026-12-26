extends SceneTree

# Runtime corridor-return gate for the large-world proof ladder: a paged V4 world on the HLOD route, larger than its pool.
# A camera walks from one end of a corridor to the other and back. Every frame after the first drawn one shows the world, the
# detail of each end arrives, the pool evicts to make room for it, and the way back reads the evicted nodes again and ends in
# the image it started from.
# A short second part loads a streamed file without an HLOD tree: no route draws it, so it must stay dark and say why.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SKIP_MARKER := GsRuntimeReport.SKIP_MARKER
const FAIL_MARKER := GsRuntimeReport.FAIL_MARKER
const METRICS_MARKER := GsRuntimeReport.METRICS_MARKER

const ASSET_PATH := "res://tests/fixtures/test_splats.ply"
const VIEW := Vector2i(320, 180)
# The corridor: a row of copies of the fixture (10,000 splats in 6 m). Each stands in the middle of an 8 m lattice cell, so it
# bakes into one leaf of ten pages. The camera sees about four of them and walks past all.
const COPIES := 14
const CELL := 8.0
const WALK_FROM := 2.0 * CELL
const WALK_TO := (COPIES - 2.0) * CELL
const WALK_FRAMES := 60
const SETTLE_FRAMES := 30 # An unchanged cut for this long: longer than a level cross-fade (16 frames).
const TIMEOUT_MSEC := 60_000
const POOL_MB := 16 # About eight copies; the corridor has fourteen.
const POOL_SETTING := "rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb"
const REFUSED_FRAMES := 60

# T3 (#891): registry name from GDS_TESTS in run_runtime_validation.py.
var _report := GsRuntimeReport.new("World Streaming Gate")

var scene_root: Node3D
var world_node: GaussianSplatWorld3D
var camera: Camera3D
var _renderer: GaussianSplatRenderer
var _world_path := ""
var _previous_settings := {}
var _deadline := 0
var _failure := ""
var _drawing := false # The world drew once; from then on every frame must show it.

var metrics: Dictionary = {
	"frames": 0,
	"dark_frames": 0,
	"pages_capacity": 0,
	"evicted_total": 0,
	"evicted_total_before_return": 0,
	"payload_reads_total": 0,
	"payload_reads_total_before_return": 0,
	"selected_splats_start": 0,
	"selected_splats_far_end": 0,
	"selected_splats_return": 0,
	"return_differing_pixels": -1, # Stays -1 unless the whole walk ran.
	"renderer_visible_splats_max": 0,
	"renderer_data_source": "",
	"status": "",
	"reason": "",
	"refused_file_lit_pixels": null, # Null until the refused file was watched (not measured, never 0).
}


func _init() -> void:
	call_deferred("_run")


func _is_headless_runtime() -> bool:
	return OS.has_feature("headless") or DisplayServer.get_name() == "headless"


func _emit_metrics(status: String, reason: String) -> void:
	metrics["status"] = status
	metrics["reason"] = reason
	print("%s %s" % [METRICS_MARKER, JSON.stringify(metrics)])


# True and counted when the condition holds; otherwise the first failure is kept.
func _check(condition: bool, reason: String) -> bool:
	if condition:
		_report.ok()
	elif _failure.is_empty():
		_failure = reason
	return condition


func _set_setting(path: String, value: Variant) -> void:
	_previous_settings[path] = ProjectSettings.get_setting(path) if ProjectSettings.has_setting(path) else null
	ProjectSettings.set_setting(path, value)


func _cleanup() -> void:
	_renderer = null
	if world_node != null:
		world_node.clear_world()
	world_node = null
	if scene_root != null:
		scene_root.queue_free()
	scene_root = null
	for path in _previous_settings:
		ProjectSettings.set_setting(path, _previous_settings[path])
	_previous_settings.clear()
	# The streamer may still hold the package open for an outstanding read; frames drain it.
	while not _world_path.is_empty():
		await RenderingServer.frame_post_draw
		if DirAccess.remove_absolute(ProjectSettings.globalize_path(_world_path)) == OK:
			_world_path = ""
		elif Time.get_ticks_msec() >= _deadline:
			push_error("%s The package could not be removed after the scene was freed" % FAIL_MARKER)
			return


# Copies of the fixture at the given places, merged by a container and exported as a world, as a user does it.
func _export_world(places: Array[Vector3], chunk_size := 0.0) -> GaussianSplatWorld:
	var asset := GaussianSplatAsset.new()
	# The runner starts this script in a small project of its own, so the fixture is found beside the script, not under res://.
	var tests_dir: String = get_script().resource_path.get_base_dir().get_base_dir()
	var fixture := tests_dir.path_join(ASSET_PATH.trim_prefix("res://tests/"))
	if not _check(asset.load_from_file(fixture) == OK, "the fixture %s could not be loaded" % fixture):
		return null
	var container := GaussianSplatContainer.new()
	container.set_merge_on_ready(false)
	if chunk_size > 0.0:
		container.set_chunk_size(chunk_size)
	scene_root.add_child(container)
	for place in places:
		var node := GaussianSplatNode3D.new()
		node.set_splat_asset(asset)
		node.position = place
		container.add_child(node)
	container.merge_children()
	var world := container.export_world_resource()
	container.queue_free()
	_check(world != null, "the container exported no world")
	return world


# The corridor, baked, saved as a V4 package and loaded again.
func _build_world() -> GaussianSplatWorld:
	var places: Array[Vector3] = []
	for i in range(COPIES):
		places.append(Vector3(i + 0.5, 0.5, 0.5) * CELL)
	var source := _export_world(places)
	if source == null:
		return null
	if not _check(source.bake_hlod() == OK and source.has_hlod_tree(), "the exported world could not be baked"):
		return null
	_world_path = "user://world_streaming_gate_%d_%d.gsplatworld" % [OS.get_process_id(), Time.get_ticks_usec()]
	if not _check(source.save_hlod_paged(_world_path) == OK, "the V4 package could not be saved"):
		return null
	var paged := ResourceLoader.load(_world_path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatWorld
	if not _check(paged != null and paged.has_hlod_paged_source() and not paged.has_resident_gaussian_data(), "the package did not load as a paged world"):
		return null
	return paged


func _look_from(x: float) -> void:
	camera.position = Vector3(x, 0.5 * CELL, 2.0 * CELL)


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


# One frame. Every frame after the first drawn one must show the world, from resident nodes only.
func _frame(label: String) -> Dictionary:
	await RenderingServer.frame_post_draw
	var stats := _renderer.get_render_stats()
	var image := get_root().get_texture().get_image()
	var lit := _lit(image)
	var drawn := bool(stats.get("hlod_active", false)) and int(stats.get("hlod_world_draw_records", 0)) > 0 and lit > 0
	metrics["frames"] += 1
	metrics["evicted_total"] = int(stats.get("hlod_stream_evicted_total", -1))
	metrics["payload_reads_total"] = int(stats.get("hlod_stream_payload_reads_total", -1))
	metrics["renderer_visible_splats_max"] = maxi(int(metrics["renderer_visible_splats_max"]), int(stats.get("visible_splats", 0)))
	metrics["renderer_data_source"] = str(stats.get("data_source", ""))
	if _drawing:
		if not drawn:
			metrics["dark_frames"] += 1
		_check(drawn, "%s: frame %d shows no world (reason %s, lit %d)" % [label, metrics["frames"], stats.get("hlod_reason", ""), lit])
		_check(bool(stats.get("hlod_streaming", false)) and bool(stats.get("hlod_stream_paged", false)),
				"%s: the world is not streamed from its package" % label)
		_check(int(stats.get("hlod_stream_nonresident_drawn", -1)) == 0, "%s: a drawn node was not resident" % label)
		_check(int(stats.get("hlod_stream_permanently_failed_nodes", -1)) == 0, "%s: a node failed to load" % label)
	_drawing = _drawing or drawn
	return {"stats": stats, "image": image, "drawn": drawn}


# Frames until the cut is leaves only, nothing is loading or wanted and nothing changed for SETTLE_FRAMES frames.
func _settle(label: String) -> Dictionary:
	var steady := 0
	var cut := Vector2i(-1, -1)
	while _failure.is_empty():
		var row: Dictionary = await _frame(label)
		var stats: Dictionary = row["stats"]
		if Time.get_ticks_msec() >= _deadline:
			_check(false, "%s: the detail did not arrive before the deadline (reason %s, parents %s, splats %s, pages %s of %s, desired %s, loading %s, stalled %s)" % [label,
					stats.get("hlod_reason", ""), stats.get("hlod_selected_parents", "?"), stats.get("hlod_selected_splats", "?"),
					stats.get("hlod_stream_pages_resident", "?"), stats.get("hlod_stream_pages_capacity", "?"), stats.get("hlod_stream_desired_nodes", "?"), stats.get("hlod_stream_loading_nodes", "?"),
					stats.get("hlod_stream_stall_frames", "?")])
			break
		var now := Vector2i(int(stats.get("hlod_selected_nodes", 0)), int(stats.get("hlod_selected_splats", 0)))
		var idle := int(stats.get("hlod_stream_loading_nodes", -1)) == 0 and int(stats.get("hlod_stream_desired_nodes", -1)) == 0 \
				and int(stats.get("hlod_selected_parents", -1)) == 0
		steady = steady + 1 if bool(row["drawn"]) and idle and now == cut else 0
		cut = now
		if steady >= SETTLE_FRAMES:
			return row
	return {}


func _walk(label: String, from: float, to: float) -> void:
	for i in range(WALK_FRAMES):
		_look_from(lerpf(from, to, float(i + 1) / WALK_FRAMES))
		await _frame(label)
		if not _failure.is_empty():
			return


func _differing_pixels(a: Image, b: Image) -> int:
	if a.get_size() != b.get_size():
		return -1
	var count := 0
	for y in range(a.get_height()):
		for x in range(a.get_width()):
			if a.get_pixel(x, y) != b.get_pixel(x, y):
				count += 1
	return count


func _new_scene() -> void:
	get_root().size = VIEW
	RenderingServer.set_default_clear_color(Color.BLACK) # A lit pixel is a splat.
	scene_root = Node3D.new()
	get_root().add_child(scene_root)
	camera = Camera3D.new()
	scene_root.add_child(camera)
	camera.make_current()


func _run_gate() -> void:
	# Without a project an editor binary opens the project manager, and its window covers the picture this gate reads.
	if not _check(FileAccess.file_exists("res://project.godot"), "no project: the project manager is on the screen"):
		return
	_new_scene()
	_look_from(WALK_FROM)
	var world := _build_world()
	if world == null:
		return
	world_node = GaussianSplatWorld3D.new()
	scene_root.add_child(world_node)
	world_node.set_world(world)
	world_node.set_hlod_tau_px(0.01) # The leaves of whatever the camera sees are wanted.
	world_node.apply_world()
	_renderer = world_node.get_renderer()
	if not _check(_renderer != null, "the world node has no renderer"):
		return

	var start: Dictionary = await _settle("start")
	if start.is_empty():
		return
	metrics["pages_capacity"] = int(start["stats"].get("hlod_stream_pages_capacity", 0))
	metrics["selected_splats_start"] = int(start["stats"].get("hlod_selected_splats", 0))
	_check(int(metrics["selected_splats_start"]) > 0, "start: no splat was selected")

	await _walk("way out", WALK_FROM, WALK_TO)
	var far: Dictionary = await _settle("far end")
	if far.is_empty():
		return
	metrics["selected_splats_far_end"] = int(far["stats"].get("hlod_selected_splats", 0))
	_check(int(metrics["evicted_total"]) > 0, "far end: nothing was evicted, so the world fits the pool and the gate proves nothing")
	metrics["evicted_total_before_return"] = metrics["evicted_total"]
	metrics["payload_reads_total_before_return"] = metrics["payload_reads_total"]

	await _walk("way back", WALK_TO, WALK_FROM)
	var back: Dictionary = await _settle("return")
	if back.is_empty():
		return
	metrics["selected_splats_return"] = int(back["stats"].get("hlod_selected_splats", 0))
	_check(int(metrics["payload_reads_total"]) > int(metrics["payload_reads_total_before_return"]), "return: the evicted detail was not read again")
	_check(int(metrics["selected_splats_return"]) == int(metrics["selected_splats_start"]), "return: the start shows %d splats, before the walk %d"
			% [metrics["selected_splats_return"], metrics["selected_splats_start"]])
	metrics["return_differing_pixels"] = _differing_pixels(start["image"], back["image"])
	_check(int(metrics["return_differing_pixels"]) == 0, "return: %d pixels differ from the start" % metrics["return_differing_pixels"])


# A streamed file without an HLOD tree: refused by name and dark in every frame, and the old chunk route is never entered.
func _run_refused_file() -> void:
	_new_scene()
	camera.position = Vector3(0.0, 4.0, 24.0)
	camera.look_at(Vector3.ZERO)
	var source := _export_world([Vector3(-4, 0, -4), Vector3(4, 0, -4), Vector3(-4, 0, 4), Vector3(4, 0, 4)], 3.0)
	if source == null:
		return
	_world_path = "user://world_streaming_gate_file_%d_%d.gsplatworld" % [OS.get_process_id(), Time.get_ticks_usec()]
	if not _check(ResourceSaver.save(source, _world_path) == OK, "refused file: the world could not be saved"):
		return
	var streamed := ResourceLoader.load(_world_path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatWorld
	if not _check(streamed != null and not streamed.has_hlod_tree() and not streamed.has_resident_gaussian_data(),
			"refused file: the saved world is not a streamed file without an HLOD tree"):
		return
	world_node = GaussianSplatWorld3D.new()
	scene_root.add_child(world_node)
	world_node.set_world(streamed)
	world_node.apply_world()
	_renderer = world_node.get_renderer()
	if not _check(_renderer != null, "refused file: the world node has no renderer"):
		return
	var lit := 0
	for frame in REFUSED_FRAMES:
		await RenderingServer.frame_post_draw
		lit = maxi(lit, _lit(get_root().get_texture().get_image()))
	var stats := _renderer.get_render_stats()
	_check(lit == 0, "refused file: %d lit pixels" % lit)
	_check(str(stats.get("hlod_reason", "")) == "hlod_file_backed_world_needs_paged_package", "refused file: reason '%s'" % stats.get("hlod_reason", ""))
	_check(int(stats.get("chunk_route_entries", -1)) == 0, "the chunk route was entered (%s)" % stats.get("chunk_route_entries", "missing"))
	metrics["refused_file_lit_pixels"] = lit


func _run() -> void:
	if _is_headless_runtime():
		var skip_reason := "World streaming gate requires non-headless execution."
		_emit_metrics("skipped", skip_reason)
		print("%s %s" % [SKIP_MARKER, skip_reason])
		quit(0)
		return
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	_set_setting(POOL_SETTING, POOL_MB)
	await _run_gate()
	await _cleanup()
	# A script error ends a function early without a failed check, so the end of the walk has to prove itself.
	_check(int(metrics["return_differing_pixels"]) == 0, "the walk out and back did not run to its end")
	if _failure.is_empty():
		await _run_refused_file()
		await _cleanup()
		_check(metrics["refused_file_lit_pixels"] != null, "the refused file was not watched to the end")
	if _failure.is_empty():
		_emit_metrics("passed", "The paged world drew in every frame of the walk and its detail returned; a streamed file without a tree is refused and dark.")
		_report.emit_pass()
		quit(0)
	else:
		_emit_metrics("failed", _failure)
		push_error("%s %s" % [FAIL_MARKER, _failure])
		quit(1)
