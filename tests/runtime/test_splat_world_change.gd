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
func _resource(color: Color, count := 1500, tree := true) -> GaussianSplatWorld:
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
		positions.append((Vector3(q * cos(a), h, q * sin(a)) * RADIUS * 256.0).round() / 256.0)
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
	var c := view.get_texture().get_image().get_pixel(VIEW.x / 2, VIEW.y / 2)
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
	if not label.is_empty():
		_metrics["frames_until_shown"][label] = frames - STEADY_FRAMES + 1
	return true


# Ends in a frame whose successor has a physics tick, or has none.
func _before_frame(with_tick: bool) -> void:
	var ticks := Engine.get_physics_frames()
	while true:
		await process_frame
		var ticked := Engine.get_physics_frames() != ticks
		ticks = Engine.get_physics_frames()
		if ticked != with_tick: # They take turns.
			break
	await GsRuntimeReport.frame_drawn()


# The first world of a case, in the image.
func _first(label: String) -> GaussianSplatWorld3D:
	var old := _world()
	if old == null:
		return null
	_stage.add_child(old)
	return old if await _shown("", old) else null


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
	await _before_frame(with_tick)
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
	if not await _shown("", levels[0]):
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
	var first := await _first("")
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
	if not await _shown("" if hide else "a big world alone", big):
		return false
	_stage.remove_child(big)
	var level := Node3D.new()
	_stage.add_child(level)
	var small := _world()
	if small == null:
		return false
	level.add_child(small)
	if not await _shown("", small):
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
			if not await _shown("", node):
				return false
			for i in range(10):
				await GsRuntimeReport.frame_drawn()
			drawn.append(snappedf(_buffers_mb(), 0.01))
			var stats: Dictionary = node.get_renderer().get_render_stats()
			var level_limit: int = node.get_renderer().get_max_splats()
			var sorter := int(stats.get("gpu_sorter_max_elements", 0))
			var priced := int(stats.get("hlod_route_splat_reserve", 0))
			if not _check(sorter > 0 and sorter <= priced, "%s: a sorter for %d splats, the budget counts %d" % [label, sorter, priced]):
				return false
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
				while thread.is_alive():
					await process_frame
				thread.wait_to_finish()
			for i in range(10):
				await GsRuntimeReport.frame_drawn()
			gone.append(snappedf(_buffers_mb(), 0.01))
			if change == "cleared" and round == MEMORY_ROUNDS - 2: # The next level brings the same limit: its sorter must shrink, too.
				node.get_renderer().set_max_splats(level_limit)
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
		if not await _shown("", node):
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
			var limit := mini(_deadline, Time.get_ticks_msec() + WAIT_MSEC)
			while _seen(get_root()) != 2:
				await GsRuntimeReport.frame_drawn()
				if not _check(Time.get_ticks_msec() < limit, "%s: the object is not in the image" % label):
					return false
		for i in range(10):
			await GsRuntimeReport.frame_drawn()
		var builds := _bundle_builds(node)
		if change.ends_with("by a thread"):
			var thread := Thread.new()
			thread.start(func() -> void:
				Thread.set_thread_safety_checks_enabled(false)
				node.clear_world())
			while thread.is_alive():
				await process_frame
			thread.wait_to_finish()
		elif change != "world replaced":
			node.clear_world()
		if object == null:
			node.world = worlds[1]
			node.apply_world()
		var dark := 0
		var seen := -1
		for i in range(30):
			await GsRuntimeReport.frame_drawn()
			seen = _seen(get_root())
			dark += 1 if seen == -1 else 0
		_metrics[label] = {"dark_frames": dark, "builds": _bundle_builds(node) - builds, "seen": seen}
		if not _check(seen == (1 if object == null else 2), "%s: colour %d is in the image" % [label, seen]):
			return false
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


# The sorter follows the world on the same node: a big one, a small one, and then data without a tree (#1876).
func _run_sorter_sizes() -> bool:
	var big := _resource(COLORS[0], BIG_WORLD)
	var small := _resource(COLORS[1], MEMORY_WORLD)
	var treeless := _resource(COLORS[2], TREELESS_WORLD, false)
	if not _check(big != null and small != null and treeless != null, "a world could not be built"):
		return false
	var node := GaussianSplatWorld3D.new()
	var sorters: Array[int] = []
	for step in [[big, 0], [small, 1]]:
		node.world = step[0]
		node.set_meta("color", step[1])
		if node.is_inside_tree():
			node.apply_world()
		else:
			_stage.add_child(node)
		if not await _shown("", node):
			return false
		var priced := int(node.get_renderer().get_render_stats().get("hlod_route_splat_reserve", 0))
		sorters.append(_sorter(node))
		if not _check(sorters[-1] > 0 and sorters[-1] <= priced, "a big and a small world: a sorter for %d splats, the budget counts %d" % [sorters[-1], priced]):
			return false
	_metrics["sorter_big_small"] = sorters
	if not _check(sorters[1] < sorters[0], "a small world after a big one keeps its sorter, %s" % [sorters]):
		return false
	node.queue_free()
	for i in range(4):
		await GsRuntimeReport.frame_drawn()
	var label := "data without a tree after clear_world()" # Drawn directly from memory.
	var drawn: Array[int] = [] # On a new node, then on a cleared one.
	for cleared in [false, true]:
		node = GaussianSplatWorld3D.new()
		node.world = small if cleared else treeless
		node.set_meta("color", 1 if cleared else 2)
		_stage.add_child(node)
		if cleared: # Twice: the second clear_world() leaves the small sorter and the limit that the data bring, too.
			if not await _shown("", node):
				return false
			node.clear_world()
			await GsRuntimeReport.frame_drawn()
			var renderer: GaussianSplatRenderer = node.get_renderer()
			renderer.set_max_splats(TREELESS_WORLD)
			node.world = small
			node.apply_world()
			if not await _shown("", node):
				return false
			node.clear_world()
			await GsRuntimeReport.frame_drawn()
			if not _check(renderer.get_max_splats() == TREELESS_WORLD and _sorter(node) < TREELESS_WORLD, "%s: not the case that is meant, limit %d, sorter %d" % [label, renderer.get_max_splats(), _sorter(node)]):
				return false
			node.world = treeless
			node.set_meta("color", 2)
			node.apply_world()
		if not await _shown("", node):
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
	if not _check(drawn[0] > sorters[1] and drawn[1] == drawn[0], "%s: %d splats are drawn, on a new node %d" % [label, drawn[1], drawn[0]]):
		return false
	return true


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
		if paged and not await _run_sorter_sizes():
			return
		if paged and not (await _run_full_level(false) and await _run_full_level(true)):
			return
		if not await _run_scene_change():
			return
		_stage.queue_free()
		await process_frame
	var limit := Time.get_ticks_msec() + 20_000
	while not _paths.is_empty() and Time.get_ticks_msec() < limit:
		await GsRuntimeReport.frame_drawn()
		if DirAccess.remove_absolute(ProjectSettings.globalize_path(_paths[-1])) == OK:
			_paths.pop_back()
	if not _check(_paths.is_empty(), "a paged world file was not released"):
		return
	# The program ends in the frame in which one world is freed, and with another one still in the tree.
	_paged = false
	_stage = Node3D.new()
	get_root().add_child(_stage)
	_add_view(_stage)
	var last := await _first("")
	if last == null:
		return
	var waiting := _world()
	if waiting == null:
		return
	_stage.add_child(waiting)
	last.queue_free()
	_metrics["world_change_status"] = "passed"
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_report.emit_pass()
	quit(0)
