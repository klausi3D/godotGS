extends SceneTree

# Transparent objects and splats in one picture (#1859): a transparent object in front of splats blends over them, and one
# behind solid splats stays hidden.
#
# The oracle is an ordinary opaque mesh wall with the colour of the splat wall, in the same place: Godot itself draws the
# transparent object over it or hides it. The splat wall must give the same colour. For an object behind the splats the oracle
# is an opaque quad in its place with the colour that it has over the background: the splat raster stops at 99.5 % coverage,
# so a little of what is behind solid splats always shines through, and soft splats show much of it. Every case also runs with
# MSAA, TAA and FSR2, because the splats join the scene in a different buffer there.
#
# An object whose bounds do not tell on which side of the splats it is ("loose") is sorted per pixel, which goes through other
# code; so is an object between two splat walls.
#
# A picture with a transparent object somewhere beside the splats must have exactly the same splats, meshes in front of
# them and meshes behind them as a picture without one: the renderer composites the splats at another moment then, and that
# must not show.
#
# A view that is smaller than the one before it, or than another view of the same world, is rastered into a part of a larger grid
# (#1873). The same objects must look the same there, away from the centre of the picture, too.
#
# Every mode also says which raster drew the splats: on a GPU that must be the compute raster. And no view may fall back to the
# old order, in which the splats go over the objects around them: the renderer counts that, and names the reason.
#
# SSIL lights meshes with a copy of the last picture. Whether that copy has the splats must not depend on a transparent object.
#
# When a texture for the order cannot be made, the splats go over the transparent objects, in the same picture and in all that
# follow, with one try and one count. Each of the textures fails once here.
#
# The textures for the order belong to the memory budget of the splats. In a budget without room for them, the pool of a streamed
# world becomes smaller. The world never goes dark for them, the budget is never exceeded, and glass that comes and goes does
# not rebuild the pool. If the smallest pool leaves no room, the old order stays, with the reason.
#
# GODOTGS_TRANSPARENT_ORDER_IMAGES=<dir> writes images for a person to look at. GODOTGS_TRANSPARENT_ORDER_ONLY=<mode> runs one
# mode only (plain, held_grid, msaa, taa, fsr2, ssil, texture_failure, budget, transparent_background, two_views): a software renderer does not finish all of them in time.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Transparent Objects And Splats"
const VIEW := Vector2i(256, 256)
const TIMEOUT_MSEC := 240_000
const STARTUP_MSEC := 60_000
const SETTLE_FRAMES := 6 # A lower bound: the picture must also stand still.
const TEMPORAL_FRAMES := 24 # TAA and FSR2 keep a history of earlier frames.
const SAME := 0.02 # The limit of #1859, per channel.
const CENTER := Vector2i(128, 128)
# Points on the glass, given for the view of 256 pixels, and off its centre.
const ON_GLASS: Array[Vector2i] = [Vector2i(128, 128), Vector2i(104, 104), Vector2i(152, 104), Vector2i(104, 152), Vector2i(152, 152)]
const SMALL_VIEW := Vector2i(160, 160)
const BESIDE := 48 # The transparent object beside the splats covers columns left of this one only.
const RETRY_MSEC := 60_000 # RetryHold::HOLD_MSEC: a view without a texture tries again after this time.
const BUDGET_VIEW := Vector2i(1024, 1024) # The textures take 20 MiB there.
const BUDGET_OTHER_VIEW := Vector2i(1152, 648) # Does not hold BUDGET_VIEW, so that needs a grid of its own.
const BUDGET_ROUNDED_VIEWS: Array[Vector2i] = [Vector2i(1280, 800), Vector2i(1920, 1080)] # The admission prices 1280x896 and 1920x1152.
const BUDGET_WALL := 512 # Splats in a row.
const BUDGET_ROOMY_MB := 1024
const BUDGET_TOGGLE_MSEC := 30_000
const PATCH := 4 # Half size in pixels: the average takes the dither of the splat raster out.

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"transparent_order_status": "not_started", "colors": {}}
var _failures: Array[String] = []
var _deadline := 0
var _temporal := false
var _scene: Node3D
var _viewport: Viewport
var _camera: Camera3D
var _environment: Environment
var _splats: GaussianSplatNode3D
var _wall: MeshInstance3D
var _extras: Array[Node] = []
var _forced_fallbacks := 0 # Those that _run_texture_failure() asked for.
var _order := {} # The renderer's counts of the ordering, for the whole process, after the last picture.


func _init() -> void:
	call_deferred("_run")


func _finish() -> void:
	_metrics["order"] = _order
	_check(int(_order.get("transparent_order_sorted_views_total", 0)) > 0, "forcing premise: no view was sorted")
	_check(int(_order.get("transparent_order_fallbacks_total", -1)) == _forced_fallbacks, "a view fell back to the old order: %s" % [_order.get("transparent_order_fallbacks_by_reason", "no count")])
	var passed := _failures.is_empty()
	_metrics["transparent_order_status"] = "passed" if passed else "failed"
	_metrics["failures"] = _failures
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	if passed:
		_report.emit_pass()
	else:
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, "; ".join(_failures)])
	quit(0 if passed else 1)


# Collects every failure: which of the cases are wrong says more than the first of them.
func _check(condition: bool, reason: String) -> bool:
	if condition:
		_report.ok()
	else:
		_failures.append(reason)
	return condition


# A wall of round splats, `half` metres to each side, facing the camera. `opacity` is that of one splat.
func _splat_wall(half: float, opacity: float, spacing: float) -> GaussianSplatAsset:
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colors := PackedFloat32Array()
	var opacities := PackedFloat32Array()
	var steps := int(round(half / spacing))
	for y in range(-steps, steps + 1):
		for x in range(-steps, steps + 1):
			positions.append_array([x * spacing, y * spacing, 0.0])
			scales.append_array([spacing, spacing, 0.002])
			rotations.append_array([0.0, 0.0, 0.0, 1.0])
			colors.append_array([1.2, -1.2, -0.4])
			opacities.append(log(opacity / (1.0 - opacity)))
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(opacities.size())
	asset.set_positions(positions)
	asset.set_scales(scales)
	asset.set_rotations(rotations)
	asset.set_sh_dc_coefficients(colors)
	asset.set_opacity_logits(opacities)
	return asset


func _unshaded(color: Color) -> StandardMaterial3D:
	var material := StandardMaterial3D.new()
	material.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	material.albedo_color = color
	if color.a < 1.0:
		material.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA
	return material


func _shader(code: String) -> ShaderMaterial:
	var material := ShaderMaterial.new()
	material.shader = Shader.new()
	material.shader.code = "shader_type spatial;\nrender_mode unshaded, blend_mix;\n" + code
	return material


