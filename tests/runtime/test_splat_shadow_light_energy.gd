extends SceneTree

# A light with shadows takes away the captured colour of splats only as far as the light is bright (#1860).
#
# A flat splat wall faces the camera. A box that only casts a shadow hangs between it and one light. Without ambient light,
# a shadowed splat shows what is left of its captured colour, so one pixel in the shadow gives the whole curve over the
# energy of the light. The oracle needs no picture from before:
#   - a light with energy 0, or with a black colour, changes nothing: the wall looks as if there were no light;
#   - the share that a shadow removes is never larger than the energy divided by REFERENCE, so nothing jumps near 0;
#   - more energy never gives a brighter shadow, and from REFERENCE on the shadow stays as it is;
#   - from REFERENCE on, a full shadow of a sun removes the captured colour completely, as it always did;
#   - shares are shares of linear light, as for the light on a mesh (#1861): half of 0.7 on the screen is 0.51;
#   - a lamp that fades out beside a sun changes no pixel by more than its own light: the sun's shadow does not jump;
#   - with direct_light_scale 1, the default, the shadow of a faint lamp beside a sun hardly darkens the wall either.
# The same for a sun, an omni lamp and a spot lamp, on a splat object with small splats and on a splat world with splats so
# large that the renderer takes the sun's shadow per pixel instead of per splat (the receiver grid in tile_binning.glsl).
# Everything but the last point runs with direct_light_scale 0.5, for which the limits were set: a lamp's own light grows with it.
#
# A second view checks the whole RGB image after switching off a previously active shadow.
# GODOTGS_SHADOW_ENERGY_IMAGES=<dir> writes images for a person to look at.
# Append -- keep-light-on to leave the light burning in the zero-energy image. The comparison must fail.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Splat Shadows Follow Light Energy"
const DIRECT := "rendering/gaussian_splatting/lighting/direct_light_scale"
const VIEW := Vector2i(256, 256)
const STARTUP_MSEC := 60_000
const TIMEOUT_MSEC := 240_000
const STEP := 1.01 / 255.0 # One 8-bit step of the picture.
const COLOR_STEP := 3.0 / 255.0 # The renderer keeps a lit splat's colour with six bits: 1/64 of its value, and a picture step.
const REFERENCE := 0.5 # GS_CAPTURED_LIGHT_REFERENCE_ENERGY in gs_lighting_common.glsl.
const ENERGIES := [0.0, 0.0005, 0.005, 0.05, 0.125, 0.25, 0.375, REFERENCE, 1.0, 4.0]
const SHADOW_AT := Vector2(0.0, 0.0) # On the wall, behind the box.
const LIT_AT := Vector2(-1.7, 0.0)

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"shadow_energy_status": "not_started", "curves": {}, "side_views": {}}
var _deadline := 0
var _failed := false
var _scene: Node3D
var _camera: Camera3D
var _paged_paths: Array[String] = []


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	if _failed:
		return
	_failed = true
	_metrics["shadow_energy_status"] = "failed"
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


# A wall of flat splats in the plane z = 0: `count` x `count`, `pitch` apart.
func _wall_positions(count: int, pitch: float) -> PackedVector3Array:
	var positions := PackedVector3Array()
	for y in range(count):
		for x in range(count):
			positions.append(Vector3((x - 0.5 * (count - 1)) * pitch, (y - 0.5 * (count - 1)) * pitch, 0.0))
	return positions


func _object() -> GaussianSplatNode3D:
	var points := _wall_positions(48, 0.085)
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colors := PackedFloat32Array()
	var opacities := PackedFloat32Array()
	for p in points:
		positions.append_array([p.x, p.y, p.z])
		scales.append_array([0.07, 0.07, 0.005])
		rotations.append_array([0.0, 0.0, 0.0, 1.0])
		colors.append_array([0.2, 0.2, 0.2])
		opacities.append(6.0)
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(opacities.size())
	asset.set_positions(positions)
	asset.set_scales(scales)
	asset.set_rotations(rotations)
	asset.set_sh_dc_coefficients(colors)
	asset.set_opacity_logits(opacities)
	var node := GaussianSplatNode3D.new()
	node.splat_asset = asset
	return node


