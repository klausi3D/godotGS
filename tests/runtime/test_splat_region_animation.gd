extends SceneTree

# Regions animated by an ordinary AnimationPlayer, judged on the image: first of a splat object (GaussianSplatNode3D), then of a
# splat world (GaussianSplatWorld3D) with the same splats, then of a streamed, paged world with several levels. That one is
# judged twice with the same settings: near, where its finest level is drawn, and from FAR_AWAY times as far, where a merged
# level is. The colours and the glow must be the same on both.
#
# The object is a traffic light: three balls of splats with the regions red, amber and green. Value tracks on
# "Light:regions/red/emission" and "Light:regions/red/opacity" run in a live scene. Every judged frame must show, in the
# pixels of that same frame:
#   - the red ball with the glow the keys give for this frame's animation time, between the keys too,
#   - the amber and the green ball exactly as before.
# The expected glow is computed from the authored keys. The renderer adds emission in linear light (#1861), so the judge does,
# too. The scale (what emission RED_GLOW looks like) is measured once through the older set_region_override() method, so the
# run also proves that method and property draw the same.
#
# Controls, each red in every frame: the glow one frame late, and the tracks disabled (then nothing may change, and the
# judge of the animation must miss it).
#
# The runner starts this script with --fixed-fps 60 (run_runtime_validation.py): a frame is one step of STEP seconds.
# GODOTGS_REGION_ANIMATION_IMAGES=<dir> writes a contact sheet of four animation times for a person to look at.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Animated Splat Regions"
const VIEW := Vector2i(480, 640)
const STEP := 1.0 / 60.0
const RAMP := 0.25 # Seconds from the dim to the full glow.
const JUDGED_FRAMES := 90 # Three times up and down.
const CONTROL_FRAMES := 30
const TIMEOUT_MSEC := 180_000
const STARTUP_MSEC := 60_000
const SETTLE_FRAMES := 8 # A lower bound on equal frames in a row; STARTUP_MSEC bounds the wait.

const NAMES := ["red", "amber", "green"]
const COLORS := [Color(0.35, 0.06, 0.05), Color(0.35, 0.22, 0.04), Color(0.05, 0.3, 0.12)]
const CENTERS := [Vector3(0.0, 1.0, 0.0), Vector3(0.0, 0.0, 0.0), Vector3(0.0, -1.0, 0.0)]
const RADIUS := 0.36
const SPLATS_PER_BALL := 3000
const PAGED_SPLATS_PER_BALL := 12000 # A leaf holds 16,384 splats at most, so three balls of these have merged levels.
const NEAR := 4.2 # Metres to the camera.
const FAR_AWAY := 3.0
const LEVEL_LIMIT := 0.05 # Of the colour range: how far the picture of a merged level may be off the finest one.
# The keys of the glow. The upper one stays below white on the red ball: a clipped glow could not be judged. The lower one is
# not black, because the first step from black adds almost no light and the image could not tell a frame that is late.
const DIM_GLOW := Color(0.3, 0.1, 0.04)
const RED_GLOW := Color(0.85, 0.3, 0.12)
const GLOW_LIMIT := 0.02 # Fraction of the change between the two keys in the image. One frame late is 0.05 or more.
const STILL_LIMIT := 1.0 / 255.0 # One step of the 8-bit image.
const WINDOW := 14 # Half size, in pixels, of the square judged in the middle of a ball.

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"animated_regions_status": "not_started"}
var _found := {} # The metrics of the object or the world that is being judged.
var _deadline := 0
var _failed := false
var _scene: Node3D
var _camera: Camera3D
var _light: Node3D # A GaussianSplatNode3D or a GaussianSplatWorld3D.
var _ply := "" # The world's source.
var _package := "" # The paged world.
var _player: AnimationPlayer
var _still: Array[Color] = [] # Colour of each ball without any override.
var _full_glow := 0.0 # Red that RED_GLOW adds in the image.


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	if _failed:
		return
	_failed = true
	_metrics["animated_regions_status"] = "failed"
	_metrics["reason"] = reason
	_metrics["judged_last"] = _found
	push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	quit(1)