func _quad(material: Material, at: Vector3, size: Vector2) -> MeshInstance3D:
	var node := MeshInstance3D.new()
	var mesh := QuadMesh.new()
	mesh.size = size
	mesh.material = material
	node.mesh = mesh
	node.position = at
	return node


func _glass(z: float, always_depth := false) -> MeshInstance3D:
	var material := _unshaded(Color(0.0, 1.0, 0.0, 0.5))
	if always_depth:
		material.depth_draw_mode = BaseMaterial3D.DEPTH_DRAW_ALWAYS
	return _quad(material, Vector3(0.0, 0.0, z), Vector2(1.0, 1.0))


# The same object with bounds that reach through the splats.
func _loose(node: GeometryInstance3D) -> GeometryInstance3D:
	node.custom_aabb = AABB(Vector3(-3, -3, -3), Vector3(6, 6, 6))
	return node


# One particle that stands still.
func _particles(z: float) -> GPUParticles3D:
	var node := GPUParticles3D.new()
	node.amount = 1
	node.lifetime = 600.0
	node.explosiveness = 1.0
	node.fixed_fps = 0
	node.visibility_aabb = AABB(Vector3(-2, -2, -2), Vector3(4, 4, 4))
	var process := ParticleProcessMaterial.new()
	process.gravity = Vector3.ZERO
	process.initial_velocity_min = 0.0
	process.initial_velocity_max = 0.0
	node.process_material = process
	var mesh := QuadMesh.new()
	mesh.material = _unshaded(Color(0.0, 1.0, 0.0, 0.5))
	node.draw_pass_1 = mesh
	node.position = Vector3(0.0, 0.0, z)
	return node


func _show(splats: bool, wall: bool, extras: Array) -> void:
	for node in _extras:
		_scene.remove_child(node)
		node.queue_free()
	_extras.assign(extras)
	for node in _extras:
		_scene.add_child(node)
	_splats.visible = splats
	_wall.visible = wall


func _picture() -> Image:
	var previous: Image = null
	var equal := 0
	var frames := 0
	var needed := TEMPORAL_FRAMES if _temporal else SETTLE_FRAMES
	while frames < needed or (equal < 3 and not _temporal):
		await GsRuntimeReport.frame_drawn()
		var img := _viewport.get_texture().get_image()
		equal = equal + 1 if previous != null and img.get_data() == previous.get_data() else 0
		previous = img
		frames += 1
		if is_instance_valid(_splats) and _splats.get_renderer() != null:
			var stats := _splats.get_renderer().get_render_stats()
			for key: String in stats:
				if key.begins_with("transparent_order"):
					_order[key] = stats[key]
		if Time.get_ticks_msec() > _deadline:
			_check(false, "the picture never stood still")
			return previous
	return previous


func _color(img: Image, at := CENTER) -> Color:
	var scale := Vector2(img.get_size()) / Vector2(VIEW)
	var c := Vector2i(Vector2(at) * scale)
	var sum := Color(0, 0, 0, 0)
	for y in range(-PATCH, PATCH):
		for x in range(-PATCH, PATCH):
			sum += img.get_pixel(c.x + x, c.y + y)
	return sum / (4.0 * PATCH * PATCH)


func _apart(a: Color, b: Color) -> float:
	return maxf(maxf(absf(a.r - b.r), absf(a.g - b.g)), maxf(absf(a.b - b.b), absf(a.a - b.a)))


func _text(c: Color) -> Array:
	return [snappedf(c.r, 0.001), snappedf(c.g, 0.001), snappedf(c.b, 0.001), snappedf(c.a, 0.001)]


func _save(img: Image, name: String) -> void:
	var dir := OS.get_environment("GODOTGS_TRANSPARENT_ORDER_IMAGES")
	if not dir.is_empty():
		img.save_png(dir.path_join("transparent_order_%s.png" % name))


# The same extra objects with the splat wall and with the mesh wall: the colour at the centre must be the same.
func _like_mesh(label: String, make_extras: Callable) -> void:
	_show(true, false, make_extras.call())
	var splat_image := await _picture()
	_show(false, true, make_extras.call())
	var mesh_image := await _picture()
	_save(splat_image, label + "_splats")
	_save(mesh_image, label + "_mesh")
	var splat := _color(splat_image)
	var mesh := _color(mesh_image)
	_metrics["colors"][label] = {"splats": _text(splat), "mesh": _text(mesh)}
	_check(_apart(splat, mesh) <= SAME, "%s: %s with splats, %s with a mesh" % [label, _text(splat), _text(mesh)])


# Which raster drew the last picture. A software renderer has no compute raster.
func _check_raster(mode: String) -> void:
	var profile: Dictionary = _splats.get_renderer().get_runtime_diagnostic_snapshot().get("raster_profile", {})
	var expected := "fragment" if RenderingServer.get_video_adapter_type() == RenderingDevice.DEVICE_TYPE_CPU else "compute"
	var path := str(profile.get("raster_path", "unknown"))
	_metrics["raster_path_" + mode] = path
	_check(path == expected, "%s: the %s raster drew the splats, not the %s one" % [mode, path, expected])


# Whether the last picture was drawn into a part of a larger grid. Without it the cases for that prove nothing.
func _check_held_grid(label: String) -> void:
	var stats := _splats.get_renderer().get_render_stats()
	var grid: Vector2i = stats.get("hlod_resize_grid", Vector2i())
	_metrics[label + "_grid"] = str(grid)
	_check(grid == VIEW, "%s: forcing premise: the splats were drawn into a grid of %s, not of %s" % [label, grid, VIEW])


# Glass whose bounds do not tell its side, with splats and with what stands for them, at several points of the glass.
# `before` runs before each picture.
func _run_held_grid(mode: String, before: Callable) -> void:
	var cases := {
		"loose_glass_in_front": func() -> Array: return [_loose(_glass(1.0))],
		"loose_glass_behind": func() -> Array: return [_loose(_glass(-1.0))],
		"loose_depth_texture_in_front": func() -> Array: return [_loose(_quad(_shader(DEPTH_SHADER), Vector3(0, 0, 1), Vector2(1, 1)))],
	}
	for name: String in cases:
		var label := "%s_%s" % [mode, name]
		var behind := name.ends_with("behind")
		await before.call()
		_show(true, false, cases[name].call())
		var image := await _picture()
		_check_held_grid(label)
		_save(image, label + "_splats")
		await before.call()
		_show(behind, not behind, [_opaque_glass(-1.0)] if behind else cases[name].call())
		var expected := await _picture()
		_save(expected, label + "_expected")
		var wrong: Array = []
		for at in ON_GLASS:
			var got := _color(image, at)
			var want := _color(expected, at)
			if _apart(got, want) > SAME:
				wrong.append("%s: %s, not %s" % [at, _text(got), _text(want)])
		_metrics["colors"][label] = {"wrong_points": wrong}
		_check(wrong.is_empty(), "%s: %s" % [label, "; ".join(wrong)])