# The large splats of the world, and small ones behind them that nobody sees: the renderer has room for the per-pixel shadow
# only when the number of visible splats is well away from a power of two (gs_shadow_grid_weight).
func _world() -> GaussianSplatWorld3D:
	var positions := _wall_positions(17, 0.25)
	var large := positions.size()
	for p in _wall_positions(52, 0.0625):
		positions.append(p + Vector3(0.0, 0.0, -0.5))
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	var sh := PackedFloat32Array()
	var normals := PackedVector3Array()
	for i in range(positions.size()):
		scales.append(Vector3(0.2, 0.2, 0.01) if i < large else Vector3(0.04, 0.04, 0.004))
		rotations.append(Quaternion())
		opacities.append(0.98)
		sh.append_array([0.9, 0.9, 0.9])
		normals.append(Vector3.BACK)
	var data := GaussianData.new()
	data.resize(positions.size())
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(sh)
	data.set_normals(normals)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if world.bake_hlod() != OK:
		return null
	var path := "user://shadow_energy_%d_%d.gsplatworld" % [OS.get_process_id(), Time.get_ticks_usec()]
	if world.save_hlod_paged(path) != OK:
		return null
	_paged_paths.append(path)
	var node := GaussianSplatWorld3D.new()
	node.set_auto_apply_on_ready(false)
	node.world = ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)
	node.set_hlod_tau_px(0.1) # The splats as they are, no merged ones.
	return node


func _light(kind: String) -> Light3D:
	var light: Light3D = {"sun": DirectionalLight3D, "omni": OmniLight3D, "spot": SpotLight3D}[kind].new()
	light.shadow_enabled = true
	light.position = Vector3(0.0, 0.0, 2.0) # All three shine along -Z, straight at the wall.
	if light is OmniLight3D:
		light.omni_range = 8.0
	elif light is SpotLight3D:
		light.spot_range = 8.0
		light.spot_angle = 60.0
		# LIT_AT is far from the middle of the cone. With the default falloff it adds only 0.018 there in linear light.
		light.spot_attenuation = 0.5
		light.spot_angle_attenuation = 0.1 # A flat cone up to its edge.
	return light


func _build_scene() -> void:
	_scene = Node3D.new()
	get_root().add_child(_scene)
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color.BLACK
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	_scene.add_child(world_environment)
	_camera = Camera3D.new()
	_camera.position = Vector3(0.0, 0.0, 3.0)
	_camera.fov = 65.0
	_scene.add_child(_camera)
	_camera.make_current()
	var blocker := MeshInstance3D.new()
	var box := BoxMesh.new()
	box.size = Vector3(1.8, 1.8, 0.1)
	blocker.mesh = box
	blocker.position = Vector3(0.0, 0.0, 0.5)
	blocker.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_SHADOWS_ONLY
	_scene.add_child(blocker)


# The view, once it stands still.
func _picture() -> Image:
	var previous: Image = null
	var equal := 0
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	while equal < 3:
		await GsRuntimeReport.frame_drawn()
		var img := get_root().get_texture().get_image()
		if img == null or img.is_empty() or img.get_size() != VIEW:
			_fail("missing or incorrectly sized wall image")
			return null
		equal = equal + 1 if previous != null and img.get_data() == previous.get_data() else 0
		previous = img
		if not _check(Time.get_ticks_msec() < limit, "the picture never stood still"):
			return null
	return previous


# Mean brightness of a small patch around a point of the wall.
func _brightness(img: Image, at: Vector2) -> float:
	var centre := Vector2i(_camera.unproject_position(Vector3(at.x, at.y, 0.0)))
	var sum := 0.0
	for y in range(-2, 3):
		for x in range(-2, 3):
			sum += img.get_pixel(centre.x + x, centre.y + y).g
	return sum / 25.0


