extends SceneTree

# Transparent objects and splats in one picture (#1859): a transparent object in front of splats blends over them, and one
# behind solid splats stays hidden.
#
# The oracle is an ordinary opaque mesh wall with the colour of the splat wall, in the same place: Godot itself draws the
# transparent object over it or hides it. The splat wall must give the same colour. Every case also runs with MSAA, TAA and
# FSR2, because the splats join the scene in a different buffer there.
#
# A picture with a transparent object somewhere beside the splats must have exactly the same splats, meshes in front of
# them and meshes behind them as a picture without one: the renderer composites the splats at another moment then, and that
# must not show.
#
# GODOTGS_TRANSPARENT_ORDER_IMAGES=<dir> writes images for a person to look at. GODOTGS_TRANSPARENT_ORDER_ONLY=<mode> runs one
# mode only (plain, msaa, taa, fsr2, transparent_background): a software renderer does not finish all of them in time.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Transparent Objects And Splats"
const VIEW := Vector2i(256, 256)
const TIMEOUT_MSEC := 240_000
const STARTUP_MSEC := 60_000
const SETTLE_FRAMES := 6 # A lower bound: the picture must also stand still.
const TEMPORAL_FRAMES := 24 # TAA and FSR2 keep a history of earlier frames.
const SAME := 0.02 # The limit of #1859, per channel.
const CENTER := Vector2i(128, 128)
const PATCH := 4 # Half size in pixels: the average takes the dither of the splat raster out.

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"transparent_order_status": "not_started", "colors": {}}
var _failures: Array[String] = []
var _deadline := 0
var _temporal := false
var _scene: Node3D
var _viewport: Viewport
var _camera: Camera3D
var _splats: GaussianSplatNode3D
var _wall: MeshInstance3D
var _extras: Array[Node] = []


func _init() -> void:
	call_deferred("_run")


func _finish() -> void:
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


# All cases in the current viewport configuration.
func _run_mode(mode: String) -> void:
	if not await _wait_for_splats(mode):
		return
	_show(true, false, [])
	var plain := await _picture()
	_save(plain, mode + "_plain")
	# The mesh wall gets the colour of the splat wall. A saturated wall and a green glass keep all three channels telling.
	var wall_color := _color(plain)
	wall_color.a = 1.0
	_wall.material_override = _unshaded(wall_color)

	await _like_mesh(mode + "_glass_in_front", func() -> Array: return [_glass(1.0)])
	await _like_mesh(mode + "_glass_behind", func() -> Array: return [_glass(-1.0)])
	await _like_mesh(mode + "_glass_just_behind", func() -> Array: return [_glass(-0.05)])
	await _like_mesh(mode + "_glass_on_both_sides", func() -> Array: return [_glass(1.0), _glass(-1.0)])
	await _like_mesh(mode + "_particles_in_front", func() -> Array: return [_particles(1.0)])
	await _like_mesh(mode + "_particles_behind", func() -> Array: return [_particles(-1.0)])
	await _like_mesh(mode + "_screen_texture_in_front", func() -> Array: return [_quad(_shader("""
uniform sampler2D screen : hint_screen_texture, filter_nearest;
void fragment() { ALBEDO = texture(screen, SCREEN_UV).brg; }"""), Vector3(0, 0, 1), Vector2(1, 1))])
	await _like_mesh(mode + "_depth_texture_in_front", func() -> Array: return [_quad(_shader("""
uniform sampler2D depth_texture : hint_depth_texture, filter_nearest;
void fragment() {
	vec4 view = INV_PROJECTION_MATRIX * vec4(SCREEN_UV * 2.0 - 1.0, texture(depth_texture, SCREEN_UV).r, 1.0);
	ALBEDO = vec3(clamp(-view.z / view.w / 10.0, 0.0, 1.0));
}"""), Vector3(0, 0, 1), Vector2(1, 1))])
	await _like_mesh(mode + "_depth_writing_glass_in_front", func() -> Array: return [_glass(1.0, true)])
	await _like_mesh(mode + "_depth_writing_glass_behind", func() -> Array: return [_glass(-1.0, true)])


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
	_check((await _picture()).get_data() != sharp.get_data(), "%s: the depth of field does nothing" % mode)
	_camera.attributes = null


func _run_beside(mode: String) -> void:
	var meshes := func() -> Array:
		return [
			_quad(_unshaded(Color(0.1, 0.2, 0.9)), Vector3(-0.5, 0.3, 0.5), Vector2(0.6, 0.6)),
			_quad(_unshaded(Color(0.9, 0.8, 0.1)), Vector3(0.9, -0.6, -0.5), Vector2(1.6, 0.6))]
	_show(true, false, meshes.call())
	var without := await _picture()
	# Left of the splat wall; it covers the columns below 40 only.
	_show(true, false, meshes.call() + [_quad(_unshaded(Color(0.0, 1.0, 0.0, 0.5)), Vector3(-1.9, 0.0, 0.0), Vector2(0.5, 1.0))])
	var with := await _picture()
	_save(with, mode + "_beside")
	var changed := 0
	var glass := 0
	for y in range(VIEW.y):
		for x in range(VIEW.x):
			var apart := _apart(without.get_pixel(x, y), with.get_pixel(x, y))
			if x < 48:
				glass += 1 if apart > 0.1 else 0
			elif apart > 0.0:
				changed += 1
	_metrics["%s_beside" % mode] = {"glass_pixels": glass, "changed_pixels": changed}
	_check(glass > 500, "%s: the glass beside the splats is not in the picture" % mode)
	_check(changed == 0, "%s: a transparent object beside the splats changes %d other pixels" % [mode, changed])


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
	await _like_mesh("orthogonal_glass_behind", func() -> Array: return [_glass(-0.05)])
	_camera.projection = Camera3D.PROJECTION_PERSPECTIVE


func _build(parent: Node) -> void:
	_scene = Node3D.new()
	parent.add_child(_scene)
	var environment := Environment.new()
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
	_viewport = get_root()
	get_root().size = VIEW
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	_build(get_root())
	var only := OS.get_environment("GODOTGS_TRANSPARENT_ORDER_ONLY")
	if only in ["", "plain"]:
		await _run_mode("plain")
		await _run_untouched("plain")
		await _run_faint_splat()
		await _run_orthogonal()
	if only in ["", "msaa"]:
		get_root().msaa_3d = Viewport.MSAA_4X
		await _run_mode("msaa")
		await _run_untouched("msaa")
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