# Dynamic resolution: the smaller picture is drawn into the grid of the full one.
func _run_changed_resolution() -> void:
	if not await _calibrate("held_grid"):
		return
	await _run_held_grid("held_grid", func() -> void:
		get_root().scaling_3d_scale = 1.0
		await _picture()
		get_root().scaling_3d_scale = 0.67)
	# As dynamic resolution does it: another size every few frames, down and up again. The count of fallbacks judges it.
	_show(true, false, [_loose(_glass(1.0))])
	for step in 24:
		get_root().scaling_3d_scale = 0.5 + 0.05 * absi(step % 20 - 10)
		for frame in 1 + step % 3:
			await GsRuntimeReport.frame_drawn()
	get_root().scaling_3d_scale = 1.0
	await _picture()


# The largest difference of a channel between two pictures on the floor that _run_ssil() lights.
func _floor_apart(a: Image, b: Image) -> float:
	var most := 0.0
	for y in range(198, 236):
		for x in range(88, 168):
			var p := a.get_pixel(x, y)
			var q := b.get_pixel(x, y)
			most = maxf(most, maxf(absf(p.r - q.r), maxf(absf(p.g - q.g), absf(p.b - q.b))))
	return most


# A white wall lights the floor before it, red splats hang right in front of the wall, and a small pane far from both comes
# into view. The floor must not change. Two pictures of the same scene are the noise; one step of an 8-bit channel is allowed
# above it. That SSIL carries the color of what hangs there at all is shown with a red mesh in place of the splats.
func _run_ssil(mode: String) -> void:
	if not await _calibrate(mode):
		return
	_environment.ssil_enabled = true
	_environment.ssil_intensity = 2.0
	var white := _quad(_unshaded(Color.WHITE), Vector3(0, 0, -0.05), Vector2(2.4, 2.4))
	var floor_material := StandardMaterial3D.new()
	var ground := _quad(floor_material, Vector3(0, -1.2, 1.0), Vector2(4, 2.2))
	ground.rotation.x = -PI / 2.0
	_scene.add_child(white)
	_scene.add_child(ground)
	_show(false, false, [])
	var bare := await _picture()
	_show(false, true, [])
	var red_mesh := await _picture()
	_show(true, false, [])
	var without := await _picture()
	_show(true, false, [])
	var again := await _picture()
	_show(true, false, [_quad(_unshaded(Color(0.0, 1.0, 0.0, 0.5)), Vector3(-1.5, 1.3, 1.0), Vector2(0.2, 0.2))])
	var with_pane := await _picture()
	_save(without, mode + "_without_pane")
	_save(with_pane, mode + "_with_pane")
	var carried := _floor_apart(bare, red_mesh)
	var noise := _floor_apart(without, again)
	var change := _floor_apart(without, with_pane)
	_metrics[mode + "_floor"] = {"red_mesh": carried, "noise": noise, "pane": change}
	_check(carried > 0.1, "%s: forcing premise: a red mesh changes the floor by %.4f only" % [mode, carried])
	_check(_color(with_pane, Vector2i(25, 39)).g > 0.1, "%s: forcing premise: the pane is not in the picture" % mode)
	_check(noise <= 1.5 / 255.0, "%s: two pictures of the same scene differ by %.4f" % [mode, noise])
	_check(change <= noise + 1.5 / 255.0, "%s: a pane in view changes the light on the floor by %.4f (noise %.4f)" % [mode, change, noise])
	_environment.ssil_enabled = false
	white.queue_free()
	ground.queue_free()


# Two views of one world: the smaller one is always drawn into the grid of the larger one.
func _run_two_views() -> void:
	var views: Array[SubViewport] = []
	for size: Vector2i in [VIEW, SMALL_VIEW]:
		var view := SubViewport.new()
		view.size = size
		view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
		view.world_3d = World3D.new() if views.is_empty() else views[0].world_3d
		get_root().add_child(view)
		views.append(view)
	_viewport = views[0]
	_build(views[0])
	var camera := Camera3D.new()
	camera.fov = _camera.fov
	camera.position = _camera.position
	views[1].add_child(camera)
	camera.make_current()
	for view in views:
		_viewport = view
		var mode := "two_views_%d" % view.size.x
		if await _calibrate(mode):
			await _run_held_grid(mode, func() -> void: pass)
	_show(false, false, [])
	for view in views:
		view.queue_free()
	await process_frame


# A 50 % green quad over the black background as an opaque one. The scene is blended in linear light.
func _by_reason(reason: String) -> int:
	return int(_order.get("transparent_order_fallbacks_by_reason", {}).get(reason, -1))


func _fail_texture(texture: int) -> void: # Called by name: a program without test functions must still load this file.
	var hook := &"test_set_transparent_order_failing_texture"
	if _check(ClassDB.class_has_method("GaussianSplatRenderer", hook), "forcing premise: this program cannot make a texture fail"):
		ClassDB.class_call_static("GaussianSplatRenderer", hook, texture)


# One texture that cannot be made, in a new view. No picture may show anything but the old order, from the first one on.
func _run_texture_failure(label: String, texture: int, msaa: Viewport.MSAA, make_extras: Callable, make_old := Callable(), right := {}) -> void:
	var sub := SubViewport.new()
	sub.size = VIEW
	sub.own_world_3d = true
	sub.msaa_3d = msaa
	sub.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	get_root().add_child(sub)
	_viewport = sub
	_build(sub)
	if await _wait_for_splats(label):
		_show(true, false, make_old.call() if make_old.is_valid() else [])
		var old_order := await _picture()
		var tries := int(_order.get("transparent_order_texture_failures_total", -1))
		var before := _by_reason("texture_not_created")
		_fail_texture(texture)
		_show(true, false, make_extras.call())
		var wrong: Array = []
		for frame in 12:
			await GsRuntimeReport.frame_drawn()
			var apart := _count_apart(_viewport.get_texture().get_image(), old_order, SAME)
			if apart > 0:
				wrong.append("picture %d: %d pixels" % [frame, apart])
		_save(await _picture(), label)
		_check(wrong.is_empty(), "%s: not the old order: %s" % [label, "; ".join(wrong)])
		var failed := int(_order.get("transparent_order_texture_failures_total", -1)) - tries
		var counted := _by_reason("texture_not_created") - before
		_metrics[label] = {"tries": failed, "fallbacks": counted}
		_check(failed == 1, "%s: %d tries to make the texture, not one" % [label, failed])
		_check(counted >= 12, "%s: the reason was counted %d times in at least 12 pictures" % [label, counted])
		_forced_fallbacks += counted
		if not right.is_empty():
			await _check_new_try(label, old_order, tries + 1, right)
		# With memory again, a view of another size has the right order.
		_fail_texture(-1)
		sub.size = VIEW + Vector2i(32, 32)
		var again := await _picture()
		_forced_fallbacks += _by_reason("texture_not_created") - before - counted # Pictures before the new size arrived.
		_save(again, label + "_again")
		_check(_apart(_color(again), _color(old_order)) > 0.1, "%s: the object in front of the splats did not come back" % label)
	_fail_texture(-1)
	_show(false, false, [])
	sub.queue_free()
	await process_frame