# [in the shadow, beside it, the picture]
func _measure(label: String) -> Array:
	var img := await _picture()
	if img == null:
		return []
	var dir := OS.get_environment("GODOTGS_SHADOW_ENERGY_IMAGES")
	if not dir.is_empty():
		img.save_png(dir.path_join("shadow_energy_%s.png" % label))
	return [_brightness(img, SHADOW_AT), _brightness(img, LIT_AT), img]


# What is left on the screen of a brightness when its linear light is multiplied by `keep`.
func _kept(brightness: float, keep: float) -> float:
	return Color(0.0, Color(0.0, brightness, 0.0).srgb_to_linear().g * keep, 0.0).linear_to_srgb().g


# How far the darkest pixel of `img` lies below `keep` times the light of the same pixel of the wall without a light. Over the
# whole view, so the edge of the shadow counts, too: there the large splats take the shadow per pixel.
func _below(img: Image, plain: Image, keep: float) -> float:
	var kept := range(256).map(func(step): return _kept(step / 255.0, keep))
	var worst := 0.0
	for y in range(0, VIEW.y, 2):
		for x in range(0, VIEW.x, 2):
			worst = maxf(worst, kept[plain.get_pixel(x, y).g8] - img.get_pixel(x, y).g)
	return worst


func _run_light(receiver: String, kind: String, plain: Array) -> bool:
	var what := "%s, %s" % [receiver, kind]
	var light := _light(kind)
	_scene.add_child(light)
	var curve := []
	for energy in ENERGIES:
		light.light_energy = energy
		var seen := await _measure("%s_%s_%s" % [receiver, kind, energy])
		if seen.is_empty():
			return false
		curve.append(seen)
	_metrics["curves"][what] = curve.map(func(seen): return snappedf(seen[0], 0.0001))
	var baked: float = plain[0]
	if not _check(absf(curve[0][0] - baked) < STEP and absf(curve[0][1] - plain[1]) < STEP,
			"%s: a light with energy 0 changes the wall: %s, without the light %s" % [what, curve[0].slice(0, 2), plain.slice(0, 2)]):
		return false
	for i in range(ENERGIES.size()):
		var energy: float = ENERGIES[i]
		if i > 0 and not _check(curve[i][0] <= curve[i - 1][0] + STEP, "%s: the shadow gets brighter with more energy: %s" % [what, _metrics["curves"][what]]):
			return false
		var below := _below(curve[i][2], plain[2], 1.0 - energy / REFERENCE)
		if not _check(below < (STEP if energy == 0.0 else COLOR_STEP), "%s: at energy %s the shadow removes more than that share of the captured colour, by up to %.3f" % [what, energy, below]):
			return false
	# The light is on and its shadow is there, or the checks above would pass without either.
	var full: float = curve[ENERGIES.find(REFERENCE)][0]
	if not _check(curve[ENERGIES.find(1.0)][1] > plain[1] + 0.03, "%s: the light does not light the wall" % what):
		return false
	if kind == "sun" and not _check(full < STEP, "%s: at the reference energy a full shadow leaves %.3f of %.3f" % [what, full, baked]):
		return false
	var left := Color(0.0, full, 0.0).srgb_to_linear().g / Color(0.0, baked, 0.0).srgb_to_linear().g
	if not _check(full < 0.8 * baked, "%s: at the reference energy the shadow leaves %.3f of %.3f" % [what, full, baked]):
		return false
	if not _check(absf(curve[ENERGIES.find(0.5 * REFERENCE)][0] - _kept(baked, 0.5 + 0.5 * left)) < COLOR_STEP, "%s: half the energy does not remove half as much: %s" % [what, _metrics["curves"][what]]):
		return false
	if not _check(absf(curve[-1][0] - full) < STEP, "%s: above the reference energy the shadow changes: %s" % [what, _metrics["curves"][what]]):
		return false
	# The colour counts like the energy: black is off, and a tinted light counts by its strongest channel.
	light.light_energy = REFERENCE
	light.light_color = Color.BLACK
	var black := await _measure("%s_%s_black" % [receiver, kind])
	if black.is_empty() or not _check(absf(black[0] - baked) < STEP, "%s: a black light removes captured colour: %s of %.3f left" % [what, black.slice(0, 2), baked]):
		return false
	light.light_color = Color(1.0, 0.8, 0.6)
	var warm := await _measure("%s_%s_warm" % [receiver, kind])
	if warm.is_empty() or not _check(absf(warm[0] - full) < STEP, "%s: a warm light removes %s, a white one leaves %.3f" % [what, warm.slice(0, 2), full]):
		return false
	light.light_energy = 1.0
	light.light_color = Color.WHITE
	light.shadow_opacity = 0.5
	var pale := await _measure("%s_%s_opacity" % [receiver, kind])
	if pale.is_empty() or not _check(pale[0] > full + 0.1 * baked and pale[1] > plain[1] + 0.03, "%s: shadow opacity 0.5 gives %s, opacity 1 gives %.3f" % [what, pale.slice(0, 2), full]):
		return false
	light.shadow_opacity = 1.0
	# A negative light takes light away where it shines. In its shadow the wall keeps its own colour, as a mesh would.
	light.light_negative = true
	var negative := await _measure("%s_%s_negative" % [receiver, kind])
	if negative.is_empty() or not _check(absf(negative[0] - baked) < STEP and negative[1] < plain[1] - 0.03, "%s: negative light: %s, without a light %s" % [what, negative.slice(0, 2), plain.slice(0, 2)]):
		return false
	light.free()
	return await _side_view(receiver, kind)


