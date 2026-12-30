extends SceneTree

# "Load the next level": one splat world goes, another comes, and the new one must be in the image.
#
# A World3D draws one GaussianSplatWorld3D. A world that comes while another one is there waits, and is drawn when that one is
# freed, leaves the tree or is cleared. Each case shows a ball of one colour, changes the world in one way, and then looks for
# a ball of another colour in the same place, and for the old one to be gone.
#
# SceneTree emits process_frame before it frees the nodes of queue_free(), but a physics tick in the same frame frees them
# before that. So "free now, add in the next frame" adds the new world beside a living old one in frames without a tick only.
# With 30 ticks in 60 frames per second (the runner starts this script with --fixed-fps 60) every second frame has a tick,
# and both kinds of frame are cases here, with their premise checked.
#
# A world that is drawn keeps its place when it is reparented inside its World3D or gets another resource through
# clear_world(), although another one waits. And a new level that does not fit the memory budget beside the old one comes
# when the old one is gone.
#
# A level that is only hidden makes way for a visible one, and comes back when it is shown again. Two levels shown in turns in
# every frame do not change places every time.
#
# The GPU memory of a level goes with it (#1858): with each new level the buffers are as large as with the one before. Without
# that, with a separate render thread, every change left the old level's buffers behind. A node whose world was cleared keeps a
# sorter for max_splats, so that state has a fixed limit of its own. The program ends with a world still there.
#
# A node that draws a world and gets another one in memory goes on drawing the first until the second is complete (#1933). No
# frame shows a part of it, a coarse one or nothing, and the same holds for the new tree after an edit of the splats. Whatever
# the game does meanwhile with the node takes effect at once.
#
# Every case runs with a world in memory and with a paged one, which loads its first splats from a file while it is drawn.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Splat World Change"
const VIEW := Vector2i(256, 256)
const COLORS: Array[Color] = [Color(1.0, 0.0, 0.0), Color(0.0, 1.0, 0.0), Color(0.0, 0.0, 1.0)]
const RADIUS := 0.5
const TOGETHER_FRAMES := 20
const STEADY_FRAMES := 5
const WAIT_MSEC := 20_000
const TIMEOUT_MSEC := 240_000
const BUDGET_MB := 144 # Of the full level: the big world fits it alone, but not beside the objects that fit.
const BIG_WORLD := 400_000 # Splats.
const MEMORY_WORLD := 60_000 # Splats, about 13 MB of buffers that stayed behind.
const MEMORY_LIMIT_MB := 1.0
const GIVEN_BACK_MB := 10.0 # At least this much of the 13 MB must be gone without a level.
const MEMORY_ROUNDS := 5
const REPLACED_LIMIT_MB := 160.0 # Above the drawn level.
const TREELESS_WORLD := 320_000 # Splats: up to 300,000 the node builds a tree by itself, and the small sorter holds fewer.
const OBJECT_SPLATS := 100_000 # About 14 MB each.
const EXCHANGE_WORLD := 120_000 # Splats: uploaded in more than one frame.
const WHOLE_TREE_SETTING := "rendering/gaussian_splatting/lod/hlod_whole_tree_vram_budget_mb"
const PAGED_BUDGET_MB := 80 # Enough for one world from _tiles(), not for two.
const OTHER_SIZE_SIDE := 120 # A paged world so small that its draw outputs cannot serve one from _tiles().
const OTHER_SIZE_BUDGET_MB := 60 # Enough for either of the two, with one pair of outputs.
const SAMPLE_EIGHTHS := [2, 3, 4, 5, 6] # Across the inner half of each axis.
const TILES_SIDE := 300
const TILES_RADIUS := 0.8
const LOADING_FRAMES := 3 # At least: one to prepare the new world, two to upload it.
const SAME_PICTURE := 0.25 # Mean difference of two pictures, of 255.

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"world_change_status": "not_started", "frames_until_shown": {}}
var _deadline := 0
var _failed := false
var _stage: Node3D
var _camera: Camera3D
var _next_color := 0
var _paged := false
var _paths: Array[String] = []


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	if _failed:
		return
	_failed = true
	_metrics["world_change_status"] = "failed"
	_metrics["reason"] = reason
	push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	quit(1)


func _check(condition: bool, reason: String) -> bool:
	if not condition:
		_fail(reason)
		return false
	_report.ok()
	return true


# A ball of one colour at the origin, in memory or as a paged file.
func _resource(color: Color, count := 1500, tree := true, radius := RADIUS) -> GaussianSplatWorld:
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	var sh := PackedFloat32Array()
	for i in range(count):
		var h := 1.0 - (2.0 * i + 1.0) / count
		var a := i * PI * (3.0 - sqrt(5.0))
		var q := sqrt(1.0 - h * h)
		# On a 1/256 m grid: save_hlod_paged() needs centres that survive float reconstruction exactly (#1314).
		positions.append((Vector3(q * cos(a), h, q * sin(a)) * radius * 256.0).round() / 256.0)
		scales.append(Vector3.ONE * RADIUS * 0.08)
		rotations.append(Quaternion())
		opacities.append(0.98)
		for channel in [color.r, color.g, color.b]:
			sh.append(1.4 if channel > 0.5 else -1.4)
	var data := GaussianData.new()
	data.resize(count)
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(sh)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if not tree:
		return world
	if world.bake_hlod() != OK:
		return null
	if not _paged:
		return world
	var path := "user://world_change_%d_%d.gsplatworld" % [OS.get_process_id(), Time.get_ticks_usec()]
	if world.save_hlod_paged(path) != OK:
		return null
	_paths.append(path)
	return ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)


func _world(count := 1500) -> GaussianSplatWorld3D:
	_next_color = (_next_color + 1) % COLORS.size()
	var resource := _resource(COLORS[_next_color], count)
	if not _check(resource != null, "a world could not be built"):
		return null
	var node := GaussianSplatWorld3D.new()
	node.world = resource
	node.set_meta("color", _next_color)
	return node


func _add_view(parent: Node) -> Camera3D:
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color.WHITE
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	parent.add_child(world_environment)
	var camera := Camera3D.new()
	camera.position = Vector3(0.0, 0.0, 2.0)
	camera.fov = 50.0
	parent.add_child(camera)
	camera.make_current()
	return camera


# The colour in the middle of a view: an index into COLORS, or -1 for none of them.
func _seen(view: Viewport) -> int:
	return _seen_color(view.get_texture().get_image().get_pixel(VIEW.x / 2, VIEW.y / 2))


func _seen_color(c: Color) -> int:
	for i in range(3):
		if c[i] > 0.3 and c[i] > 2.0 * maxf(c[(i + 1) % 3], c[(i + 2) % 3]):
			return i
	return -1


# Waits until `node` is in the image and then watches it for a few frames.
func _shown(label: String, node: GaussianSplatWorld3D, view: Viewport = null) -> bool:
	var color: int = node.get_meta("color")
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	var frames := 0
	var steady := 0
	while steady < STEADY_FRAMES:
		await GsRuntimeReport.frame_drawn()
		var seen := _seen(view if view != null else get_root())
		frames += 1
		if not _check(Time.get_ticks_msec() < limit, "%s: the new world is not in the image after %d frames; colour %d instead of %d" % [label, frames, seen, color]):
			return false
		if not _check(steady == 0 or seen == color, "%s: the new world was in the image and went away again" % label):
			return false
		steady = steady + 1 if seen == color else 0
	_metrics["frames_until_shown"][label] = frames - STEADY_FRAMES + 1
	return true


# After each frame of a wait for the world that `node` got last: it is neither refused nor late.
func _still_comes(label: String, node: GaussianSplatWorld3D, limit: int) -> bool:
	if not _check(node.get_edit_status() != GaussianSplatWorld3D.EDIT_STATUS_FAILED, "%s: the new world was refused" % label):
		return false
	return _check(Time.get_ticks_msec() < limit, "%s: the new world never came, edit status %d" % [label, node.get_edit_status()])


# Waits until the world that `node` got last is there. Until then the middle of the image is `color` (-1: empty).
func _comes(label: String, node: GaussianSplatWorld3D, color: int) -> bool:
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	while true:
		var shown := await _drawn_as_shown(node)
		if not _still_comes(label, node, limit):
			return false
		if shown:
			return true
		var seen := _seen(get_root())
		if not _check(seen == color, "%s: colour %d instead of %d while the new world is loaded" % [label, seen, color]):
			return false
	return false


func _wait_for_thread(label: String, thread: Thread) -> bool:
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	while thread.is_alive():
		await process_frame
		if not _check(Time.get_ticks_msec() < limit, "%s: the thread does not end" % label):
			return false
	thread.wait_to_finish()
	return true