func _run_texture_failures() -> void:
	var glass := func() -> Array: return [_loose(_glass(1.0))]
	var writes_depth := func() -> Array: return [_loose(_glass(1.0, true))]
	var reads_screen := func() -> Array: return [_quad(_shader("""
uniform sampler2D screen : hint_screen_texture, filter_nearest;
void fragment() { ALBEDO = texture(screen, SCREEN_UV).brg; }"""), Vector3(0, 0, 1), Vector2(1, 1))]
	# In the old order the splats lie over the glass, and a little of it shines through them: like an opaque pane behind them that
	# covers the same pixels. Glass that writes depth hides the splats behind it.
	var under := func() -> Array: return [_opaque_glass(-1.0, 1.5)]
	# In the order of gs_transparent_order::OrderTexture.
	await _run_texture_failure("failure_layer", 0, Viewport.MSAA_DISABLED, glass, under)
	await _run_texture_failure("failure_splat_depth", 1, Viewport.MSAA_DISABLED, glass, under)
	await _run_texture_failure("failure_gate", 2, Viewport.MSAA_DISABLED, glass, under)
	await _run_texture_failure("failure_screen", 3, Viewport.MSAA_DISABLED, reads_screen)
	var right := {}
	if await _makes_depth_copy(glass, writes_depth, right):
		await _run_texture_failure("failure_depth_copy", 4, Viewport.MSAA_DISABLED, writes_depth, func() -> Array: return [_opaque_glass(1.0)], right)
	await _run_texture_failure("failure_gate_msaa", 2, Viewport.MSAA_4X, glass, under)


# The memory is there again, and the view keeps its size: the old order for the rest of the minute, then the right one, with all
# textures that a view without a failure has.
func _check_new_try(label: String, old_order: Image, failures: int, right: Dictionary) -> void:
	var start := Time.get_ticks_msec() # After the failure: the minute is over at the latest RETRY_MSEC from here.
	_fail_texture(-1)
	var before := RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_TEXTURE_MEM_USED)
	var held := _count_apart(await _picture(), old_order, SAME)
	_check(held == 0, "%s: %d pixels are not the old order before the minute is over" % [label, held])
	while Time.get_ticks_msec() < start + RETRY_MSEC + 1000:
		await GsRuntimeReport.frame_drawn()
	var again := await _picture()
	_save(again, label + "_after_a_minute")
	var bytes := RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_TEXTURE_MEM_USED) - before
	var apart := _count_apart(again, right["picture"], SAME)
	_metrics[label + "_after_a_minute"] = {"bytes": bytes, "bytes_without_failure": right["bytes"], "pixels_apart": apart}
	_check(apart == 0, "%s: after a minute, %d pixels are not as without a failure" % [label, apart])
	_check(bytes >= right["bytes"], "%s: after a minute, %d bytes of textures, %d without a failure" % [label, bytes, right["bytes"]])
	_check(int(_order.get("transparent_order_texture_failures_total", -1)) == failures, "%s: the new try failed" % label)


func _set_budget(megabytes: int) -> void:
	ProjectSettings.set_setting("rendering/gaussian_splatting/hlod/route_vram_budget_mb", megabytes)
	ProjectSettings.emit_signal("settings_changed")


# A wall of small splats in a paged file: its pool can have any size.
func _streamed_wall(path: String) -> GaussianSplatWorld:
	var count := BUDGET_WALL * BUDGET_WALL
	var positions := PackedVector3Array()
	positions.resize(count)
	var scales := PackedVector3Array()
	scales.resize(count)
	scales.fill(Vector3(0.006, 0.006, 0.001))
	var rotations: Array[Quaternion] = []
	rotations.resize(count)
	rotations.fill(Quaternion())
	var opacities := PackedFloat32Array()
	opacities.resize(count)
	opacities.fill(0.98)
	var sh := PackedFloat32Array()
	sh.resize(count * 3)
	for i in range(count):
		positions[i] = Vector3(i % BUDGET_WALL - BUDGET_WALL / 2, i / BUDGET_WALL - BUDGET_WALL / 2, 0) / 256.0
		sh[i * 3] = 1.2
		sh[i * 3 + 1] = -1.2
		sh[i * 3 + 2] = -0.4
	var data := GaussianData.new()
	data.resize(count)
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(sh)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if world.bake_hlod() != OK or world.save_hlod_paged(path) != OK:
		return null
	return ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)


func _budget_view(resource: GaussianSplatWorld, megabytes: int, glass: bool, size := BUDGET_VIEW) -> GaussianSplatWorld3D:
	_set_budget(megabytes)
	var sub := SubViewport.new()
	sub.size = size
	sub.own_world_3d = true
	sub.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	get_root().add_child(sub)
	_viewport = sub
	_build(sub)
	_show(false, false, [_loose(_glass(1.0))] if glass else [])
	var world := GaussianSplatWorld3D.new()
	world.world = resource
	_scene.add_child(world)
	return world


func _close_budget_view() -> void:
	_show(false, false, [])
	_viewport.queue_free()
	for i in 6:
		await GsRuntimeReport.frame_drawn()