# Switch the same white light from lit to shadowed to zero, then remove it.
# The two last pictures must agree even at the edge of the former shadow.
func _side_view(receiver: String, kind: String) -> bool:
	var label := "%s_%s_side" % [receiver, kind]
	var original := _camera.transform
	_camera.look_at_from_position(Vector3(1.5, 0.0, 3.0), Vector3.ZERO)
	var light := _light(kind)
	light.light_energy = 1.0
	light.shadow_enabled = false
	_scene.add_child(light)
	var lit := await _measure(label + "_lit")
	light.shadow_enabled = true
	var shadow := await _measure(label + "_shadow")
	if not OS.get_cmdline_user_args().has("keep-light-on"):
		light.light_energy = 0.0
	var zero := await _measure(label + "_zero")
	light.free()
	var removed := await _measure(label + "_removed")
	_camera.transform = original
	if lit.is_empty() or shadow.is_empty() or zero.is_empty() or removed.is_empty():
		return false
	var off: Image = zero[2]
	var absent: Image = removed[2]
	var delta := 0.0
	for y in VIEW.y:
		for x in VIEW.x:
			var diff := off.get_pixel(x, y) - absent.get_pixel(x, y)
			delta = maxf(delta, maxf(absf(diff.r), maxf(absf(diff.g), absf(diff.b))))
	_metrics["side_views"][label] = {"lit": lit[0], "shadow": shadow[0], "zero": zero[0],
			"removed": removed[0], "zero_removed_max_rgb": delta}
	return (_check(removed[0] > 0.5 and removed[1] > 0.5, "%s: missing wall" % label)
			and _check(lit[0] > removed[0] + 0.03 and shadow[1] > removed[1] + 0.03, "%s: missing direct light" % label)
			and _check(shadow[0] < 0.8 * removed[0], "%s: missing box shadow" % label)
			and _check(delta < STEP, "%s: energy zero differs from removed light by %.4f" % [label, delta]))


# The world is here for the per-pixel shadow of large splats, which the renderer uses only under a single sun. So a second,
# dark sun must change the edge of the shadow, or the world case would test nothing of its own.
func _check_shadow_per_pixel() -> bool:
	var sun := _light("sun")
	sun.light_energy = 0.5 * REFERENCE
	_scene.add_child(sun)
	var one := await _measure("world_per_pixel")
	var dark := DirectionalLight3D.new()
	dark.light_energy = 0.0
	_scene.add_child(dark)
	var two := await _measure("world_per_splat")
	sun.free()
	dark.free()
	if one.is_empty() or two.is_empty():
		return false
	var change := _difference(one[2], two[2])
	_metrics["per_pixel_edge_change"] = change
	return _check(change > 2.0 * COLOR_STEP, "world: the sun's shadow is not taken per pixel (edge change %.3f)" % change)


