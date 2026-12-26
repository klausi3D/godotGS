extends SceneTree

# Light on splats is added in linear light, like light on a mesh (#1861).
#
# A splat wall and a matt mesh quad with the same colour stand side by side in front of the camera, mirrored about its axis, so one
# light reaches both in the same way. The mesh is the oracle; the test needs no picture from before:
#   - with the captured colour switched off (indirect_sh_scale 0) and direct_light_scale 1, the wall shows the light alone and
#     must look like the mesh, for a sun, an omni lamp, a spot lamp and flat ambient light, from energy 0.25 until white;
#   - with the captured colour on the wall shows that colour plus the light, added in linear light: all of it with
#     direct_light_scale 1, the default, and half of it with 0.5;
#   - two lights together are the sum of each alone;
#   - a region's emission is added like the emission of a mesh material;
#   - lights that do not reach the wall leave every byte of the picture as it is without lights.
#
# GODOTGS_LIGHT_LINEAR_IMAGES=<dir> writes images for a person to look at.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Splat Light Matches Meshes"
const VIEW := Vector2i(256, 256)
const STARTUP_MSEC := 60_000
const TIMEOUT_MSEC := 240_000
const DIRECT := "rendering/gaussian_splatting/lighting/direct_light_scale"
const CAPTURED := "rendering/gaussian_splatting/lighting/indirect_sh_scale"
const BASE := Color(0.8, 0.75, 0.7)
# The renderer keeps the colour of a lit splat with six bits, blue with five: half a step is 1/128 in blue. A wall of splats
# covers up to 0.4 % less than a quad, and the picture has steps of 1/255.
const TOLERANCE := 4.0 / 255.0
const ENERGIES := [0.25, 0.5, 1.0, 2.0, 4.0]
const AT := [Vector2(0.5, 0.0), Vector2(0.9, 0.5), Vector2(1.3, -0.9)] # On the mesh; the wall is measured at -x.

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"light_linear_status": "not_started", "curves": {}}
var _deadline := 0
var _failed := false
var _scene: Node3D
var _camera: Camera3D
var _environment: Environment
var _wall: GaussianSplatNode3D
var _mesh_material: StandardMaterial3D


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	if _failed:
		return
	_failed = true
	_metrics["light_linear_status"] = "failed"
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


# Flat splats of one colour in the plane z = 0, left of the camera's axis. They are small, because a splat has one light for its
# whole area: the light of its centre.
func _splat_wall() -> GaussianSplatNode3D:
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colors := PackedFloat32Array()
	var opacities := PackedFloat32Array()
	for y in range(108):
		for x in range(54):
			positions.append_array([-2.0 + x * 0.036, (y - 53.5) * 0.036, 0.0])
			scales.append_array([0.03, 0.03, 0.003])
			rotations.append_array([0.0, 0.0, 0.0, 1.0])
			colors.append_array([BASE.r - 0.5, BASE.g - 0.5, BASE.b - 0.5])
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


func _build_scene() -> void:
	_scene = Node3D.new()
	get_root().add_child(_scene)
	_environment = Environment.new()
	_environment.background_mode = Environment.BG_COLOR
	_environment.background_color = Color.BLACK
	_environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	_environment.ambient_light_color = Color.BLACK
	_environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = _environment
	_scene.add_child(world_environment)
	_camera = Camera3D.new()
	_camera.position = Vector3(0.0, 0.0, 3.0)
	_camera.fov = 65.0
	_scene.add_child(_camera)
	_camera.make_current()
	_mesh_material = StandardMaterial3D.new()
	_mesh_material.albedo_color = BASE
	_mesh_material.roughness = 1.0
	_mesh_material.specular_mode = BaseMaterial3D.SPECULAR_DISABLED # Splats have no highlight. On the rough quad it is up to 2 %.
	var quad := QuadMesh.new()
	quad.size = Vector2(1.95, 4.0)
	quad.material = _mesh_material
	var mesh := MeshInstance3D.new()
	mesh.mesh = quad
	mesh.position = Vector3(1.125, 0.0, 0.0)
	_scene.add_child(mesh)
	_wall = _splat_wall()
	_scene.add_child(_wall)