# Draws until `until` (called with the renderer's numbers) holds, at least `frames` pictures. In each of them the world is there
# and the budget holds. `loading`: the world may be missing until it is drawn for the first time.
func _budget_frames(label: String, world: GaussianSplatWorld3D, until: Callable, frames := 12, loading := false) -> Dictionary:
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	var stats := {}
	var dark := 0
	var over := 0
	var done := 0
	var drawn := 0
	while true:
		await GsRuntimeReport.frame_drawn()
		var img := _viewport.get_texture().get_image()
		stats = world.get_renderer().get_render_stats()
		var middle := img.get_pixelv(BUDGET_VIEW / 2)
		var beside := img.get_pixelv(BUDGET_VIEW / 2 + Vector2i(BUDGET_VIEW.x * 17 / 100, 0))
		var there := middle.r > 0.4 and beside.r > 0.4
		stats["glass_in_front"] = middle.g > 0.5
		loading = loading and not there
		if not loading:
			drawn += 1
			dark += 0 if there else 1
			done = done + 1 if there and until.call(stats) else 0
		over += 1 if int(stats["hlod_route_owned_bytes"]) > int(stats["hlod_budget_g_bytes"]) else 0
		if done >= frames:
			break
		if Time.get_ticks_msec() > limit:
			_check(false, "%s: not reached in time" % label)
			break
	_check(dark == 0, "%s: the world was missing in %d of %d pictures" % [label, dark, drawn])
	_check(over == 0, "%s: %d pictures over the budget" % [label, over])
	_check(int(stats["hlod_route_peak_bytes"]) <= int(stats["hlod_budget_g_bytes"]), "%s: %s bytes at most, the budget is %s" % [label, stats["hlod_route_peak_bytes"], stats["hlod_budget_g_bytes"]])
	var row := {"pictures": drawn}
	for key: String in stats:
		if key.begins_with("transparent_order"):
			_order[key] = stats[key]
		if key.begins_with("hlod_transparent_order") or key in ["glass_in_front", "hlod_budget_g_bytes", "hlod_budget_class_f_bytes", "hlod_budget_class_w_bytes", "hlod_route_live_bytes", "hlod_route_peak_bytes", "hlod_bundle_builds", "hlod_route_live_bytes_by_source"]:
			row[key] = stats[key]
	_metrics[label] = row
	return stats


# The smallest budget, in steps of `step`, with which the world is still drawn. 0: not found. The one below it refuses the world once,
# and it stays refused.
func _smallest_budget(resource: GaussianSplatWorld, from: int, step: int, size := BUDGET_VIEW) -> int:
	var smallest := 0
	var megabytes := from
	while megabytes > 0:
		var world := _budget_view(resource, megabytes, false, size)
		var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
		var drawn := 0
		var refused := 0
		while drawn < 12 and refused < 12:
			await GsRuntimeReport.frame_drawn()
			var there := _viewport.get_texture().get_image().get_pixelv(size / 2).r > 0.4
			drawn = drawn + 1 if there else 0
			refused = refused + 1 if not there and world.get_renderer().get_render_stats()["hlod_budget_admission"] == "refused" else 0
			if Time.get_ticks_msec() > limit:
				_check(false, "budget: neither drawn nor refused in time with %d MiB in a view of %s" % [megabytes, size])
				await _close_budget_view()
				return 0
		if refused >= 12:
			var back := 0
			for i in 120:
				await GsRuntimeReport.frame_drawn()
				back += 1 if world.get_renderer().get_render_stats()["hlod_budget_admission"] != "refused" else 0
			var refusals := int(world.get_renderer().get_render_stats()["hlod_budget_admission_refusals"])
			_check(back == 0 and refusals == 1, "budget: with %d MiB in a view of %s, the world was refused %d times and admitted again in %d of 120 pictures" % [megabytes, size, refusals, back])
		await _close_budget_view()
		if refused >= 12:
			return smallest
		smallest = megabytes
		megabytes -= step
	return 0


func _run_budget() -> void:
	var counted := _by_reason("route_budget_refused") + _by_reason("route_budget_waits")
	var path := "user://transparent_order_%d.gsplatworld" % OS.get_process_id()
	var resource := _streamed_wall(path)
	if _check(resource != null, "budget: the world could not be built"):
		var glass := func() -> Array: return [_loose(_glass(1.0))]
		var order_bytes := func(stats: Dictionary) -> int: return int(stats["hlod_route_live_bytes_by_source"].get("transparent_order", -1))
		var pixels := BUDGET_VIEW.x * BUDGET_VIEW.y
		var settled := func(stats: Dictionary) -> bool: return int(stats["hlod_route_retiring_bytes"]) == 0
		var sorted := func(stats: Dictionary) -> bool: return settled.call(stats) and stats["glass_in_front"]

		# With room, the pool stays.
		var world := _budget_view(resource, BUDGET_ROOMY_MB, false)
		var before := await _budget_frames("budget_roomy", world, settled, 60, true)
		_show(false, false, glass.call())
		var after := await _budget_frames("budget_roomy_glass", world, sorted)
		_check(after["hlod_bundle_builds"] == before["hlod_bundle_builds"], "budget_roomy_glass: the pool was rebuilt although the textures fit")
		# Color 8, depth 4 and gate 8 bytes per pixel, each once.
		_check(order_bytes.call(before) == 0 and order_bytes.call(after) >= pixels * 20 and order_bytes.call(after) < pixels * 24, "budget_roomy_glass: the route counts %d bytes for %d pixels" % [order_bytes.call(after), pixels])
		await _close_budget_view()

		# The tight budgets follow from this device: what the route takes without glass and half of the textures, and later the
		# smallest one that draws the world.
		var textures: int = order_bytes.call(after)
		var half := maxi(textures / 2 / 1048576, 1)
		var tight := ceili(int(before["hlod_route_live_bytes"]) / 1048576.0) + half
		_metrics["budget_tight_mb"] = tight

		# Without room, the pool becomes smaller while the world draws on.
		world = _budget_view(resource, tight, false)
		before = await _budget_frames("budget_tight", world, settled, 60, true)
		_show(false, false, glass.call())
		after = await _budget_frames("budget_tight_glass", world, sorted, 60)
		_check(int(after["hlod_transparent_order_pool_yields"]) == 1, "budget_tight_glass: forcing premise: the pool gave way %s times, not once" % after["hlod_transparent_order_pool_yields"])
		# Glass that comes and goes each second.
		var start := Time.get_ticks_msec()
		var on := true
		while Time.get_ticks_msec() < start + BUDGET_TOGGLE_MSEC:
			on = not on
			_show(false, false, glass.call() if on else [])
			var until := Time.get_ticks_msec() + 1000
			before = after
			after = await _budget_frames("budget_toggle", world, func(stats: Dictionary) -> bool: return Time.get_ticks_msec() >= until and (not on or sorted.call(stats)), 1)
			if not _check(after["hlod_bundle_builds"] == before["hlod_bundle_builds"], "budget_toggle: the pool was rebuilt"):
				break
		await _close_budget_view()

		# Glass in the first picture of the world.
		world = _budget_view(resource, tight, true)
		await _budget_frames("budget_first_picture", world, sorted, 60, true)
		await _close_budget_view()

		# Not even the smallest pool leaves room: with less than half of the textures less, the world itself does not fit.
		var smallest := await _smallest_budget(resource, tight, half)
		_metrics["budget_smallest_mb"] = smallest
		if _check(smallest > 0, "budget_refused: forcing premise: no budget is too small for the world"):
			world = _budget_view(resource, smallest, false)
			await _budget_frames("budget_refused_before", world, settled, 60, true)
			var refused := _by_reason("route_budget_refused")
			_show(false, false, glass.call())
			after = await _budget_frames("budget_refused", world, func(_stats: Dictionary) -> bool: return true, 30)
			_check(not after["glass_in_front"] and _by_reason("route_budget_refused") >= refused + 30, "budget_refused: refused in %d pictures" % (_by_reason("route_budget_refused") - refused))
			_check(int(after["hlod_transparent_order_refusals"]) == 1, "budget_refused: asked %s times, not once" % after["hlod_transparent_order_refusals"])
			_check(order_bytes.call(after) == 0, "budget_refused: textures although they were refused")
			await _close_budget_view()

			# Glass in the first picture, with room for the smallest pool and the textures, but not for the first pool beside them and what
			# still waits to be freed: the grid of the first pool, when the view had another shape. The textures are given up, and asked
			# for again when the pool stands and those bytes are free (#1949), not after RETRY_MSEC.
			world = _budget_view(resource, smallest + ceili(textures / 1048576.0) + half, true, BUDGET_OTHER_VIEW)
			var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
			while int(world.get_renderer().get_render_stats().get("hlod_bundle_builds", 0)) == 0 and Time.get_ticks_msec() < limit:
				await GsRuntimeReport.frame_drawn()
			_check(Time.get_ticks_msec() <= limit, "budget_given_up: forcing premise: the first pool was not built in time")
			_check(int(world.get_renderer().get_render_stats()["hlod_bundle_builds"]) == 1, "budget_given_up: forcing premise: the first pool was not built for the other shape")
			_viewport.size = BUDGET_VIEW
			start = Time.get_ticks_msec()
			after = await _budget_frames("budget_given_up", world, sorted, 60, true)
			_check(int(after["hlod_transparent_order_refusals"]) == 1, "budget_given_up: forcing premise: the textures were given up %s times, not once" % after["hlod_transparent_order_refusals"])
			_check(Time.get_ticks_msec() - start < RETRY_MSEC / 2, "budget_given_up: the glass was right after %d ms" % (Time.get_ticks_msec() - start))
			await _close_budget_view()

		# Views with other sides than the admission prices: a world is drawn or refused in them too (#2012).
		for size in BUDGET_ROUNDED_VIEWS:
			var from := tight + ceili((size.x * size.y - pixels) * 48 / 1048576.0)
			var least := await _smallest_budget(resource, from, half, size)
			_metrics["budget_smallest_mb_%dx%d" % [size.x, size.y]] = least
			_check(least > 0, "budget: forcing premise: no budget is too small for a view of %s" % size)
	_set_budget(0)
	DirAccess.remove_absolute(path)
	_forced_fallbacks += _by_reason("route_budget_refused") + _by_reason("route_budget_waits") - maxi(counted, 0)