# Two suns and a lamp with the same shadow: the strongest one counts, so a further light never makes the shadow brighter.
func _run_several(receiver: String, plain: Array) -> bool:
	var suns: Array[Light3D] = [_light("sun"), _light("sun")]
	var lamp := _light("omni")
	for light in suns + [lamp]:
		_scene.add_child(light)
	suns[0].light_energy = 0.5 * REFERENCE
	suns[1].light_energy = 0.0
	lamp.light_energy = 0.0
	var one := await _measure("%s_several_one" % receiver)
	suns[1].light_energy = 0.25 * REFERENCE
	lamp.light_energy = 0.5 * REFERENCE
	var three := await _measure("%s_several_three" % receiver)
	suns[1].light_energy = REFERENCE
	var strong := await _measure("%s_several_strong" % receiver)
	for light in suns + [lamp]:
		light.free()
	if one.is_empty() or three.is_empty() or strong.is_empty():
		return false
	_metrics["curves"][receiver + ", several"] = [one, three, strong].map(func(seen): return snappedf(seen[0], 0.0001))
	return (_check(absf(one[0] - _kept(plain[0], 0.5)) < COLOR_STEP, "%s: a sun of half the reference energy beside dark lights leaves %s of %s" % [receiver, one.slice(0, 2), plain.slice(0, 2)])
			and _check(absf(three[0] - one[0]) < STEP, "%s: weaker lights change the shadow from %s to %s" % [receiver, one.slice(0, 2), three.slice(0, 2)])
			and _check(strong[0] < STEP, "%s: the stronger sun leaves %s in its shadow" % [receiver, strong.slice(0, 2)]))


# How far two pictures differ at most.
func _difference(a: Image, b: Image) -> float:
	return maxf(_below(a, b, 1.0), _below(b, a, 1.0))


# A lamp that fades out beside a full sun, both with the shadow of the box. The last bit of the lamp must not change more
# than its own light: neither the shadow of the lamp nor the edge of the sun's shadow may jump when the lamp reaches 0.
func _run_lamp_beside_sun(receiver: String) -> bool:
	var sun := _light("sun")
	sun.rotation = Vector3(-0.35, 0.45, 0.0)
	_scene.add_child(sun)
	var alone := await _measure("%s_lamp_none" % receiver)
	if alone.is_empty():
		return false
	for kind in ["omni", "spot"]:
		var lamp := _light(kind)
		lamp.position = Vector3(-0.8, 0.5, 2.0)
		lamp.rotation = Vector3(-0.2, -0.35, 0.0)
		_scene.add_child(lamp)
		var changes := []
		for energy in [0.0, 0.0001, 0.01, REFERENCE]:
			lamp.light_energy = energy
			var seen := await _measure("%s_lamp_%s_%s" % [receiver, kind, energy])
			if seen.is_empty():
				return false
			changes.append(_difference(seen[2], alone[2]))
		lamp.free()
		_metrics["curves"]["%s, %s beside a sun" % [receiver, kind]] = changes.map(func(change): return snappedf(change, 0.0001))
		if not (_check(changes[0] < STEP, "%s: a %s lamp with energy 0 beside a sun changes the picture by %.3f" % [receiver, kind, changes[0]])
				and _check(changes[1] < COLOR_STEP, "%s: a %s lamp with energy 0.0001 beside a sun changes the picture by %.3f" % [receiver, kind, changes[1]])
				and _check(changes[2] < 0.01 / REFERENCE + COLOR_STEP, "%s: a %s lamp with energy 0.01 beside a sun changes the picture by %.3f" % [receiver, kind, changes[2]])
				and _check(changes[3] > 0.1, "%s: the %s lamp beside the sun does nothing (%.3f)" % [receiver, kind, changes[3]])):
			return false
	sun.free()
	return true