# All shine along -Z, from the camera's axis.
func _light(kind: String, energy: float) -> Light3D:
	var light: Light3D = {"sun": DirectionalLight3D, "omni": OmniLight3D, "spot": SpotLight3D}[kind].new()
	light.position = Vector3(0.0, 0.0, 2.0)
	light.light_energy = energy
	if light is OmniLight3D:
		light.omni_range = 6.0
	elif light is SpotLight3D:
		light.spot_range = 6.0
		light.spot_angle = 60.0
	_scene.add_child(light)
	return light


func _set_scales(direct: float, captured: float) -> void:
	ProjectSettings.set_setting(DIRECT, direct)
	ProjectSettings.set_setting(CAPTURED, captured)
	ProjectSettings.emit_signal("settings_changed")


# The view, once it stands still.
func _picture(label: String) -> Image:
	var previous: Image = null
	var equal := 0
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	while equal < 3:
		await GsRuntimeReport.frame_drawn()
		var img := get_root().get_texture().get_image()
		equal = equal + 1 if previous != null and img.get_data() == previous.get_data() else 0
		previous = img
		if not _check(Time.get_ticks_msec() < limit, "the picture never stood still"):
			return null
	var dir := OS.get_environment("GODOTGS_LIGHT_LINEAR_IMAGES")
	if not dir.is_empty():
		previous.save_png(dir.path_join("light_linear_%s.png" % label))
	return previous


# Mean colour of a small patch of the mesh, or of the mirrored patch of the wall.
func _colour(img: Image, at: Vector2, mirrored := false) -> Vector3:
	var centre := Vector2i(_camera.unproject_position(Vector3(at.x, at.y, 0.0)))
	if mirrored:
		centre.x = VIEW.x - 1 - centre.x
	var sum := Vector3.ZERO
	for y in range(-2, 3):
		for x in range(-2, 3):
			var pixel := img.get_pixel(centre.x + x, centre.y + y)
			sum += Vector3(pixel.r, pixel.g, pixel.b)
	return sum / 25.0


func _splat(img: Image, at: Vector2) -> Vector3:
	return _colour(img, at, true)


func _to_linear(c: Vector3) -> Vector3:
	var linear := Color(c.x, c.y, c.z).srgb_to_linear()
	return Vector3(linear.r, linear.g, linear.b)


func _to_picture(c: Vector3) -> Vector3:
	var encoded := Color(c.x, c.y, c.z).linear_to_srgb()
	return Vector3(encoded.r, encoded.g, encoded.b).clamp(Vector3.ZERO, Vector3.ONE)


func _apart(a: Vector3, b: Vector3) -> float:
	var d := (a - b).abs()
	return maxf(d.x, maxf(d.y, d.z))


func _text(c: Vector3) -> String:
	return "(%.3f, %.3f, %.3f)" % [c.x, c.y, c.z]


# With the captured colour off, the wall must look like the mesh.
func _check_like_mesh(img: Image, what: String) -> bool:
	for at in AT:
		var splat := _splat(img, at)
		var mesh := _colour(img, at)
		if at == AT[0]:
			_metrics["curves"][what] = {"splat": _text(splat), "mesh": _text(mesh)}
		if not _check(_apart(splat, mesh) < TOLERANCE, "%s at %s: splat %s, mesh %s" % [what, at, _text(splat), _text(mesh)]):
			return false
	return true


func _light_alone() -> bool:
	_set_scales(1.0, 0.0)
	var brightest := 0.0
	for kind in ["sun", "omni", "spot"]:
		var darkest := 1.0
		for energy in ENERGIES:
			var light := _light(kind, energy)
			var img := await _picture("alone_%s_%s" % [kind, energy])
			light.free()
			if img == null or not _check_like_mesh(img, "%s of energy %s alone" % [kind, energy]):
				return false
			darkest = minf(darkest, _colour(img, AT[0]).x)
			brightest = maxf(brightest, _colour(img, AT[0]).x)
		if not _check(darkest > 0.1 and darkest < 0.7, "%s: the energies do not show the curve (%.3f)" % [kind, darkest]):
			return false
	if not _check(brightest == 1.0, "no energy reaches white (%.3f)" % brightest):
		return false
	_environment.ambient_light_color = Color(0.7, 0.8, 0.9)
	var ambient := await _picture("alone_ambient")
	_environment.ambient_light_color = Color.BLACK
	return ambient != null and _check(_colour(ambient, AT[0]).x > 0.4, "ambient light does not light the mesh") and _check_like_mesh(ambient, "ambient light alone")