# The copy of the depth cannot fail where nobody asks for it: without a failure, glass that writes depth costs one more texture.
func _makes_depth_copy(glass: Callable, writes_depth: Callable, right: Dictionary) -> bool:
	var sub := SubViewport.new()
	sub.size = VIEW
	sub.own_world_3d = true
	sub.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	get_root().add_child(sub)
	_viewport = sub
	_build(sub)
	var more := -1
	if await _wait_for_splats("failure_depth_copy_premise"):
		for i in 60: # Until the textures of the view before this one are freed.
			await GsRuntimeReport.frame_drawn()
		var without := RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_TEXTURE_MEM_USED)
		_show(true, false, glass.call())
		await _picture()
		var before := RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_TEXTURE_MEM_USED)
		_show(true, false, writes_depth.call())
		right["picture"] = await _picture()
		right["bytes"] = RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_TEXTURE_MEM_USED) - without
		more = RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_TEXTURE_MEM_USED) - before
	_show(false, false, [])
	sub.queue_free()
	await process_frame
	_metrics["failure_depth_copy_premise_bytes"] = more
	# Color 8, depth 4 and the copy 4 bytes per pixel, at least.
	_check(int(right.get("bytes", 0)) >= VIEW.x * VIEW.y * 16, "failure_depth_copy: forcing premise: the right order takes %s bytes of textures" % right.get("bytes", 0))
	return _check(more >= VIEW.x * VIEW.y * 4, "failure_depth_copy: not checked, no copy of the depth was made: %d bytes" % more)


func _opaque_glass(z: float, size := 1.0) -> MeshInstance3D:
	return _quad(_unshaded(Color(0, 0.5, 0).linear_to_srgb()), Vector3(0, 0, z), Vector2(size, size))


# A green object at `z`, behind the splat wall: the picture is the one with an opaque quad there.
func _like_opaque(label: String, z: float, make_extras: Callable) -> void:
	_show(true, false, make_extras.call())
	var image := await _picture()
	_show(true, false, [_opaque_glass(z)])
	var expected := _color(await _picture())
	_save(image, label + "_splats")
	var color := _color(image)
	_metrics["colors"][label] = {"transparent": _text(color), "opaque": _text(expected)}
	_check(_apart(color, expected) <= SAME, "%s: %s with a transparent object, %s with an opaque one" % [label, _text(color), _text(expected)])


func _wait_for_splats(viewport_label: String) -> bool:
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	_show(true, false, [])
	while true:
		await GsRuntimeReport.frame_drawn()
		var c := _color(_viewport.get_texture().get_image())
		if Time.get_ticks_msec() > limit:
			return _check(false, "%s: the splats were not in the image in time: %s" % [viewport_label, _text(c)])
		if c.r > 0.5 and c.g < 0.4 * c.r:
			return true
	return false


const DEPTH_SHADER := """
uniform sampler2D depth_texture : hint_depth_texture, filter_nearest;
void fragment() {
	vec4 view = INV_PROJECTION_MATRIX * vec4(SCREEN_UV * 2.0 - 1.0, texture(depth_texture, SCREEN_UV).r, 1.0);
	ALBEDO = vec3(clamp(-view.z / view.w / 10.0, 0.0, 1.0));
}"""


# The mesh wall gets the colour that the splat wall has in this viewport.
func _calibrate(mode: String) -> bool:
	if not await _wait_for_splats(mode):
		return false
	_show(true, false, [])
	var plain := await _picture()
	_save(plain, mode + "_plain")
	# The mesh wall gets the colour of the splat wall. A saturated wall and a green glass keep all three channels telling.
	var wall_color := _color(plain)
	wall_color.a = 1.0
	_wall.material_override = _unshaded(wall_color)
	_check_raster(mode)
	return true