# The shadow of a faint lamp beside a sun, with the default direct_light_scale.
# A lamp can make a pixel darker than the picture without the lamp only through the captured colour that its shadow removes,
# and that is what #1860 is about. The lamp with against without its shadow would also count the lamp's own light, up to 0.055
# where the wall lies in the sun's shadow and is black.
func _run_faint_lamp_shadow(receiver: String) -> bool:
	_set_light_scale(1.0)
	var sun := _light("sun")
	sun.rotation = Vector3(-0.35, 0.45, 0.0)
	_scene.add_child(sun)
	var alone := await _measure("%s_faint_none" % receiver)
	if alone.is_empty():
		return false
	for kind in ["omni", "spot"]:
		var what := "%s, %s beside a sun at light scale 1" % [receiver, kind]
		var lamp := _light(kind)
		lamp.position = Vector3(-0.8, 0.5, 2.0)
		lamp.rotation = Vector3(-0.2, -0.35, 0.0)
		_scene.add_child(lamp)
		var removed := []
		for energy in [0.0, 0.0001, 0.01, REFERENCE]:
			lamp.light_energy = energy
			var seen := await _measure("%s_faint_%s_%s" % [receiver, kind, energy])
			if seen.is_empty():
				return false
			removed.append(_below(seen[2], alone[2], 1.0))
			if energy == 0.0 and not _check(_difference(seen[2], alone[2]) < STEP, "%s: energy 0 changes the picture" % what):
				return false
		lamp.free()
		_metrics["curves"][what + ", removed"] = removed.map(func(value): return snappedf(value, 0.0001))
		if not (_check(removed[1] < STEP, "%s: the shadow at energy 0.0001 darkens the wall by %.3f" % [what, removed[1]])
				and _check(removed[2] < 0.016, "%s: the shadow at energy 0.01 darkens the wall by %.3f" % [what, removed[2]])
				and _check(removed[3] > 0.1, "%s: the lamp has no shadow at the reference energy (%.3f)" % [what, removed[3]])):
			return false
	sun.free()
	_set_light_scale(0.5)
	return true


func _set_light_scale(scale: float) -> void:
	ProjectSettings.set_setting(DIRECT, scale)
	ProjectSettings.emit_signal("settings_changed")


func _run_receiver(receiver: String, wall: Node3D) -> bool:
	if not _check(wall != null, "%s: the wall could not be built" % receiver):
		return false
	_scene.add_child(wall)
	if wall is GaussianSplatWorld3D:
		wall.apply_world()
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	var plain := []
	while true:
		plain = await _measure(receiver + "_plain")
		if plain.is_empty() or not _check(Time.get_ticks_msec() < limit, "%s: the wall was not in the image in time: %s" % [receiver, plain.slice(0, 2)]):
			return false
		if plain[0] > 0.5 and plain[1] > 0.5:
			break
	for kind in ["sun", "omni", "spot"]:
		if not await _run_light(receiver, kind, plain):
			return false
	if not await _run_several(receiver, plain):
		return false
	if not await _run_lamp_beside_sun(receiver):
		return false
	if not await _run_faint_lamp_shadow(receiver):
		return false
	if wall is GaussianSplatWorld3D and not await _check_shadow_per_pixel():
		return false
	wall.queue_free()
	await process_frame
	return true


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		return
	get_root().size = VIEW
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	ProjectSettings.set_setting("rendering/gaussian_splatting/animation/wind_enabled", false)
	_set_light_scale(0.5)
	_build_scene()
	if not await _run_receiver("object", _object()):
		return
	if not await _run_receiver("world", _world()):
		return
	if not _check(_metrics["side_views"].size() == 6, "missing side views for the two walls and three lights"):
		return
	_scene.queue_free()
	var limit := Time.get_ticks_msec() + 20_000
	while not _paged_paths.is_empty() and Time.get_ticks_msec() < limit:
		await GsRuntimeReport.frame_drawn()
		if DirAccess.remove_absolute(ProjectSettings.globalize_path(_paged_paths[-1])) == OK:
			_paged_paths.pop_back()
	if not _check(_paged_paths.is_empty(), "a paged world file was not released"):
		return
	_metrics["shadow_energy_status"] = "passed"
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_report.emit_pass()
	quit(0)