# Ends in a frame whose successor has a physics tick, or has none.
func _before_frame(label: String, with_tick: bool) -> bool:
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	var ticks := Engine.get_physics_frames()
	while true:
		await process_frame
		if not _check(Time.get_ticks_msec() < limit, "%s: frames with and without a physics tick do not take turns" % label):
			return false
		var ticked := Engine.get_physics_frames() != ticks
		ticks = Engine.get_physics_frames()
		if ticked != with_tick: # They take turns.
			break
	await GsRuntimeReport.frame_drawn()
	return true


# The first world of a case, in the image.
func _first(label: String) -> GaussianSplatWorld3D:
	var old := _world()
	if old == null:
		return null
	_stage.add_child(old)
	return old if await _shown("%s, the first world" % label, old) else null


func _run_case(label: String, change: Callable) -> bool:
	var old := await _first(label)
	if old == null:
		return false
	var new_world := _world()
	if new_world == null:
		return false
	if not await change.call(label, old, new_world):
		return false
	if not await _shown(label, new_world):
		return false
	if is_instance_valid(old) and old.is_inside_tree():
		old.queue_free()
	new_world.queue_free()
	for i in range(4): # Nothing left: the next case starts from a black image.
		await GsRuntimeReport.frame_drawn()
	return _check(_seen(get_root()) == -1, "%s: a freed world is still in the image" % label)


func _same_frame(_label: String, old: Node, new_world: Node) -> bool:
	old.queue_free()
	_stage.add_child(new_world)
	return true


func _next_frame(with_tick: bool, label: String, old: Node, new_world: Node) -> bool:
	if not await _before_frame(label, with_tick):
		return false
	old.queue_free()
	await process_frame
	if not _check(is_instance_valid(old) == not with_tick, "%s: the premise is wrong, the old world is %s" % [label, "alive" if is_instance_valid(old) else "gone"]):
		return false
	_stage.add_child(new_world)
	return true


# Both are there for a while. The first one stays in the image as long as it lives.
func _together(leave: Callable, label: String, old: GaussianSplatWorld3D, new_world: GaussianSplatWorld3D) -> bool:
	_stage.add_child(new_world)
	for i in range(TOGETHER_FRAMES):
		await GsRuntimeReport.frame_drawn()
		if not _check(_seen(get_root()) == old.get_meta("color"), "%s: frame %d with both worlds: the first one is not in the image" % [label, i]):
			return false
	return await leave.call(label, old)


func _free_first(_label: String, old: Node) -> bool:
	old.queue_free()
	return true


func _clear_first(_label: String, old: GaussianSplatWorld3D) -> bool:
	old.clear_world()
	return true


# Afterwards each is in the image of its own view.
func _move_first(label: String, old: GaussianSplatWorld3D) -> bool:
	var view := SubViewport.new()
	view.own_world_3d = true
	view.size = VIEW
	view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	_stage.add_child(view)
	_add_view(view)
	old.reparent(view)
	return await _shown(label + ", the moved one", old, view)


# The first one gives up its place and takes it again in one go, twice. The waiting one must never come between.
func _first_comes_back(label: String, old: GaussianSplatWorld3D) -> bool:
	var third := (_next_color + 1) % COLORS.size() # Neither the first world's nor the waiting one's.
	var holder := Node3D.new()
	_stage.add_child(holder)
	for step in ["reparented", "another resource"]:
		if step == "reparented":
			old.reparent(holder)
		else:
			var resource := _resource(COLORS[third])
			old.clear_world()
			old.world = resource
			old.set_meta("color", third)
		# A paged resource loads its first splats in its own time. The waiting world must not come between in any frame.
		var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
		var frames := 0
		var seen := -1
		while frames < TOGETHER_FRAMES or seen != old.get_meta("color"):
			await GsRuntimeReport.frame_drawn()
			seen = _seen(get_root())
			if not _check(seen != _next_color, "%s, %s: the waiting world took the place in frame %d" % [label, step, frames]):
				return false
			if not _check(Time.get_ticks_msec() < limit, "%s, %s: the first world is not in the image after %d frames: %d" % [label, step, frames, seen]):
				return false
			frames += 1
	old.queue_free()
	return true


# Levels that were never drawn do not flicker, however often they were hidden: they take over at once. First all levels are in
# the scene and the start-up code hides them and shows one. Then the next one is added, hidden, and shown again.
func _run_startup() -> bool:
	var suffix := ", paged" if _paged else ""
	var levels: Array[GaussianSplatWorld3D] = []
	for i in range(2):
		levels.append(_world())
		if levels[i] == null:
			return false
		_stage.add_child(levels[i])
	if not await _shown("start%s: the first level" % suffix, levels[0]):
		return false
	var builds := _bundle_builds(levels[0])
	for level in levels:
		level.hide()
	levels[1].show()
	if not await _takes_over("all levels hidden, then one shown" + suffix, levels[1], builds):
		return false
	var next := _world()
	if next == null:
		return false
	builds = _bundle_builds(levels[1])
	_stage.add_child(next)
	next.hide()
	next.show()
	levels[1].hide()
	if not await _takes_over("added, hidden and shown, then the old one hidden" + suffix, next, builds):
		return false
	for level in levels + [next]:
		level.queue_free()
	for i in range(4):
		await GsRuntimeReport.frame_drawn()
	return _check(_seen(get_root()) == -1, "start%s: a freed world is still in the image" % suffix)


func _bundle_builds(node: GaussianSplatWorld3D) -> int:
	return int(node.get_renderer().get_render_stats().get("hlod_bundle_builds", -1))


# It has the place at the end of this frame: the next frames build its GPU data. While a world is held for flickering, nothing
# is built. How long its first splats take to load is another matter.
func _takes_over(label: String, node: GaussianSplatWorld3D, builds: int) -> bool:
	for i in range(3):
		await GsRuntimeReport.frame_drawn()
	var after := _bundle_builds(node)
	if not _check(builds > 0 and after > builds, "%s: it waits although no visible world is drawn, builds %d and %d" % [label, builds, after]):
		return false
	return await _shown(label, node)


# The next level is loaded hidden. Then only the visibility changes: there, back, and in the end in every frame.
func _run_switching() -> bool:
	var suffix := ", paged" if _paged else ""
	var first := await _first("switched" + suffix)
	if first == null:
		return false
	var second := _world()
	if second == null:
		return false
	second.visible = false
	_stage.add_child(second)
	for i in range(TOGETHER_FRAMES):
		await GsRuntimeReport.frame_drawn()
		if not _check(_seen(get_root()) == first.get_meta("color"), "switched%s: the hidden level disturbs the visible one in frame %d" % [suffix, i]):
			return false
	second.show()
	first.hide()
	if not await _shown("the hidden level shown, then the other hidden" + suffix, second):
		return false
	OS.delay_msec(550) # Longer than a flicker (WORLD_HOLD_MSEC of the scene director).
	second.hide()
	first.show()
	if not await _shown("back: the drawn level hidden, then the other shown" + suffix, first):
		return false

	OS.delay_msec(550)
	var renderer: GaussianSplatRenderer = first.get_renderer()
	var builds := int(renderer.get_render_stats().get("hlod_bundle_builds", -1))
	var start := Time.get_ticks_msec()
	var levels := [first, second]
	var drawn := [0, 0]
	var turn := 0
	var rebuilds := 0
	var limit := mini(_deadline, start + WAIT_MSEC)
	# At least 60 frames, and until the first splats of the level that has the place are loaded. The last turn shows the first one.
	while turn < 60 or drawn[1] == 0 or turn % 2 == 1:
		levels[turn % 2].hide()
		levels[1 - turn % 2].show()
		await GsRuntimeReport.frame_drawn()
		var seen := _seen(get_root())
		if not _check(seen in [-1, levels[1 - turn % 2].get_meta("color")], "flicker%s: a hidden level is in the image in frame %d" % [suffix, turn]):
			return false
		drawn[1 - turn % 2] += 1 if seen >= 0 else 0
		rebuilds = int(renderer.get_render_stats().get("hlod_bundle_builds", -1)) - builds
		if not _check(builds >= 0 and rebuilds <= 3, "flicker%s: %d rebuilds in %d frames" % [suffix, rebuilds, turn + 1]):
			return false
		if not _check(Time.get_ticks_msec() < limit, "flicker%s: no level is in the image after %d frames" % [suffix, turn + 1]):
			return false
		turn += 1
	_metrics["flicker" + suffix] = {"frames": turn, "builds": rebuilds, "frames_with_a_level": drawn, "msec": Time.get_ticks_msec() - start}
	# The first one stays visible in the end. It has to wait until it no longer counts as flickering, and is drawn then.
	if not _check(drawn[0] == 0 and drawn[1] > 0, "flicker%s: the premise is wrong, frames with a level: %s" % [suffix, drawn]):
		return false
	if not await _shown("after the flicker" + suffix, first):
		return false
	renderer = null
	first.queue_free()
	second.queue_free()
	for i in range(4):
		await GsRuntimeReport.frame_drawn()
	return _check(_seen(get_root()) == -1, "switched%s: a freed world is still in the image" % suffix)