func _check(condition: bool, reason: String) -> bool:
	if not condition:
		_fail(reason)
		return false
	_report.ok()
	return true


func _build_asset(splats_per_ball: int) -> GaussianSplatAsset:
	var rng := RandomNumberGenerator.new()
	rng.seed = 1712
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colors := PackedFloat32Array()
	var opacities := PackedFloat32Array()
	var words := PackedInt32Array()
	for ball in range(3):
		var dc: Color = COLORS[ball] - Color(0.5, 0.5, 0.5, 0.0) # The asset stores the scaled SH band 0: colour - 0.5.
		var count := 0
		while count < splats_per_ball:
			var v := Vector3(rng.randf_range(-1, 1), rng.randf_range(-1, 1), rng.randf_range(-1, 1))
			if v.length() > 1.0:
				continue
			var p: Vector3 = CENTERS[ball] + v * RADIUS
			positions.append_array([p.x, p.y, p.z])
			scales.append_array([0.03, 0.03, 0.03])
			rotations.append_array([0.0, 0.0, 0.0, 1.0])
			colors.append_array([dc.r, dc.g, dc.b])
			opacities.append(6.0)
			words.append((ball + 1) - 0x80000000) # Region id, and bit 31: the word is valid.
			count += 1
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(words.size())
	asset.set_positions(positions)
	asset.set_scales(scales)
	asset.set_rotations(rotations)
	asset.set_sh_dc_coefficients(colors)
	asset.set_opacity_logits(opacities)
	# What an import with a region_id column and a region manifest leaves in the asset.
	var metadata := asset.get_import_metadata()
	metadata["gs_ply_semantics"] = {"semantic_words": words}
	metadata["regions"] = [{"id": 1, "name": "red"}, {"id": 2, "name": "amber"}, {"id": 3, "name": "green"}]
	asset.set_import_metadata(metadata)
	return asset


# The same splats as a world. A script gives splats their regions through a PLY file with a column region_id.
func _build_world(asset: GaussianSplatAsset, paged: bool) -> GaussianSplatWorld:
	var words: PackedInt32Array = asset.get_import_metadata()["gs_ply_semantics"]["semantic_words"]
	var count := words.size()
	var positions := asset.get_positions()
	var scales := asset.get_scales()
	var colors := asset.get_sh_dc_coefficients()
	var opacities := asset.get_opacity_logits()
	var header := "ply\nformat binary_little_endian 1.0\nelement vertex %d\n" % count
	for name in ["x", "y", "z", "f_dc_0", "f_dc_1", "f_dc_2", "opacity", "scale_0", "scale_1", "scale_2", "rot_0", "rot_1", "rot_2", "rot_3"]:
		header += "property float %s\n" % name
	header += "property int region_id\nend_header\n"
	_ply = "user://region_animation_%d.ply" % OS.get_process_id()
	var file := FileAccess.open(_ply, FileAccess.WRITE)
	if file == null:
		return null
	file.store_buffer(header.to_ascii_buffer())
	const SH_C0 := 0.28209479177387814 # A PLY stores the coefficient, the asset the coefficient times this.
	for i in range(count):
		for k in range(3):
			file.store_float(positions[3 * i + k])
		for k in range(3):
			file.store_float(colors[3 * i + k] / SH_C0)
		file.store_float(opacities[i])
		for k in range(3):
			file.store_float(log(scales[3 * i + k]))
		for value in [1.0, 0.0, 0.0, 0.0]:
			file.store_float(value)
		file.store_32((words[i] + 0x80000000) & 0xffff)
	file.close()
	var loader := PLYLoader.new()
	if loader.load_file(_ply) != OK:
		return null
	var world := GaussianSplatWorld.new()
	world.gaussian_data = loader.get_gaussian_data()
	var metadata := world.get_metadata()
	metadata["regions"] = asset.get_import_metadata()["regions"]
	world.set_metadata(metadata)
	if world.bake_hlod() != OK or not paged:
		return world if world.has_hlod_tree() else null
	_package = "user://region_animation_%d.gsplatworld" % OS.get_process_id()
	if world.save_hlod_paged(_package) != OK:
		return null
	return ResourceLoader.load(_package, "", ResourceLoader.CACHE_MODE_IGNORE)