# The captured colour, plus the share of the light that the mesh gets.
func _light_on_captured_colour(direct: float) -> bool:
	_set_scales(direct, 1.0)
	var plain := await _picture("captured_plain_%s" % direct)
	if plain == null:
		return false
	for energy in ENERGIES:
		var light := _light("sun", energy)
		var img := await _picture("captured_%s_%s" % [direct, energy])
		light.free()
		if img == null:
			return false
		var splat := _splat(img, AT[0])
		var mesh := _colour(img, AT[0])
		if mesh.x < 1.0: # The mesh is the measure of the light, so it must not be white.
			var expected := _to_picture(_to_linear(_splat(plain, AT[0])) + direct * _to_linear(mesh))
			_metrics["curves"]["sun of energy %s on the captured colour, scale %s" % [energy, direct]] = {"splat": _text(splat), "expected": _text(expected)}
			if not _check(_apart(splat, expected) < TOLERANCE, "sun of energy %s on the captured colour, scale %s: splat %s, expected %s" % [energy, direct, _text(splat), _text(expected)]):
				return false
	return true


func _two_lights() -> bool:
	_set_scales(0.5, 1.0)
	var pictures := []
	for lights in [[], ["omni"], ["sun"], ["omni", "sun"]]:
		var nodes: Array = lights.map(func(kind): return _light(kind, 0.4 if kind == "sun" else 0.6))
		pictures.append(await _picture("sum_" + "_".join(PackedStringArray(lights))))
		for node in nodes:
			node.free()
		if pictures[-1] == null:
			return false
	var linear := pictures.map(func(img): return _to_linear(_splat(img, AT[0])))
	var both := _splat(pictures[3], AT[0])
	var expected := _to_picture(linear[1] + linear[2] - linear[0])
	_metrics["curves"]["two lights"] = {"splat": _text(both), "sum": _text(expected)}
	return (_check(both.x < 0.99, "two lights: white tells nothing")
			and _check(_apart(both, expected) < TOLERANCE, "two lights give %s, the sum of each alone is %s" % [_text(both), _text(expected)]))


# The mesh is black with the same emission, the wall keeps its captured colour.
func _emission() -> bool:
	_set_scales(0.5, 1.0)
	var glow := Color(0.5, 0.3, 0.6)
	var plain := await _picture("emission_plain")
	_wall.set_emissive(glow)
	_mesh_material.albedo_color = Color.BLACK
	_mesh_material.emission_enabled = true
	_mesh_material.emission = glow
	var img := await _picture("emission")
	_wall.set_emissive(Color.BLACK)
	_mesh_material.albedo_color = BASE
	_mesh_material.emission_enabled = false
	if plain == null or img == null:
		return false
	var splat := _splat(img, AT[0])
	var expected := _to_picture(_to_linear(_splat(plain, AT[0])) + _to_linear(_colour(img, AT[0])))
	_metrics["curves"]["emission"] = {"splat": _text(splat), "expected": _text(expected)}
	return _check(_apart(splat, expected) < TOLERANCE, "emission: splat %s, expected %s" % [_text(splat), _text(expected)])


func _no_light_changes_no_byte() -> bool:
	_set_scales(0.5, 1.0)
	var plain := await _picture("none")
	if plain == null:
		return false
	var off: Array[Light3D] = [_light("sun", 0.0), _light("omni", 0.0), _light("spot", 0.0)]
	var far := _light("omni", 5.0)
	far.position = Vector3(0.0, 0.0, 40.0)
	off.append(far)
	for light in off:
		light.shadow_enabled = true
	var img := await _picture("unreached")
	for light in off:
		light.free()
	return img != null and _check(img.get_data() == plain.get_data(), "lights that do not reach the wall change the picture")


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		return
	get_root().size = VIEW
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	ProjectSettings.set_setting("rendering/gaussian_splatting/animation/wind_enabled", false)
	_set_scales(0.5, 1.0)
	_build_scene()
	while true:
		var img := await _picture("start")
		if img == null or not _check(Time.get_ticks_msec() < _deadline, "the wall was not in the picture in time"):
			return
		if _apart(_splat(img, AT[0]), Vector3(BASE.r, BASE.g, BASE.b)) < TOLERANCE:
			break
	for part: Callable in [_light_alone, _light_on_captured_colour.bind(1.0), _light_on_captured_colour.bind(0.5), _two_lights, _emission, _no_light_changes_no_byte]:
		if not await part.call():
			return
	_metrics["light_linear_status"] = "passed"
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_report.emit_pass()
	quit(0)