func _object() -> GaussianSplatNode3D:
	var floats := PackedFloat32Array()
	floats.resize(OBJECT_SPLATS * 3)
	floats.fill(0.01)
	var rotations := PackedFloat32Array()
	rotations.resize(OBJECT_SPLATS * 4)
	rotations.fill(0.5)
	var opacities := PackedFloat32Array()
	opacities.resize(OBJECT_SPLATS)
	opacities.fill(6.0)
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(OBJECT_SPLATS)
	asset.set_positions(floats)
	asset.set_scales(floats)
	asset.set_rotations(rotations)
	asset.set_sh_dc_coefficients(floats)
	asset.set_opacity_logits(opacities)
	var node := GaussianSplatNode3D.new()
	node.splat_asset = asset
	node.position = Vector3(0.0, 0.0, 50.0) # Behind the camera: it costs memory, and is never in the image.
	return node


func _set_budget(megabytes: int) -> void:
	ProjectSettings.set_setting("rendering/gaussian_splatting/hlod/route_vram_budget_mb", megabytes)
	ProjectSettings.emit_signal("settings_changed")


# The old level's objects fill the memory budget. The new world fits alone, but not beside them, and they are still there when
# it asks for the first time. The old level is freed, or only hidden while the new one was loaded ahead.
func _run_full_level(hide: bool) -> bool:
	var label := "a full level hidden and a big one shown" if hide else "a full level freed and a big world added in one frame"
	_set_budget(BUDGET_MB)
	var big := _world(BIG_WORLD)
	if big == null:
		return false
	_stage.add_child(big)
	if not await _shown("a big world alone, before " + label, big):
		return false
	_stage.remove_child(big)
	var level := Node3D.new()
	_stage.add_child(level)
	var small := _world()
	if small == null:
		return false
	level.add_child(small)
	if not await _shown("the world of the full level, before " + label, small):
		return false
	var objects := 0
	var refusals := int(small.get_renderer().get_render_stats().get("hlod_object_admission_refusals", 0))
	while objects < 40:
		var object := _object()
		level.add_child(object)
		for i in range(6):
			await GsRuntimeReport.frame_drawn()
		if int(small.get_renderer().get_render_stats().get("hlod_object_admission_refusals", 0)) > refusals:
			object.free()
			break
		objects += 1
	for i in range(6):
		await GsRuntimeReport.frame_drawn()
	_metrics["objects_of_the_full_level"] = objects
	var before := int(small.get_renderer().get_render_stats().get("hlod_budget_admission_refusals", -1))
	var renderer: GaussianSplatRenderer = small.get_renderer()
	if hide:
		big.hide()
		_stage.add_child(big)
		await GsRuntimeReport.frame_drawn()
		level.hide()
		big.show()
		await process_frame
	else:
		level.queue_free()
		_stage.add_child(big)
	if not hide and not _check(before >= 0 and int(renderer.get_render_stats().get("hlod_budget_admission_refusals", -1)) > before, "%s: the premise is wrong, the budget took the big world beside %d objects" % [label, objects]):
		return false
	var ok := await _shown(label, big)
	if hide:
		var stats: Dictionary = renderer.get_render_stats()
		_metrics["full_level_hidden"] = {"admission": stats.get("hlod_budget_admission"), "reason": stats.get("hlod_budget_admission_reason"), "readmissions": stats.get("hlod_budget_readmissions"), "ok": ok}
	renderer = null
	if not ok:
		return false
	if is_instance_valid(level):
		level.queue_free()
	big.queue_free()
	_set_budget(0)
	await process_frame
	await process_frame
	return true


func _pack(world: GaussianSplatWorld3D) -> PackedScene:
	var level := Node3D.new()
	_add_view(level)
	level.add_child(world)
	for child in level.get_children():
		child.owner = level
	var packed := PackedScene.new()
	var packed_ok := packed.pack(level) == OK
	level.free()
	return packed if packed_ok else null


# Control: Godot frees the old scene before it adds the new one.
func _run_scene_change() -> bool:
	var label := "change_scene_to_packed" + (", paged" if _paged else "")
	_stage.visible = false
	_stage.get_child(0).queue_free() # Its environment; each level brings its own.
	for round in range(2):
		var world := _world()
		if world == null:
			return false
		var color: int = world.get_meta("color")
		var level := _pack(world)
		if not _check(level != null and change_scene_to_packed(level) == OK, "%s: the level could not be changed" % label):
			return false
		var probe := GaussianSplatWorld3D.new()
		probe.set_meta("color", color)
		var ok := await _shown(label, probe)
		probe.free()
		if not ok:
			return false
	current_scene.queue_free()
	await process_frame
	await process_frame
	return true


func _buffers_mb() -> float:
	return RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_BUFFER_MEM_USED) / 1048576.0


# A level is freed, cleared, cleared by a thread, or replaced on the same node, and the next one comes.
func _run_memory() -> bool:
	var worlds: Array[GaussianSplatWorld] = [_resource(COLORS[0], MEMORY_WORLD), _resource(COLORS[1], MEMORY_WORLD)]
	if not _check(not worlds.has(null), "a world could not be built"):
		return false
	var cleared_mb := 0.0
	for change in ["freed", "cleared", "cleared by a thread", "replaced"]:
		var label: String = "memory, %s%s" % [change, ", paged" if _paged else ""]
		var kept: GaussianSplatWorld3D = null
		var drawn: Array[float] = [] # While a level is drawn.
		var gone: Array[float] = [] # After it was taken away.
		for round in range(MEMORY_ROUNDS):
			var node := kept if kept != null else GaussianSplatWorld3D.new()
			node.world = worlds[round % 2]
			node.set_meta("color", round % 2)
			if node.is_inside_tree():
				node.apply_world()
			else:
				_stage.add_child(node)
			if not await _shown("%s, round %d" % [label, round], node):
				return false
			for i in range(10):
				await GsRuntimeReport.frame_drawn()
			drawn.append(snappedf(_buffers_mb(), 0.01))
			kept = null if change == "freed" else node
			if change == "freed":
				node.queue_free()
			elif change == "cleared":
				node.clear_world()
			elif change == "cleared by a thread":
				var thread := Thread.new()
				thread.start(func() -> void:
					Thread.set_thread_safety_checks_enabled(false)
					node.clear_world())
				if not await _wait_for_thread(label, thread):
					return false
			for i in range(10):
				await GsRuntimeReport.frame_drawn()
			gone.append(snappedf(_buffers_mb(), 0.01))
		_metrics[label] = {"drawn_mb": drawn, "gone_mb": gone}
		if kept != null:
			kept.queue_free()
		for i in range(4):
			await GsRuntimeReport.frame_drawn()
		# The first level of a new node takes more than the next ones, so the second one is the measure.
		for round in range(2, MEMORY_ROUNDS):
			if not _check(drawn[1] > 0.0 and absf(drawn[round] - drawn[1]) <= MEMORY_LIMIT_MB, "%s: the buffers grow with each level, %s MB" % [label, drawn]):
				return false
			if change == "freed" and not _check(absf(gone[round] - gone[1]) <= MEMORY_LIMIT_MB, "%s: a freed level leaves buffers behind, %s MB" % [label, gone]):
				return false
		# "replaced": the node is never without a level, so "gone" is the level that is drawn, the larger first one too.
		var limit: float = drawn[1] + (REPLACED_LIMIT_MB if change == "replaced" else -GIVEN_BACK_MB)
		if not _check(gone.max() <= limit, "%s: too much is left without a level, %s MB beside %s MB" % [label, gone, drawn]):
			return false
		if change == "cleared":
			cleared_mb = gone.max()
		elif change == "cleared by a thread" and not _check(gone.max() <= cleared_mb + MEMORY_LIMIT_MB, "%s: more is left than after clear_world() on the main thread, %s MB beside %s MB" % [label, gone, cleared_mb]):
			return false
	return true