func _build_scene(kind: String) -> bool:
	_scene = Node3D.new()
	get_root().add_child(_scene)
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color.WHITE
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	_scene.add_child(world_environment)
	_camera = Camera3D.new()
	_camera.fov = 45.0
	_scene.add_child(_camera)
	_camera.look_at_from_position(Vector3(0.0, 0.0, NEAR), Vector3.ZERO, Vector3.UP)
	_camera.make_current()
	var paged := kind == "paged world"
	var asset := _build_asset(PAGED_SPLATS_PER_BALL if paged else SPLATS_PER_BALL)
	if kind != "object":
		var world := _build_world(asset, paged)
		if world == null:
			return false
		_light = GaussianSplatWorld3D.new()
		_light.world = world
	else:
		_light = GaussianSplatNode3D.new()
		_light.splat_asset = asset
	_light.name = "Light"
	_scene.add_child(_light)

	var library := AnimationLibrary.new()
	library.add_animation("glow", _animation("Light:regions/red/emission", DIM_GLOW, RED_GLOW))
	library.add_animation("fade", _animation("Light:regions/red/opacity", 1.0, 0.0))
	_player = AnimationPlayer.new()
	_scene.add_child(_player)
	_player.root_node = _player.get_path_to(_scene)
	_player.add_animation_library("", library)
	return true


static func _animation(path: String, from: Variant, to: Variant) -> Animation:
	var animation := Animation.new()
	animation.length = 2.0 * RAMP
	animation.loop_mode = Animation.LOOP_LINEAR
	var track := animation.add_track(Animation.TYPE_VALUE)
	animation.track_set_path(track, NodePath(path))
	animation.track_insert_key(track, 0.0, from)
	animation.track_insert_key(track, RAMP, to)
	animation.track_insert_key(track, 2.0 * RAMP, from)
	return animation


# How far between the two keys the animation is at time t.
static func _fraction(t: float) -> float:
	var local := fposmod(t, 2.0 * RAMP)
	return local / RAMP if local <= RAMP else 2.0 - local / RAMP


func _frame() -> Image:
	await GsRuntimeReport.frame_drawn()
	return get_root().get_texture().get_image()


# Mean colour in the middle of each ball, as stored in the image, display-encoded.
func _balls(img: Image) -> Array[Color]:
	var result: Array[Color] = []
	for center in CENTERS:
		var at := Vector2i(_camera.unproject_position(center))
		var sum := Color(0, 0, 0, 0)
		for y in range(at.y - WINDOW, at.y + WINDOW):
			for x in range(at.x - WINDOW, at.x + WINDOW):
				sum += img.get_pixel(x, y)
		result.append(sum / float(4 * WINDOW * WINDOW))
	return result


# Largest change of any 8-bit channel between two images inside one ball's window.
func _pixel_change(a: Image, b: Image, ball: int) -> float:
	var at := Vector2i(_camera.unproject_position(CENTERS[ball]))
	var worst := 0.0
	for y in range(at.y - WINDOW, at.y + WINDOW):
		for x in range(at.x - WINDOW, at.x + WINDOW):
			var d := a.get_pixel(x, y) - b.get_pixel(x, y)
			worst = maxf(worst, maxf(absf(d.r), maxf(absf(d.g), absf(d.b))))
	return worst


# Frames until the three balls are there and the image stands still.
func _settle(label: String) -> Image:
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	var previous: Image = null
	var good := 0
	while good < SETTLE_FRAMES:
		var img := await _frame()
		if Time.get_ticks_msec() >= limit:
			_save(img, "unsettled")
			_found["unsettled_balls"] = str(_balls(img))
		if not _check(Time.get_ticks_msec() < limit, "%s: no %d equal frames in a row before the deadline" % [label, SETTLE_FRAMES]):
			return null
		var steady := previous != null
		var balls := _balls(img)
		for ball in range(3):
			steady = steady and _pixel_change(img, previous, ball) <= STILL_LIMIT
			steady = steady and maxf(balls[ball].r, maxf(balls[ball].g, balls[ball].b)) > 0.15
		good = good + 1 if steady else 0
		previous = img
	return previous