# All cases in the current viewport configuration.
func _run_mode(mode: String) -> void:
	if not await _calibrate(mode):
		return
	await _like_mesh(mode + "_glass_in_front", func() -> Array: return [_glass(1.0)])
	await _like_opaque(mode + "_glass_behind", -1.0, func() -> Array: return [_glass(-1.0)])
	await _like_opaque(mode + "_glass_just_behind", -0.05, func() -> Array: return [_glass(-0.05)])
	await _like_mesh(mode + "_glass_on_both_sides", func() -> Array: return [_glass(1.0), _glass(-1.0)])
	await _like_mesh(mode + "_loose_glass_in_front", func() -> Array: return [_loose(_glass(1.0))])
	await _like_opaque(mode + "_loose_glass_behind", -1.0, func() -> Array: return [_loose(_glass(-1.0))])
	await _like_mesh(mode + "_particles_in_front", func() -> Array: return [_particles(1.0)])
	await _like_opaque(mode + "_particles_behind", -1.0, func() -> Array: return [_particles(-1.0)])
	await _like_mesh(mode + "_screen_texture_in_front", func() -> Array: return [_quad(_shader("""
uniform sampler2D screen : hint_screen_texture, filter_nearest;
void fragment() { ALBEDO = texture(screen, SCREEN_UV).brg; }"""), Vector3(0, 0, 1), Vector2(1, 1))])
	await _like_mesh(mode + "_depth_texture_in_front", func() -> Array: return [_quad(_shader(DEPTH_SHADER), Vector3(0, 0, 1), Vector2(1, 1))])
	await _like_mesh(mode + "_depth_writing_glass_in_front", func() -> Array: return [_glass(1.0, true)])
	await _like_opaque(mode + "_depth_writing_glass_behind", -1.0, func() -> Array: return [_glass(-1.0, true)])


# Meshes in front of the splats and behind them, with and without a transparent object beside them. The depth of field blurs
# by the scene depth after the transparent pass: it must not find the depth of the splats there.
func _run_untouched(mode: String) -> void:
	await _run_beside(mode)
	var sharp := await _picture()
	var blur := CameraAttributesPractical.new()
	blur.dof_blur_far_enabled = true
	blur.dof_blur_far_distance = 6.0
	blur.dof_blur_far_transition = 1.0
	_camera.attributes = blur
	await _run_beside(mode + "_blurred")
	await _run_beside(mode + "_blurred_depth_writing", true)
	_check((await _picture()).get_data() != sharp.get_data(), "%s: the depth of field does nothing" % mode)
	_camera.attributes = null


func _run_beside(mode: String, writes_depth := false) -> void:
	var meshes := func() -> Array:
		return [
			_quad(_unshaded(Color(0.1, 0.2, 0.9)), Vector3(-0.5, 0.3, 0.5), Vector2(0.6, 0.6)),
			_quad(_unshaded(Color(0.9, 0.8, 0.1)), Vector3(0.9, -0.6, -0.5), Vector2(1.6, 0.6))]
	_show(true, false, meshes.call())
	var without := await _picture()
	var glass := _glass(0.0, writes_depth)
	glass.mesh.size = Vector2(0.5, 1.0)
	glass.position.x = -1.9
	_show(true, false, meshes.call() + [glass])
	var with := await _picture()
	_save(with, mode + "_beside")
	# An object that writes depth is itself sharp, and the blur of its neighbours stops at it.
	var changed := _count_apart(without, with, 0.0, BESIDE + 24 if writes_depth else BESIDE)
	var seen := _count_apart(without, with, 0.1) - _count_apart(without, with, 0.1, BESIDE)
	_metrics["%s_beside" % mode] = {"glass_pixels": seen, "changed_pixels": changed}
	_check(seen > 500, "%s: the glass beside the splats is not in the picture" % mode)
	_check(changed == 0, "%s: a transparent object beside the splats changes %d other pixels" % [mode, changed])


# Pixels right of `from_column` that differ by more than `limit`.
func _count_apart(a: Image, b: Image, limit: float, from_column := 0) -> int:
	var count := 0
	for y in range(VIEW.y):
		for x in range(from_column, VIEW.x):
			count += 1 if _apart(a.get_pixel(x, y), b.get_pixel(x, y)) > limit else 0
	return count


# With MSAA, a mesh edge in front of a nearly opaque transparent object has samples of both. Splats elsewhere in the picture,
# or a hidden splat object, must not change them.
func _run_mesh_edges(mode: String) -> void:
	_environment.background_color = Color(1, 1, 1)
	var objects := func() -> Array:
		var pillar := _quad(_unshaded(Color(0.1, 0.1, 0.1)), Vector3(-1.85, 0.0, 0.5), Vector2(0.15, 1.6))
		pillar.rotation_degrees.z = 4.0
		return [pillar, _quad(_unshaded(Color(0.05, 0.05, 0.05, 0.95)), Vector3(-1.9, 0.0, 0.0), Vector2(0.5, 1.6))]
	_show(true, false, objects.call())
	var with := await _picture()
	_show(false, false, objects.call())
	var hidden := await _picture()
	_scene.remove_child(_splats)
	_show(false, false, objects.call())
	var without := await _picture()
	_scene.add_child(_splats)
	_save(with, mode + "_edges")
	_save(without, mode + "_edges_without_splats")
	# The tails of the outermost splats reach a little left of BESIDE, which only a white background shows.
	var beside := _count_apart(with, without, 0.0) - _count_apart(with, without, 0.0, BESIDE - 6)
	var by_hidden := _count_apart(hidden, without, 0.0)
	_metrics["%s_edges" % mode] = {"changed_by_splats": beside, "changed_by_hidden_splats": by_hidden}
	_check(_count_apart(with, without, 0.1, BESIDE) > 1000, "%s: the splats are not in the picture" % mode)
	_check(beside == 0, "%s: splats elsewhere change %d pixels of mesh edges" % [mode, beside])
	_check(by_hidden == 0, "%s: a hidden splat object changes %d pixels" % [mode, by_hidden])
	_environment.background_color = Color.BLACK


# Soft splats in front of glass: the glass shines through them as an opaque quad of the same colour does, in every pixel.
func _run_soft_splats(mode: String) -> void:
	var solid := _splats.splat_asset
	_splats.splat_asset = _splat_wall(0.8, 0.12, 0.1)
	_show(true, false, [_opaque_glass(-1.0)])
	var expected := await _picture()
	_show(true, false, [])
	var plain := await _picture()
	var covered := _color(plain)
	var behind := _color(expected)
	_metrics["colors"][mode + "_soft_splats"] = {"plain": _text(covered), "in_front_of_green": _text(behind)}
	_check(covered.r > 0.5 and behind.g > covered.g + 0.15, "%s: the soft splats are not half transparent: %s, %s" % [mode, _text(covered), _text(behind)])
	for loose: bool in [false, true]:
		_show(true, false, [_loose(_glass(-1.0)) if loose else _glass(-1.0)])
		var img := await _picture()
		var label := mode + ("_loose" if loose else "") + "_glass_behind_soft_splats"
		_save(img, label)
		var changed := _count_apart(img, expected, SAME)
		_metrics[label] = {"changed_pixels": changed}
		_check(changed == 0, "%s: %d pixels differ from an opaque quad of the same colour" % [label, changed])
	_splats.splat_asset = solid