# What stays or follows must not suffer when a world goes: an object beside it, and the next world on the same node.
func _run_neighbours() -> bool:
	var worlds: Array[GaussianSplatWorld] = [_resource(COLORS[0], MEMORY_WORLD), _resource(COLORS[1], MEMORY_WORLD)]
	if not _check(not worlds.has(null), "a world could not be built"):
		return false
	for change in ["object, world cleared", "object, world cleared by a thread", "world replaced", "world cleared and set in one frame"]:
		var label: String = change + (", paged" if _paged else "")
		var node := GaussianSplatWorld3D.new()
		node.world = worlds[0]
		node.set_meta("color", 0)
		_stage.add_child(node)
		if not await _shown(label + ", the first world", node):
			return false
		var object: GaussianSplatNode3D = null
		if change.begins_with("object"):
			object = _object()
			var blue := PackedFloat32Array()
			for i in range(OBJECT_SPLATS):
				blue.append_array([-1.7, -1.7, 1.7])
			object.splat_asset.set_sh_dc_coefficients(blue)
			object.position = Vector3(0.0, 0.0, 1.0) # Between the camera and the world.
			_stage.add_child(object)
			var object_limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
			while _seen(get_root()) != 2:
				await GsRuntimeReport.frame_drawn()
				if not _check(Time.get_ticks_msec() < object_limit, "%s: the object is not in the image" % label):
					return false
		for i in range(10):
			await GsRuntimeReport.frame_drawn()
		var builds := _bundle_builds(node)
		if change.ends_with("by a thread"):
			var thread := Thread.new()
			thread.start(func() -> void:
				Thread.set_thread_safety_checks_enabled(false)
				node.clear_world())
			if not await _wait_for_thread(label, thread):
				return false
		elif change != "world replaced":
			node.clear_world()
		if object == null:
			node.world = worlds[1]
			node.apply_world()
		# Every frame until the right colour is there, and 30 more. In them it must stay.
		var expected := 1 if object == null else 2
		var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
		var dark := 0
		var frames := 0
		var steady := 0
		while steady < 30:
			await GsRuntimeReport.frame_drawn()
			var seen := _seen(get_root())
			frames += 1
			dark += 1 if seen == -1 else 0
			if not _check(Time.get_ticks_msec() < limit, "%s: colour %d is not in the image after %d frames, but %d" % [label, expected, frames, seen]):
				return false
			if not _check(steady == 0 or seen == expected, "%s: colour %d went away again, frame %d has %d" % [label, expected, frames, seen]):
				return false
			steady = steady + 1 if seen == expected else 0
		_metrics[label] = {"dark_frames": dark, "builds": _bundle_builds(node) - builds, "frames_until_shown": frames - 29}
		# The next world from a file is not in the image until its first splats are loaded.
		if not _check(dark == 0 or (_paged and object == null), "%s: %d dark frames" % [label, dark]):
			return false
		node.queue_free()
		if object != null:
			object.queue_free()
		for i in range(4):
			await GsRuntimeReport.frame_drawn()
	return true


func _sorter(node: GaussianSplatWorld3D) -> int:
	return int(node.get_renderer().get_render_stats().get("gpu_sorter_max_elements", 0))


# clear_world() keeps the small sorter of a world in memory (one from a file has a large one). Data without a tree that follow need a larger one (#1876).
func _run_treeless() -> bool:
	var small := _resource(COLORS[1], MEMORY_WORLD)
	var treeless := _resource(COLORS[2], TREELESS_WORLD, false)
	if not _check(small != null and treeless != null, "a world could not be built"):
		return false
	var node: GaussianSplatWorld3D
	var held := 0
	var label := "data without a tree after clear_world()" # Drawn directly from memory.
	var drawn: Array[int] = [] # On a new node, then on a cleared one.
	for cleared in [false, true]:
		node = GaussianSplatWorld3D.new()
		node.world = small if cleared else treeless
		node.set_meta("color", 1 if cleared else 2)
		_stage.add_child(node)
		if cleared: # Twice: the second clear_world() leaves the small sorter and the limit that the data bring, too.
			if not await _shown(label + ", the small world", node):
				return false
			node.clear_world()
			await GsRuntimeReport.frame_drawn()
			var renderer: GaussianSplatRenderer = node.get_renderer()
			renderer.set_max_splats(TREELESS_WORLD)
			node.world = small
			node.apply_world()
			if not await _shown(label + ", the small world again", node):
				return false
			node.clear_world()
			await GsRuntimeReport.frame_drawn()
			held = _sorter(node)
			if not _check(renderer.get_max_splats() == TREELESS_WORLD and held > 0 and held < TREELESS_WORLD, "%s: not the case that is meant, limit %d, sorter %d" % [label, renderer.get_max_splats(), held]):
				return false
			node.world = treeless
			node.set_meta("color", 2)
			node.apply_world()
		if not await _shown(label + (", cleared before" if cleared else ", a new node"), node):
			return false
		for i in range(20):
			await GsRuntimeReport.frame_drawn()
		if not _check(node.get_renderer().get_max_splats() == TREELESS_WORLD, "%s: the limit is %d" % [label, node.get_renderer().get_max_splats()]):
			return false
		var stats: Dictionary = node.get_renderer().get_render_stats()
		if not _check(stats.get("hlod_active") == false, "%s: the data got a tree" % label):
			return false
		drawn.append(int(stats.get("visible_splats", 0)))
		node.queue_free()
		for i in range(4):
			await GsRuntimeReport.frame_drawn()
	_metrics[label] = drawn
	if not _check(drawn[0] > held and drawn[1] == drawn[0], "%s: %d splats are drawn, on a new node %d" % [label, drawn[1], drawn[0]]):
		return false
	return true


func _difference(a: PackedByteArray, b: PackedByteArray) -> float:
	var sum := 0
	for i in range(0, a.size(), 5):
		sum += absi(a[i] - b[i])
	return sum / (a.size() / 5.0)


func _picture() -> PackedByteArray:
	var image := get_root().get_texture().get_image()
	image.convert(Image.FORMAT_RGB8)
	return image.get_data()


# What the node says while it draws the world assigned last. One from a file has no edits to follow.
func _status_shown(node: GaussianSplatWorld3D) -> int:
	return GaussianSplatWorld3D.EDIT_STATUS_SHOWN if node.world.has_resident_gaussian_data() else GaussianSplatWorld3D.EDIT_STATUS_NOT_TRACKED


# Draws one frame and waits for its image. Returns whether `node` said, after everything that was done before this frame was drawn,
# that the world assigned last is the one it shows: the image must be of that world exactly, with a render thread, too.
func _drawn_as_shown(node: GaussianSplatWorld3D) -> bool:
	var said: Array[bool] = [] # The node's own handler was connected before: it runs first.
	var listen := func() -> void: said.append(node.get_edit_status() == _status_shown(node))
	RenderingServer.frame_pre_draw.connect(listen)
	await GsRuntimeReport.frame_drawn()
	RenderingServer.frame_pre_draw.disconnect(listen)
	_check(said.size() == 1, "%d frames were drawn instead of one" % said.size())
	return said.size() == 1 and said[0]


# Watches every frame from `change` on, until the node says that the new world is shown and ten frames longer.
func _exchange(label: String, node: GaussianSplatWorld3D, color: int, change: Callable, shows_old := true) -> bool:
	var old := _picture()
	var signals: Array[int] = []
	var listen := func(status: int) -> void: signals.append(status)
	node.edit_status_changed.connect(listen)
	var expected: Array[int] = []
	if node.get_edit_status() != GaussianSplatWorld3D.EDIT_STATUS_UPDATING: # Else it was said already.
		expected.append(GaussianSplatWorld3D.EDIT_STATUS_UPDATING)
	change.call()
	expected.append(_status_shown(node))
	if not _check(node.get_edit_status() == GaussianSplatWorld3D.EDIT_STATUS_UPDATING, "%s: the node does not say that the new world is still to come" % label):
		return false
	var pictures: Array[PackedByteArray] = []
	var said_at := -1
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	while said_at < 0 or pictures.size() < said_at + 11:
		var says_shown := await _drawn_as_shown(node)
		pictures.append(_picture())
		if said_at < 0 and says_shown:
			said_at = pictures.size() - 1
		if not _still_comes(label, node, limit):
			return false
	node.edit_status_changed.disconnect(listen)
	var final: PackedByteArray = pictures[-1]
	if not _check(_seen(get_root()) == color, "%s: the new world is not in the image" % label):
		return false
	if not _check(_difference(old, final) > 4.0 * SAME_PICTURE, "%s: the premise is wrong, both worlds look alike" % label):
		return false
	var first_new := -1
	for i in range(pictures.size()):
		var is_new := _difference(pictures[i], final) <= SAME_PICTURE
		if is_new and first_new < 0:
			first_new = i
		if not _check(is_new or (first_new < 0 and _difference(pictures[i], old) <= SAME_PICTURE),
				"%s: frame %d shows neither the old world nor the complete new one (difference %.2f and %.2f)" % [label, i, _difference(pictures[i], old), _difference(pictures[i], final)]):
			return false
	_metrics["frames_until_shown"][label] = first_new
	if not _check(not shows_old or first_new >= LOADING_FRAMES, "%s: the new world was not loaded beside the old one, it came in frame %d" % [label, first_new]):
		return false
	if not _check(said_at == first_new, "%s: shown in frame %d, but the node said so in frame %d" % [label, first_new, said_at]):
		return false
	return _check(signals == expected, "%s: edit_status_changed said %s" % [label, signals])


# The middle of the image is `color` (-1: empty) from the next frame on, and stays so.
func _turns(label: String, color: int, frames := 30) -> bool:
	for i in range(frames):
		await GsRuntimeReport.frame_drawn()
		var seen := _seen(get_root())
		if not _check(seen == color, "%s: colour %d instead of %d in frame %d" % [label, seen, color, i]):
			return false
	return true