# Red of the red ball in the image for a point between the two keys. The keys are blended as authored, then the emission is
# added to the ball's own colour in linear light.
func _expected_red(fraction: float) -> float:
	var still := Color(_still[0].r, 0.0, 0.0).srgb_to_linear().r
	var full := Color(_still[0].r + _full_glow, 0.0, 0.0).srgb_to_linear().r
	var share := DIM_GLOW.lerp(RED_GLOW, fraction).srgb_to_linear().r / RED_GLOW.srgb_to_linear().r
	return Color(lerpf(still, full, share), 0.0, 0.0).linear_to_srgb().r


# How far the red ball is off, as a fraction of the change between the two keys.
func _glow_error(img: Image, t: float) -> float:
	return absf(_balls(img)[0].r - _expected_red(_fraction(t))) / (_expected_red(1.0) - _expected_red(0.0))


func _row_uploads() -> int:
	return int(_light.get_renderer().get_render_stats().get("hlod_instance_row_reuploads", -1))


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		return
	get_root().size = VIEW
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	ProjectSettings.set_setting("rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 16) # The paged world streams.
	for kind in ["object", "world", "paged world"]:
		if not _check(_build_scene(kind), "the scene with a splat %s cannot be built" % kind):
			return
		_found = {}
		var passed := await _judge_levels() if kind == "paged world" else await _judge_kind(kind)
		_metrics[kind] = _found
		if not passed:
			return
		_scene.queue_free()
		_light = null
		for i in range(3): # The renderer of the object is gone before the world takes its place.
			await process_frame
	for path in [_package, _ply, _ply + ".gsplatcache", _ply.get_basename() + ".gsplatcache"]:
		if FileAccess.file_exists(path):
			DirAccess.remove_absolute(ProjectSettings.globalize_path(path))
	_metrics["animated_regions_status"] = "passed"
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_report.emit_pass()
	quit(0)


func _stat(name: String) -> int:
	return int(_light.get_renderer().get_render_stats().get(name, -1))


func _look_from(distance: float) -> void:
	_camera.look_at_from_position(Vector3(0.0, 0.0, distance), Vector3.ZERO, Vector3.UP)


# The paged world, near and far. hlod_tau_px is the smallest power of two for which the far view takes a merged level: the
# error is three times as large near by, so the near view still takes the finest one.
func _judge_levels() -> bool:
	var total := 3 * PAGED_SPLATS_PER_BALL
	_look_from(NEAR * FAR_AWAY)
	var tau := 0.03125
	while tau < 64.0:
		_light.set("quality/hlod_tau_px", tau)
		if await _settle("far, tau %s" % tau) == null:
			return false
		if _stat("hlod_selected_parents") > 0:
			break
		tau *= 2.0
	var levels := {}
	for view in ["near", "far"]:
		_look_from(NEAR if view == "near" else NEAR * FAR_AWAY)
		_found = {}
		var passed := await _judge_kind("paged world")
		_found["selected_splats"] = _stat("hlod_selected_splats")
		_found["selected_parents"] = _stat("hlod_selected_parents")
		_found["colours"] = [_still[0], _still[1], _still[2], _full_glow]
		levels[view] = _found
		if not passed:
			_found = levels
			return false
	_found = levels
	_found["tau_px"] = tau
	var stats: Dictionary = _light.get_renderer().get_render_stats()
	if not _check(bool(stats.get("hlod_streaming", false)) and bool(stats.get("hlod_stream_paged", false)), "the paged world does not stream"):
		return false
	var near: Dictionary = levels["near"]
	var far: Dictionary = levels["far"]
	if not _check(near["selected_splats"] == total and near["selected_parents"] == 0 and far["selected_splats"] < total and far["selected_parents"] > 0,
			"near %d splats and %d merged nodes, far %d and %d, of %d splats" % [near["selected_splats"], near["selected_parents"], far["selected_splats"], far["selected_parents"], total]):
		return false
	for ball in range(3):
		var a: Color = near["colours"][ball]
		var b: Color = far["colours"][ball]
		var off := maxf(absf(a.r - b.r), maxf(absf(a.g - b.g), absf(a.b - b.b)))
		_found["%s_off" % NAMES[ball]] = off
		if not _check(off <= LEVEL_LIMIT, "the %s ball is off by %f on the merged level" % [NAMES[ball], off]):
			return false
	_found["glow_off"] = absf(near["colours"][3] - far["colours"][3])
	return _check(_found["glow_off"] <= LEVEL_LIMIT, "the full glow of the red ball is off by %f on the merged level" % _found["glow_off"])


func _judge_kind(kind: String) -> bool:
	var still := await _settle("startup")
	if still == null:
		return false
	_still = _balls(still)
	_found["class"] = _light.get_class()
	_found["world_draw_records"] = int(_light.get_renderer().get_render_stats().get("hlod_world_draw_records", -1))
	if not _check(_found["class"] == ("GaussianSplatNode3D" if kind == "object" else "GaussianSplatWorld3D") and (int(_found["world_draw_records"]) > 0) == (kind != "object"),
			"this is no splat %s: %s with %d records of a world" % [kind, _found["class"], _found["world_draw_records"]]):
		return false
	_found["route_hlod_active"] = bool(_light.get_renderer().get_render_stats().get("hlod_active", false))
	for name in NAMES:
		if not _check(_light.get_region_id(name) > 0 and "regions/%s/emission" % name in _light, "region %s has no property" % name):
			return false

	# The scale of the judge, through the method that existed before the properties.
	var override := GaussianSplatRegionOverride.new()
	override.emissive = RED_GLOW
	_light.set_region_override(_light.get_region_id("red"), override)
	var by_method := await _settle("glow by method")
	if by_method == null:
		return false
	_full_glow = _balls(by_method)[0].r - _still[0].r
	if not _check(_full_glow > 0.3, "set_region_override() does not light the red ball: %f" % _full_glow):
		return false
	_light.clear_region_override(_light.get_region_id("red"))
	if await _settle("glow cleared") == null:
		return false
	_light.set("regions/red/emission", RED_GLOW)
	var by_property := await _settle("glow by property")
	if by_property == null:
		return false
	for ball in range(3):
		if not _check(_pixel_change(by_method, by_property, ball) <= STILL_LIMIT, "method and property draw the %s ball differently" % NAMES[ball]):
			return false
		if ball > 0 and not _check(_pixel_change(still, by_property, ball) <= STILL_LIMIT, "the red glow reaches the %s ball" % NAMES[ball]):
			return false
	# The region keeps a value of its own, so giving the glow back changes one value and no entry.
	_light.set("regions/red/opacity", 1.0)
	if await _settle("glow and an opacity") == null:
		return false
	_light.set("regions/red/emission", null)
	var given_back := await _settle("glow given back")
	if given_back == null:
		return false
	if not _check(_pixel_change(still, given_back, 0) <= STILL_LIMIT, "the red ball still glows after its emission was given back"):
		return false
	_light.clear_region_override(_light.get_region_id("red"))
	if await _settle("glow property cleared") == null:
		return false

	# The animation.
	_player.play("glow")
	await _frame() # The first write creates the region's override; from here on only its value changes.
	var uploads := _row_uploads()
	var shots := {}
	var glow := []
	var errors := []
	var neighbour := 0.0
	var last_t := -1.0
	for i in range(JUDGED_FRAMES):
		var img := await _frame()
		var t := _player.current_animation_position
		if not _check(Time.get_ticks_msec() < _deadline, "deadline in frame %d" % i):
			return false
		if last_t >= 0.0 and not _check(absf(fposmod(t - last_t, 2.0 * RAMP) - STEP) < 1e-4, "frame %d is not one step of --fixed-fps 60" % i):
			return false
		last_t = t
		errors.append(_glow_error(img, t))
		glow.append(_fraction(t))
		for ball in [1, 2]:
			neighbour = maxf(neighbour, _pixel_change(still, img, ball))
		if not _check(errors[-1] <= GLOW_LIMIT, "frame %d: the red glow is off by %f of the full glow at t=%f" % [i, errors[-1], t]):
			return false
		if not _check(neighbour <= STILL_LIMIT, "frame %d: a neighbour region changed by %f" % [i, neighbour]):
			return false
		for wanted in [0.0, 0.3333, 0.6667, 1.0]:
			if absf(_fraction(t) - wanted) < 0.034 and not shots.has(wanted):
				shots[wanted] = img
	_found["judged_frames"] = JUDGED_FRAMES
	_found["glow_error_max"] = errors.max()
	_found["glow_range"] = [glow.min(), glow.max()]
	_found["neighbour_change_max"] = neighbour
	_found["row_uploads_while_animating"] = _row_uploads() - uploads
	if not _check(glow.max() - glow.min() > 0.9, "the judged frames do not cover the animation: %s" % [_found["glow_range"]]):
		return false
	if not _check(uploads >= 0 and _row_uploads() == uploads, "a changing colour rebuilt the instance rows %d times" % (_row_uploads() - uploads)):
		return false
	_save_contact_sheet(shots, "%s_%d" % [kind.replace(" ", "_"), roundi(_camera.position.z)])

	# Control: the same animation one frame late must be red in every frame.
	_player.pause()
	var clock := 0.0
	var late := []
	for i in range(CONTROL_FRAMES + 1):
		clock += STEP
		_player.seek(fposmod(clock - STEP, 2.0 * RAMP), true)
		var img := await _frame()
		if i > 0:
			late.append(_glow_error(img, clock))
	_found["control_late_error_min"] = late.min()
	if not _check(late.min() > GLOW_LIMIT, "control: a glow one frame late passes the judge: %f" % late.min()):
		return false

	# Opacity: the region leaves the image at its zero key and comes back.
	_player.stop()
	_light.set("regions/red/emission", null)
	_player.play("fade")
	_player.seek(RAMP, true)
	_player.pause()
	var gone := await _faded()
	if not _check(gone, "regions/red/opacity = 0 does not take the red ball out of the image"):
		return false
	_player.stop()
	_light.clear_all_region_overrides()
	if await _settle("fade cleared") == null:
		return false

	# Control: with the tracks disabled nothing changes, and the judge of the animation sees that it is missing.
	var animation := _player.get_animation("glow")
	animation.track_set_enabled(0, false)
	_player.play("glow")
	var change := 0.0
	var missed := 0
	for i in range(CONTROL_FRAMES):
		var img := await _frame()
		for ball in range(3):
			change = maxf(change, _pixel_change(still, img, ball))
		var t := _player.current_animation_position
		missed += 1 # Also at the dim key: it glows, and the image does not.
		if not _check(_glow_error(img, t) > GLOW_LIMIT, "control: the judge accepts frame %d although the track is disabled" % i):
			return false
	_found["control_disabled_change_max"] = change
	_found["control_disabled_judged"] = missed
	if not _check(change <= STILL_LIMIT, "control: the image changed by %f although the track is disabled" % change):
		return false
	if not _check(missed == CONTROL_FRAMES, "control: only %d frames could tell a disabled track" % missed):
		return false
	_player.stop()
	animation.track_set_enabled(0, true) # The paged world is judged again from farther away.
	return true


func _faded() -> bool:
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	while Time.get_ticks_msec() < limit:
		var balls := _balls(await _frame())
		if maxf(balls[0].r, maxf(balls[0].g, balls[0].b)) < 0.02 and absf(balls[1].r - _still[1].r) < 0.005:
			return true
	return false


func _save(img: Image, name: String) -> void:
	var dir := OS.get_environment("GODOTGS_REGION_ANIMATION_IMAGES")
	if not dir.is_empty():
		img.save_png(dir.path_join("splat_region_animation_%s.png" % name))


func _save_contact_sheet(shots: Dictionary, kind: String) -> void:
	var sheet := Image.create(VIEW.x * shots.size(), VIEW.y, false, Image.FORMAT_RGB8)
	var keys := shots.keys()
	keys.sort()
	for i in range(keys.size()):
		var img: Image = shots[keys[i]]
		img.convert(Image.FORMAT_RGB8)
		sheet.blit_rect(img, Rect2i(Vector2i.ZERO, VIEW), Vector2i(VIEW.x * i, 0))
	_found["contact_sheet_times"] = keys
	_save(sheet, "contact_sheet_" + kind)