# Glass between a nearly solid splat wall and splats far behind it: the far splats, which add a few percent to each pixel,
# must not pull the depth of the wall behind the glass.
func _run_far_backdrop(mode: String) -> void:
	var solid := _splats.splat_asset
	_splats.splat_asset = _splat_wall(1.2, 0.3, 0.08)
	for distance: float in [10.0, 40.0, 300.0]:
		var backdrop := func() -> GaussianSplatNode3D:
			var node := GaussianSplatNode3D.new()
			node.splat_asset = _splat_wall(1.2, 0.98, 0.08)
			node.position.z = -distance
			node.scale = Vector3.ONE * (5.0 + distance) / 4.0
			return node
		_show(true, false, [backdrop.call()])
		var without := _color(await _picture())
		_show(true, false, [backdrop.call(), _glass(-1.0)])
		var behind := await _picture()
		_show(true, false, [backdrop.call(), _glass(1.0)])
		var front := await _picture()
		var label := "%s_backdrop_at_%d_m" % [mode, int(distance)]
		_save(behind, label + "_glass_between")
		_metrics["colors"][label] = {"without_glass": _text(without), "glass_between": _text(_color(behind)), "glass_in_front": _text(_color(front))}
		# What the glass adds through the last percent of the wall is lost under the backdrop; the picture may show it or not.
		_check(_apart(_color(behind), without) <= 0.1, "%s: glass behind the front splats shows in front: %s, %s without" % [label, _text(_color(behind)), _text(without)])
		_check(_apart(_color(front), without) > 0.2, "%s: glass in front of all splats is missing: %s" % [label, _text(_color(front))])
	_splats.splat_asset = solid


# A faint splat in front of the glass must not hide the glass: its own coverage counts, not that it is the nearest.
func _run_faint_splat() -> void:
	var faint := GaussianSplatNode3D.new()
	faint.splat_asset = _splat_wall(0.5, 0.05, 0.1)
	faint.position = Vector3(0, 0, 2.0)
	_show(true, false, [faint])
	var without := _color(await _picture())
	var again := GaussianSplatNode3D.new()
	again.splat_asset = faint.splat_asset
	again.position = faint.position
	_show(true, false, [again, _glass(1.0)])
	var with := _color(await _picture())
	_metrics["colors"]["faint_splat_in_front_of_glass"] = {"without_glass": _text(without), "with_glass": _text(with)}
	_check(with.g > without.g + 0.25 and with.r < without.r - 0.1, "a faint splat hides the glass behind it: %s without glass, %s with it" % [_text(without), _text(with)])


# An orthogonal camera has another depth range, which the splat depth has to be written in.
func _run_orthogonal() -> void:
	_camera.projection = Camera3D.PROJECTION_ORTHOGONAL
	_camera.size = 4.6
	await _like_mesh("orthogonal_glass_in_front", func() -> Array: return [_glass(0.05)])
	await _like_opaque("orthogonal_glass_behind", -0.05, func() -> Array: return [_glass(-0.05)])
	_camera.projection = Camera3D.PROJECTION_PERSPECTIVE


func _build(parent: Node) -> void:
	_scene = Node3D.new()
	parent.add_child(_scene)
	_environment = Environment.new()
	var environment := _environment
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_DISABLED
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	_scene.add_child(world_environment)
	_camera = Camera3D.new()
	_camera.fov = 50.0
	_camera.position = Vector3(0, 0, 5)
	_scene.add_child(_camera)
	_camera.make_current()
	_splats = GaussianSplatNode3D.new()
	_splats.splat_asset = _splat_wall(1.2, 0.98, 0.08)
	_scene.add_child(_splats)
	_wall = MeshInstance3D.new()
	_wall.mesh = QuadMesh.new()
	_wall.mesh.size = Vector2(2.4, 2.4)
	_scene.add_child(_wall)


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		_finish()
		return
	var only := OS.get_environment("GODOTGS_TRANSPARENT_ORDER_ONLY")
	# First: once a material has read the depth texture, Godot makes its copy of the depth in every view, and the order uses that one.
	if only in ["", "texture_failure"]:
		await _run_texture_failures()
	_viewport = get_root()
	get_root().size = VIEW
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	_build(get_root())
	if only in ["", "plain"]:
		await _run_mode("plain")
		await _run_untouched("plain")
		await _run_mesh_edges("plain")
		await _run_soft_splats("plain")
		await _run_far_backdrop("plain")
		await _run_faint_splat()
		await _run_orthogonal()
	if only in ["", "held_grid"]:
		await _run_changed_resolution()
	if only in ["", "msaa"]:
		get_root().msaa_3d = Viewport.MSAA_4X
		await _run_mode("msaa")
		await _run_untouched("msaa")
		await _run_mesh_edges("msaa")
		await _run_soft_splats("msaa")
		await _run_far_backdrop("msaa")
		get_root().msaa_3d = Viewport.MSAA_DISABLED
	if only in ["", "ssil"]:
		await _run_ssil("ssil")
		get_root().msaa_3d = Viewport.MSAA_4X
		await _run_ssil("ssil_msaa")
		get_root().msaa_3d = Viewport.MSAA_DISABLED
	_temporal = true
	if only in ["", "taa"]:
		get_root().use_taa = true
		await _run_mode("taa")
		get_root().use_taa = false
	if only in ["", "fsr2"]:
		get_root().scaling_3d_mode = Viewport.SCALING_3D_MODE_FSR2
		get_root().scaling_3d_scale = 0.67
		await _run_mode("fsr2")
		get_root().scaling_3d_mode = Viewport.SCALING_3D_MODE_BILINEAR
		get_root().scaling_3d_scale = 1.0
	_temporal = false
	_show(false, false, [])
	_scene.queue_free()
	if only in ["", "two_views"]:
		await _run_two_views()
	if only in ["", "budget"]:
		await _run_budget()
	if not only in ["", "transparent_background"]:
		_finish()
		return

	# A viewport with a transparent background: the alpha channel must be right, too.
	var sub := SubViewport.new()
	sub.size = VIEW
	sub.transparent_bg = true
	sub.own_world_3d = true
	sub.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	get_root().add_child(sub)
	_viewport = sub
	_build(sub)
	await _run_mode("transparent_background")
	sub.msaa_3d = Viewport.MSAA_4X
	await _run_mode("transparent_background_msaa")
	_show(false, false, [])
	sub.queue_free()
	await process_frame
	_finish()