func _ray_hits() -> bool:
	var query := GaussianSplatRayQueryParameters3D.create(Vector3(0.35, 0.0, 2.0), Vector3(0.35, 0.0, -2.0))
	var result := GaussianSplatRayQueryResult3D.new()
	return GaussianSplatSceneDirector.intersect_ray(_stage.get_world_3d(), query, result)


# A node that draws a world gets another one, or an edit of the splats.
func _run_exchange() -> bool:
	var worlds: Array[GaussianSplatWorld] = []
	for color in COLORS:
		worlds.append(_resource(color, EXCHANGE_WORLD))
	var small := _resource(COLORS[1], EXCHANGE_WORLD, true, RADIUS * 0.4)
	var edited := _resource(COLORS[0], EXCHANGE_WORLD, false)
	var node := GaussianSplatWorld3D.new()
	node.world = worlds[0]
	node.set_meta("color", 0)
	_stage.add_child(node)
	if not await _shown("exchange, the first world", node):
		return false
	for i in range(30):
		await GsRuntimeReport.frame_drawn()
	for color in [1, 2, 0]:
		var change := func() -> void:
			node.world = worlds[color]
			node.world = worlds[color] # Once more changes nothing.
		if not await _exchange("exchange to colour %d" % color, node, color, change):
			return false
		if not _check(node.world == worlds[color], "node.world is not the assigned one"):
			return false
	# Another assignment while a world is loaded: only the last one is ever seen. Colour 0 is drawn.
	node.world = worlds[1]
	if not _check(node.world == worlds[1], "node.world is not the assigned one while it is loaded"):
		return false
	await GsRuntimeReport.frame_drawn()
	if not await _exchange("assigned twice", node, 2, func() -> void: node.world = worlds[2], false):
		return false
	# Back to the world that is still drawn: nothing is loaded again.
	var builds := _bundle_builds(node)
	node.world = worlds[0]
	await GsRuntimeReport.frame_drawn()
	node.world = worlds[2]
	if not _check(node.get_edit_status() == GaussianSplatWorld3D.EDIT_STATUS_SHOWN, "back to the drawn world: it is not reported as shown"):
		return false
	if not await _turns("back to the drawn world", 2):
		return false
	if not _check(builds > 0 and _bundle_builds(node) == builds, "back to the drawn world: it was loaded again, builds %d and %d" % [builds, _bundle_builds(node)]):
		return false
	if not await _run_drawn_world_changes(node, worlds[2]):
		return false
	# Baked again while it is loaded: the copy that a worker made is outdated.
	node.world = worlds[0]
	await GsRuntimeReport.frame_drawn()
	if not _check(worlds[0].bake_hlod() == OK, "the second bake failed"):
		return false
	node.set_meta("color", 0)
	if not await _shown("baked again while it is loaded", node):
		return false
	# Rays meet the world that is drawn. The small one is not where they go.
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	while not _ray_hits():
		await GsRuntimeReport.frame_drawn()
		if not _check(Time.get_ticks_msec() < limit, "the premise is wrong, the ray does not meet the drawn world"):
			return false
	node.world = small
	if not _check(_ray_hits(), "a ray does not meet the world that is still drawn"):
		return false
	await GsRuntimeReport.frame_drawn()
	if not _check(node.get_edit_status() == GaussianSplatWorld3D.EDIT_STATUS_UPDATING and _ray_hits(), "a ray does not meet the world that is still drawn, one frame later"):
		return false
	if not await _comes("exchange to a small world", node, 0):
		return false
	if not _check(not _ray_hits(), "a ray meets the world that is gone"):
		return false
	# What the game does with the node meanwhile. Each time colour 0 is drawn and colour 1 comes.
	var parent := node.get_parent()
	var deeds := {
		"no world": [func() -> void: node.world = null, func() -> void: node.world = worlds[1]],
		"cleared": [func() -> void: node.clear_world(), func() -> void: node.apply_world()],
		"hidden": [func() -> void: node.visible = false, func() -> void: node.visible = true],
		"out of the tree": [func() -> void: parent.remove_child(node), func() -> void: parent.add_child(node)],
		"moved away": [func() -> void: node.position.x = 100.0, func() -> void: node.position.x = 0.0],
		"transparent": [func() -> void: node.set(&"rendering/opacity", 0.0), func() -> void: node.set(&"rendering/opacity", 1.0)],
		"region hidden": [func() -> void: node.set_hidden(true), func() -> void: node.set_hidden(false)],
	}
	for deed in deeds:
		node.world = worlds[0]
		node.apply_world()
		if not await _turns("%s: apply_world()" % deed, 0, 20):
			return false
		node.world = worlds[1]
		await GsRuntimeReport.frame_drawn()
		if not _check(node.get_edit_status() == GaussianSplatWorld3D.EDIT_STATUS_UPDATING, "%s: the premise is wrong, the new world is there already" % deed):
			return false
		deeds[deed][0].call()
		if not await _turns(deed + " while a world is loaded", -1):
			return false
		var until := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
		while node.get_edit_status() == GaussianSplatWorld3D.EDIT_STATUS_UPDATING: # It goes on loading out of sight.
			await GsRuntimeReport.frame_drawn()
			if not _still_comes(deed + " while a world is loaded", node, until):
				return false
			if not _check(_seen(get_root()) == -1, "%s: a world is in the image while the next one is loaded" % deed):
				return false
		deeds[deed][1].call()
		if deed == "region hidden": # A known fault, older than this case (#1963): exactly one empty frame. Without it this turns red.
			await GsRuntimeReport.frame_drawn()
			if not _check(_seen(get_root()) == -1, "%s, and back: #1963 is gone, expect the world from the first frame on here" % deed):
				return false
		if not await _turns(deed + ", and back", 1):
			return false
	# An edit of the splats, and one more while the first is on its way.
	node.world = edited
	node.apply_world()
	if not await _turns("a world without a tree", 0):
		return false
	for color in [1, 2]:
		var sh := PackedFloat32Array()
		for i in range(EXCHANGE_WORLD):
			sh.append_array([1.4 if color == 0 else -1.4, 1.4 if color == 1 else -1.4, 1.4 if color == 2 else -1.4])
		if not await _exchange("edit to colour %d" % color, node, color, func() -> void: edited.gaussian_data.set_spherical_harmonics(sh)):
			return false
	# Larger than what may be loaded whole: it comes as before, without the old one beside it.
	ProjectSettings.set_setting(WHOLE_TREE_SETTING, 8)
	node.world = worlds[0]
	node.set_meta("color", 0)
	var shown := await _shown("does not fit beside the drawn world", node)
	ProjectSettings.set_setting(WHOLE_TREE_SETTING, 0)
	if not shown or not _check(node.get_renderer().get_render_stats().get("hlod_streaming") == true, "does not fit beside the drawn world: the premise is wrong, it was loaded whole"):
		return false
	node.world = worlds[1]
	await GsRuntimeReport.frame_drawn()
	node.free() # While a worker or the renderer is busy with its next world.
	return await _turns("freed while a world is loaded", -1)


# The game changes the world that is still drawn while the next one, `blue`, is loaded. It is drawn as it was, until the next one is
# there or until the game assigns it again. `node` shows `blue`, before and after.
func _run_drawn_world_changes(node: GaussianSplatWorld3D, blue: GaussianSplatWorld) -> bool:
	var green := _resource(COLORS[1]).gaussian_data
	var sh := PackedFloat32Array()
	for i in range(green.get_count()):
		sh.append_array([-1.4, 1.4, -1.4])
	# What is done to a red world, and what is in the image when it is assigned again.
	var changes := {
		"baked again": [func(world: GaussianSplatWorld) -> void:
			world.gaussian_data.set_spherical_harmonics(sh)
			_check(world.bake_hlod() == OK, "the bake after an edit failed"), 1],
		"other metadata": [func(world: GaussianSplatWorld) -> void: world.set_metadata({"note": "changed"}), 0],
		"other splats without a tree": [func(world: GaussianSplatWorld) -> void: world.gaussian_data = green, 1],
		"cleared": [func(world: GaussianSplatWorld) -> void: world.clear(), -1],
	}
	for what in changes:
		for back in [true, false]:
			var label := "the drawn world changes (%s), %s" % [what, "and is assigned again" if back else "and goes"]
			var red := _resource(COLORS[0])
			node.world = red
			node.apply_world()
			if not await _turns(label + ": the premise", 0, 5):
				return false
			var change := func() -> void:
				node.world = blue
				changes[what][0].call(red)
			if not back:
				if not await _exchange(label, node, 2, change, false):
					return false
				continue
			change.call()
			if not await _turns(label + ": before that", 0, 1):
				return false
			if not _check(node.get_edit_status() == GaussianSplatWorld3D.EDIT_STATUS_UPDATING, "%s: the premise is wrong, the next world is there already" % label):
				return false
			node.world = red
			if not await _turns(label, changes[what][1]):
				return false
	return not _failed


# A flat square of one colour whose left and right halves are the regions "left" and "right", with the given IDs.
func _halves(color: Color, left: int, right: int) -> GaussianSplatWorld:
	const SIDE := 240
	var header := "ply\nformat binary_little_endian 1.0\nelement vertex %d\n" % (SIDE * SIDE)
	for name in ["x", "y", "z", "f_dc_0", "f_dc_1", "f_dc_2", "opacity", "scale_0", "scale_1", "scale_2", "rot_0", "rot_1", "rot_2", "rot_3"]:
		header += "property float %s\n" % name
	header += "property int region_id\nend_header\n"
	var path := "user://world_change_%d_%d.ply" % [OS.get_process_id(), Time.get_ticks_usec()]
	var file := FileAccess.open(path, FileAccess.WRITE)
	if file == null:
		return null
	file.store_buffer(header.to_ascii_buffer())
	for i in range(SIDE * SIDE):
		var at := (Vector2((i % SIDE + 0.5) / SIDE - 0.5, (i / SIDE + 0.5) / SIDE - 0.5) * 2.0 * RADIUS * 1024.0).round() / 1024.0
		var size := log(3.0 * RADIUS / SIDE)
		for value in [at.x, at.y, 0.0, color.r * 3.0 - 1.5, color.g * 3.0 - 1.5, color.b * 3.0 - 1.5, 5.0, size, size, size, 1.0, 0.0, 0.0, 0.0]:
			file.store_float(value)
		file.store_32(left if at.x < 0.0 else right)
	file.close()
	var loader := PLYLoader.new()
	var loaded := loader.load_file(path)
	for left_over in [path, path.get_basename() + ".gsplatcache"]: # The loader writes the second one.
		if FileAccess.file_exists(left_over):
			DirAccess.remove_absolute(ProjectSettings.globalize_path(left_over))
	if loaded != OK:
		return null
	var world := GaussianSplatWorld.new()
	world.gaussian_data = loader.get_gaussian_data()
	var metadata := world.get_metadata()
	metadata["regions"] = [{"id": left, "name": "left"}, {"id": right, "name": "right"}]
	world.set_metadata(metadata)
	return world if world.bake_hlod() == OK else null


# What is at `x` (in radii) on the square: an index into COLORS, -1 for nothing, -2 for anything else.
func _at(image: Image, x: float) -> int:
	var c := image.get_pixelv(Vector2i(_camera.unproject_position(Vector3(x * RADIUS, 0.0, 0.0))))
	if maxf(c.r, maxf(c.g, c.b)) < 0.05:
		return -1
	for i in range(3):
		if c[i] > 0.3 and c[i] > 2.0 * maxf(c[(i + 1) % 3], c[(i + 2) % 3]):
			return i
	return -2


# A paged square in two shades of one colour, in tiles so fine that a coarse level blurs them.
func _tiles(color: Color, side := TILES_SIDE) -> GaussianSplatWorld:
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	var sh := PackedFloat32Array()
	for i in range(side * side):
		var at := Vector2i(i % side, i / side)
		positions.append((Vector3((at.x + 0.5) / side - 0.5, (at.y + 0.5) / side - 0.5, 0.0) * 2.0 * TILES_RADIUS * 1024.0).round() / 1024.0)
		scales.append(Vector3(1.6, 1.6, 0.8) * TILES_RADIUS / side)
		rotations.append(Quaternion())
		opacities.append(0.95)
		var bright := 1.4 if (at.x * 60 / side + at.y * 60 / side) % 2 == 0 else 0.6
		for channel in [color.r, color.g, color.b]:
			sh.append(bright if channel > 0.5 else -1.4)
	var data := GaussianData.new()
	data.resize(side * side)
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(sh)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if world.bake_hlod() != OK:
		return null
	var path := "user://world_change_%d_%d.gsplatworld" % [OS.get_process_id(), Time.get_ticks_usec()]
	if world.save_hlod_paged(path) != OK:
		return null
	_paths.append(path)
	return ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)


# Every frame from `change` on shows `before` or `after` in the middle, and `before` never again once `after` is there.
# Returns the first frame with `after`, or -1 after a failure.
func _never_empty(label: String, before: int, after: int, change: Callable, each_frame := Callable(), view: Viewport = null) -> int:
	change.call()
	var first := -1
	var frame := 0
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	while first < 0 or frame < first + 10:
		if each_frame.is_valid():
			each_frame.call(frame)
		await GsRuntimeReport.frame_drawn()
		var seen := _seen(view if view != null else get_root())
		if first < 0 and seen == after:
			first = frame
		if not _check(seen == after or (first < 0 and seen == before), "%s: frame %d shows colour %d, not %d or %d" % [label, frame, seen, before, after]):
			return -1
		frame += 1
		if not _check(Time.get_ticks_msec() < limit, "%s: the new world is not shown after %d frames" % [label, frame]):
			return -1
	_metrics["frames_until_shown"][label] = first
	return first


# A node that draws a paged world gets another paged one, which has to be read from its file (#1683).
func _run_paged_exchange() -> bool:
	var worlds: Array[GaussianSplatWorld] = []
	for color in COLORS:
		worlds.append(_tiles(color))
	var node := GaussianSplatWorld3D.new()
	node.world = worlds[0]
	node.set_meta("color", 0)
	_stage.add_child(node)
	if not await _shown("", node):
		return false
	for i in range(60):
		await GsRuntimeReport.frame_drawn()
	for color in [1, 2, 0]:
		if not await _exchange("paged, exchange to colour %d" % color, node, color, func() -> void: node.world = worlds[color]):
			return false
	# Another assignment while a world is loaded: only the last one is ever seen.
	node.world = worlds[1]
	await GsRuntimeReport.frame_drawn()
	await GsRuntimeReport.frame_drawn()
	if not await _exchange("paged, assigned twice", node, 2, func() -> void: node.world = worlds[2], false):
		return false
	# Back to the world that is still drawn.
	node.world = worlds[0]
	await GsRuntimeReport.frame_drawn()
	await GsRuntimeReport.frame_drawn()
	node.world = worlds[2]
	if not await _turns("paged, back to the drawn world", 2, 2):
		return false
	# The camera moves all the time: something new is always missing, and the exchange must not wait for it for ever.
	var at := _camera.position
	var sway := func(frame: int) -> void: _camera.position.x = at.x + 0.3 * sin(frame * 0.4)
	var first := await _never_empty("paged, moving camera", 2, 1, func() -> void: node.world = worlds[1], sway)
	_camera.position = at
	if first < 0:
		return false
	node.queue_free()
	return await _turns("paged, freed", -1, 1)


# The installed route's counters at readback. The renderer does not expose the incoming pool's refusal reason.
func _small_budget_stats(node: GaussianSplatWorld3D) -> Dictionary:
	var renderer: GaussianSplatRenderer = node.get_renderer()
	var stats: Dictionary = renderer.get_render_stats() if renderer != null else {}
	var sample := {}
	for key in ["main_view_frame_count", "hlod_budget_g_bytes", "hlod_budget_admission", "hlod_budget_admission_reason",
			"hlod_budget_change_refusals", "hlod_budget_change_last_refusal", "hlod_budget_readmissions",
			"hlod_stream_pages_capacity", "hlod_stream_pages_resident", "hlod_route_live_bytes_by_source", "hlod_route_retiring_bytes_by_source",
			"hlod_route_live_bytes", "hlod_route_retiring_bytes", "hlod_active", "hlod_reason", "hlod_bundle_builds",
			"hlod_world_draw_records", "hlod_stream_loading_frames", "hlod_stream_resident_nodes", "hlod_stream_drawn_nodes"]:
		sample[key] = stats.get(key)
	return sample


# The middle half of the viewport is inside both squares. Use the same near-black threshold as _at().
# A centre pixel without a dominant colour need not mean that even these 25 points are all dark.
func _small_budget_points(image: Image) -> Dictionary:
	var points := {"black": 0, "mixed": 0, "red": 0, "green": 0, "blue": 0}
	for y in SAMPLE_EIGHTHS:
		for x in SAMPLE_EIGHTHS:
			var c := image.get_pixel(x * VIEW.x / 8, y * VIEW.y / 8)
			var index := _seen_color(c)
			if index >= 0:
				points[["red", "green", "blue"][index]] += 1
			elif maxf(c.r, maxf(c.g, c.b)) < 0.05:
				points["black"] += 1
			else:
				points["mixed"] += 1
	return points


# What the budget, the splat objects and the file do while a paged world is loaded beside the drawn one.
func _run_paged_exchange_disturbed() -> bool:
	var worlds: Array[GaussianSplatWorld] = []
	for color in COLORS:
		worlds.append(_tiles(color))
	_paged = false
	var memory := _resource(COLORS[0], EXCHANGE_WORLD)
	_paged = true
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
		var objects := [_object()]
		var comes := func(frame: int) -> void:
			if frame == 2:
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
	var file := FileAccess.open(_paths[-1], FileAccess.READ_WRITE)
	if not _check(file != null, "the file of a world cannot be damaged"):
		return false
	var zeros := PackedByteArray()
	zeros.resize(int(file.get_length() / 2))
	file.seek(file.get_length() - zeros.size())
	file.store_buffer(zeros)
	file.close()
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
	# No room for both: the new one comes nevertheless, and the old one is not seen again.
	_set_budget(PAGED_BUDGET_MB)
	for i in range(60):
		await GsRuntimeReport.frame_drawn()
	if not _check(_seen(get_root()) == 2, "the premise is wrong, the world alone does not fit the budget"):
		return false
	var point_count := SAMPLE_EIGHTHS.size() * SAMPLE_EIGHTHS.size()
	var transition := {
		"requested_budget_bytes": PAGED_BUDGET_MB * 1024 * 1024, "before": _small_budget_stats(node),
		"frames": 0, "points_per_frame": point_count, "point_totals": {}, "all_points_black_frames": 0,
		"affected_frames": [], "first_green_center": null,
	}
	_metrics["small_budget_transition"] = transition
	node.world = worlds[1]
	limit = mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	var empty := 0
	var steady := 0
	while steady < 30:
		await GsRuntimeReport.frame_drawn()
		var image := get_root().get_texture().get_image()
		var seen := _seen_color(image.get_pixel(VIEW.x / 2, VIEW.y / 2))
		var points := _small_budget_points(image)
		transition["frames"] += 1 # One-based from the first draw after assignment.
		var totals: Dictionary = transition["point_totals"]
		for key in points:
			totals[key] = int(totals.get(key, 0)) + int(points[key])
		if points["black"] == point_count:
			transition["all_points_black_frames"] += 1
		if points["green"] != point_count and points["blue"] != point_count:
			transition["affected_frames"].append({
				"frame": transition["frames"], "center": seen, "points": points, "stats": _small_budget_stats(node),
			})
		if seen == 1 and steady == 0:
			transition["first_green_center"] = {"frame": transition["frames"], "stats": _small_budget_stats(node)}
		empty += 1 if seen == -1 else 0
		if not _check(seen == 1 or (steady == 0 and (seen == -1 or (seen == 2 and empty == 0))), "a small budget: colour %d after %d empty frames" % [seen, empty]):
			return false
		if not _check(Time.get_ticks_msec() < limit, "a small budget: the new world is not shown"):
			return false
		steady = steady + 1 if seen == 1 else 0
	_metrics["empty_frames_small_budget"] = empty
	_set_budget(0)
	node.queue_free()
	return await _turns("after a small budget, freed", -1, 1)


# Control for the live budget change above. A fresh World3D gets the limit before either
# square is installed. No previous level's retiring allocations should be in the measurement.
# With another `blue_side` the two worlds need draw outputs of different sizes. Under a `megabytes` without room for both pairs the
# renderer refuses the exchange every time, and the green world has to come nevertheless.
func _run_fixed_budget_exchange(megabytes := PAGED_BUDGET_MB, blue_side := TILES_SIDE, metric := "fixed_budget_transition") -> bool:
	_set_budget(megabytes)
	var view := SubViewport.new()
	view.own_world_3d = true
	view.size = VIEW
	view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	_stage.add_child(view)
	_add_view(view)
	var blue := _tiles(COLORS[2], blue_side)
	var green := _tiles(COLORS[1])
	if not _check(blue != null and green != null, "fixed budget: could not build both paged worlds"):
		return false
	var node := GaussianSplatWorld3D.new()
	node.world = blue
	view.add_child(node)
	var budget := megabytes * 1024 * 1024
	var count := SAMPLE_EIGHTHS.size() * SAMPLE_EIGHTHS.size()
	var totals := {}
	var transition := {
		"requested_budget_bytes": budget, "frames": 0, "points_per_frame": count, "point_totals": totals,
		"all_points_black_frames": 0, "affected_frames": [], "first_green_center": null, "unclassified_center_frames": 0,
	}
	_metrics[metric] = transition
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	var steady := 0
	while steady < STEADY_FRAMES:
		await GsRuntimeReport.frame_drawn()
		var seen := _seen(view)
		var stats := _small_budget_stats(node)
		transition["before"] = stats
		if not _check(Time.get_ticks_msec() < limit, "fixed budget: blue world did not settle within %d MiB" % megabytes):
			return false
		var live = stats["hlod_route_live_bytes"]
		var ready: bool = seen == 2 and stats["hlod_active"] == true and stats["hlod_budget_g_bytes"] == budget \
				and stats["hlod_route_retiring_bytes"] == 0 and live is int and live > 0 and live <= budget
		steady = steady + 1 if ready else 0
	node.world = green
	limit = mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	steady = 0
	while steady < 30:
		await GsRuntimeReport.frame_drawn()
		var image := view.get_texture().get_image()
		var seen := _seen_color(image.get_pixel(VIEW.x / 2, VIEW.y / 2))
		var points := _small_budget_points(image)
		var stats := _small_budget_stats(node)
		transition["frames"] += 1
		for key in points:
			totals[key] = int(totals.get(key, 0)) + int(points[key])
		if points["black"] == count:
			transition["all_points_black_frames"] += 1
		if points["green"] != count and points["blue"] != count:
			transition["affected_frames"].append({
				"frame": transition["frames"], "center": seen, "points": points, "stats": stats,
			})
		if seen == 1 and steady == 0:
			transition["first_green_center"] = {"frame": transition["frames"], "stats": stats}
		if seen == -1:
			transition["unclassified_center_frames"] += 1
		if not _check(stats["hlod_budget_g_bytes"] == budget, "fixed budget: expected %d MiB, got %s bytes" % [megabytes, stats["hlod_budget_g_bytes"]]):
			return false
		var still_blue: bool = seen == 2 and transition["unclassified_center_frames"] == 0
		if not _check(seen == 1 or (steady == 0 and (seen == -1 or still_blue)), "fixed budget: unexpected colour %d" % seen):
			return false
		if not _check(Time.get_ticks_msec() < limit, "fixed budget: green world did not appear"):
			return false
		steady = steady + 1 if seen == 1 else 0
	node.queue_free()
	await GsRuntimeReport.frame_drawn()
	var cleared := _seen(view) == -1
	view.queue_free()
	_set_budget(0)
	return _check(cleared, "fixed budget: world still visible after freeing the node")


# The shadow of the world on a wall, and a second view, from the first frame of the new world on.
func _run_exchange_in_all_views(paged_worlds: bool) -> bool:
	var label := "all views, paged" if paged_worlds else "all views"
	var worlds: Array[GaussianSplatWorld] = []
	for color in [COLORS[0], COLORS[1]]:
		worlds.append(_tiles(color) if paged_worlds else _resource(color, EXCHANGE_WORLD))
	var node := GaussianSplatWorld3D.new()
	node.world = worlds[0]
	node.set_meta("color", 0)
	node.scale = Vector3.ONE * (0.5 if paged_worlds else 1.0)
	node.set_cast_shadow(true)
	_stage.add_child(node)
	var wall := MeshInstance3D.new()
	wall.mesh = QuadMesh.new()
	wall.mesh.size = Vector2(8.0, 8.0)
	wall.position.z = -1.0
	var grey := StandardMaterial3D.new()
	grey.albedo_color = Color(0.1, 0.1, 0.1)
	wall.material_override = grey
	_stage.add_child(wall)
	var sun := DirectionalLight3D.new()
	sun.light_energy = 6.0
	sun.shadow_enabled = true
	sun.look_at_from_position(Vector3(-1.0, 0.0, 1.0), Vector3.ZERO)
	_stage.add_child(sun)
	var other := SubViewport.new()
	other.size = VIEW
	other.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	_stage.add_child(other)
	var side_camera := Camera3D.new()
	side_camera.fov = 50.0
	side_camera.look_at_from_position(Vector3(0.6, 0.3, 1.8), Vector3.ZERO)
	other.add_child(side_camera)
	side_camera.make_current()
	if not await _shown("", node):
		return false
	for i in range(60):
		await GsRuntimeReport.frame_drawn()
	var shadow_at := Vector2i(_camera.unproject_position(Vector3(1.05, 0.0, -1.0)))
	var light_at := Vector2i(_camera.unproject_position(Vector3(-1.05, 0.0, -1.0)))
	var shadowed := func() -> bool:
		var image := get_root().get_texture().get_image()
		return image.get_pixelv(shadow_at).g < 0.7 * image.get_pixelv(light_at).g
	if not _check(shadowed.call() and _seen(other) == 0, "%s: the premise is wrong, no shadow or an empty second view" % label):
		return false
	node.world = worlds[1]
	var shown := [-1, -1]
	var trace: Array = []
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	while shown.min() < 0 or trace.size() < shown.max() + 10:
		await GsRuntimeReport.frame_drawn()
		var seen := [_seen(get_root()), _seen(other)]
		trace.append([seen[0], seen[1], shadowed.call()])
		for i in range(2):
			if shown[i] < 0 and seen[i] == 1:
				shown[i] = trace.size() - 1
		if not _check(Time.get_ticks_msec() < limit, "%s: the new world is not shown" % label):
			return false
	print("GS_TRACE ", label, " ", trace.slice(maxi(0, shown[0] - 4), shown[0] + 8))
	for i in range(trace.size()):
		if not _check(trace[i][0] == (1 if i >= shown[0] else 0) and trace[i][1] == (1 if i >= shown[1] else 0), "%s: frame %d shows the colours %d and %d" % [label, i, trace[i][0], trace[i][1]]):
			return false
		if not _check(trace[i][2], "%s: no shadow in frame %d, the new world is there since frame %d" % [label, i, shown[0]]):
			return false
	_metrics["frames_until_shown"][label] = shown[0]
	for child in [node, wall, sun, other]:
		child.queue_free()
	return await _turns("%s, freed" % label, -1, 1)


# The colour of the node, a region and an effector change while a world is loaded. That holds for the drawn world at once, and for
# the new one from its first frame. The IDs of the two regions are the other way round in the new world.
func _run_changes_meanwhile() -> bool:
	var red := _halves(COLORS[0], 1, 2)
	var green := _halves(COLORS[1], 2, 1)
	if not _check(red != null and green != null, "a world with regions could not be built"):
		return false
	var node := GaussianSplatWorld3D.new()
	node.world = red
	node.effectors_enabled = true # Off by default for a world.
	_stage.add_child(node)
	var effector := SphereEffector3D.new()
	effector.position = Vector3(-0.5 * RADIUS, 0.0, 0.0)
	effector.scope_mode = SphereEffector3D.SCOPE_WORLD
	effector.radius = 0.45 * RADIUS
	effector.falloff = 0.01 # A hard edge: with a soft one the splats beside the middle still cover it.
	effector.affect_position = false
	effector.affect_opacity = true
	effector.target_opacity = 0.0
	effector.enabled = false
	_stage.add_child(effector)
	# What to do, what to undo it with, and what is left and right in the old and in the new world.
	var cases := {
		"colour": [func() -> void:
			node.tint = COLORS[2]
			node.tint_strength = 1.0, func() -> void: node.tint_strength = 0.0, [2, 2], [2, 2]],
		"region": [func() -> void: node.set("regions/left/opacity", 0.0), func() -> void: node.set("regions/left/opacity", null), [-1, 0], [-1, 1]],
		"effector": [func() -> void: effector.enabled = true, func() -> void: effector.enabled = false, [-1, 0], [-1, 1]],
	}
	for label in cases:
		node.world = red
		node.apply_world()
		var image: Image
		for i in range(20): # apply_world() is not a wait: it is there from the first frame on.
			await GsRuntimeReport.frame_drawn()
			image = get_root().get_texture().get_image()
			if not _check(_at(image, -0.5) == 0 and _at(image, 0.5) == 0, "%s: the premise is wrong, the old world is not in the image in frame %d" % [label, i]):
				return false
		node.world = green
		await GsRuntimeReport.frame_drawn()
		if not _check(node.get_edit_status() == GaussianSplatWorld3D.EDIT_STATUS_UPDATING, "%s: the premise is wrong, the new world is there already" % label):
			return false
		cases[label][0].call()
		var old_frames := 0
		var new_frames := 0
		var frame := 0
		var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
		while new_frames < 10:
			var shown := await _drawn_as_shown(node)
			image = get_root().get_texture().get_image()
			var seen := [_at(image, -0.5), _at(image, 0.5)]
			var right: bool = seen == cases[label][3] if shown else seen == cases[label][2]
			if not _check(right, "%s changed while a world is loaded: frame %d shows %s, the new world is %s" % [label, frame, seen, "there" if shown else "still to come"]):
				return false
			old_frames += int(not shown)
			new_frames += int(shown)
			frame += 1
			if not _still_comes("%s changed while a world is loaded" % label, node, limit):
				return false
		if not _check(old_frames >= 2, "%s: the premise is wrong, the old world was there for %d frames only" % [label, old_frames]):
			return false
		_metrics["frames_until_shown"]["%s changed meanwhile" % label] = old_frames
		cases[label][1].call()
	# The drawn world gets the IDs of its regions the other way round, and is assigned again: the hidden region is the other half.
	node.world = red
	node.apply_world()
	node.set("regions/left/opacity", 0.0)
	for i in range(5):
		await GsRuntimeReport.frame_drawn()
	for step in [[-1, 0], [0, -1]]:
		if step[0] == -1:
			node.world = green
			red.set_metadata(green.get_metadata())
		else:
			node.world = red
		for i in range(1 if step[0] == -1 else 20):
			await GsRuntimeReport.frame_drawn()
			var image := get_root().get_texture().get_image()
			var seen := [_at(image, -0.5), _at(image, 0.5)]
			if not _check(seen == step, "the regions of the drawn world change while the next one is loaded: frame %d shows %s instead of %s" % [i, seen, step]):
				return false
	node.free()
	effector.free()
	return await _turns("after the changes", -1)


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		return
	Engine.physics_ticks_per_second = 30
	Engine.physics_jitter_fix = 0.0
	get_root().size = VIEW
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	ProjectSettings.set_setting("rendering/gaussian_splatting/animation/wind_enabled", false)
	ProjectSettings.emit_signal("settings_changed")
	for paged in [false, true]:
		_paged = paged
		_stage = Node3D.new()
		get_root().add_child(_stage)
		_camera = _add_view(_stage)
		var cases := {
			"freed and added in one frame": _same_frame,
			"added in the next frame, without a tick": func(l: String, o: Node, n: Node) -> bool: return await _next_frame(false, l, o, n),
			"added in the next frame, with a tick": func(l: String, o: Node, n: Node) -> bool: return await _next_frame(true, l, o, n),
			"both for a while, the first freed": func(l: String, o: GaussianSplatWorld3D, n: GaussianSplatWorld3D) -> bool: return await _together(_free_first, l, o, n),
			"both for a while, the first cleared": func(l: String, o: GaussianSplatWorld3D, n: GaussianSplatWorld3D) -> bool: return await _together(_clear_first, l, o, n),
			"both for a while, the first keeps its place, then freed": func(l: String, o: GaussianSplatWorld3D, n: GaussianSplatWorld3D) -> bool: return await _together(_first_comes_back, l, o, n),
			"both for a while, the first moved away": func(l: String, o: GaussianSplatWorld3D, n: GaussianSplatWorld3D) -> bool: return await _together(_move_first, l, o, n),
		}
		if GsRuntimeReport.has_render_thread():
			# These two need the end of a drawn frame, before the next one starts. No script runs there with a render thread.
			for label in ["added in the next frame, without a tick", "added in the next frame, with a tick"]:
				cases.erase(label)
			_metrics["render_thread"] = "separate; the two cases of the next frame do not apply"
		for label in cases:
			if not await _run_case(label + (", paged" if paged else ""), cases[label]):
				return
		if not await _run_startup():
			return
		if not await _run_switching():
			return
		if not await _run_memory():
			return
		if not await _run_neighbours():
			return
		if not paged and not (await _run_exchange() and await _run_changes_meanwhile()):
			return
		if paged and not (await _run_paged_exchange() and await _run_paged_exchange_disturbed()):
			return
		if paged and not (await _run_fixed_budget_exchange()
				and await _run_fixed_budget_exchange(OTHER_SIZE_BUDGET_MB, OTHER_SIZE_SIDE, "other_size_transition")):
			return
		if not await _run_exchange_in_all_views(paged):
			return
		if not paged and not await _run_treeless():
			return
		if paged and not (await _run_full_level(false) and await _run_full_level(true)):
			return
		if not await _run_scene_change():
			return
		_stage.queue_free()
		await process_frame
	var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
	while not _paths.is_empty():
		await GsRuntimeReport.frame_drawn()
		if DirAccess.remove_absolute(ProjectSettings.globalize_path(_paths[-1])) == OK:
			_paths.pop_back()
		if not _check(Time.get_ticks_msec() < limit, "a paged world file was not released"):
			return
	# The program ends in the frame in which one world is freed, and with another one still in the tree.
	_paged = false
	_stage = Node3D.new()
	get_root().add_child(_stage)
	_add_view(_stage)
	var last := await _first("the end of the program")
	if last == null:
		return
	var waiting := _world()
	if waiting == null:
		return
	_stage.add_child(waiting)
	last.world = _resource(COLORS[0], EXCHANGE_WORLD) # It is still prepared when the program ends.
	last.queue_free()
	_metrics["world_change_status"] = "passed"
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_report.emit_pass()
	quit(0)
