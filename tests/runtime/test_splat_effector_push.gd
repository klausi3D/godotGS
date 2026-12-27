extends SceneTree

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Steady Effector Push On Splats"
const VIEW := Vector2i(320, 240)
const INSIDE_X := -0.75
const OUTSIDE_X := 2.2
const PUSH := 0.9
const RADIUS := 0.8
const FULL := 0.001 # A falloff that leaves nearly the full distance everywhere inside.
const PIXEL_TOLERANCE := 2.0
const WIND_ENABLED := "rendering/gaussian_splatting/animation/wind_enabled"

var _report := GsRuntimeReport.new(SCENARIO)
var _camera: Camera3D
var _world: GaussianSplatWorld3D
var _effectors: Array[SphereEffector3D] = []


func _init() -> void:
	call_deferred("_run")


func _check(condition: bool, label: String) -> bool:
	if not condition:
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, label])
		quit(1)
		return false
	_report.ok()
	return true


func _build() -> bool:
	# Two opaque, unlabelled splats per row, with the right one outside the sphere.
	var data := GaussianData.new()
	data.resize(2)
	data.set_positions(PackedVector3Array([Vector3(INSIDE_X, 0, 0), Vector3(OUTSIDE_X, 0, 0)]))
	data.set_scales(PackedVector3Array([Vector3.ONE * 0.08, Vector3.ONE * 0.08]))
	var rotations: Array[Quaternion] = [Quaternion.IDENTITY, Quaternion.IDENTITY]
	data.set_rotations(rotations)
	data.set_opacities(PackedFloat32Array([0.998, 0.998]))
	data.set_spherical_harmonics(PackedFloat32Array([1.4, -1.4, -1.4, 1.4, -1.4, -1.4]))
	var resource := GaussianSplatWorld.new()
	resource.gaussian_data = data
	# An HLOD tree is needed for rendering. The empty options request no semantic bake.
	if not _check(resource.bake_hlod() == OK, "Could not bake the two-splat HLOD fixture"):
		return false

	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color.WHITE
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	root.add_child(world_environment)
	_camera = Camera3D.new()
	_camera.projection = Camera3D.PROJECTION_ORTHOGONAL
	_camera.size = 5.0
	_camera.position.z = 6.0
	root.add_child(_camera)
	_camera.make_current()

	_world = GaussianSplatWorld3D.new()
	_world.world = resource
	_world.position.y = 1.0
	root.add_child(_world)

	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(2)
	asset.set_positions(PackedFloat32Array([INSIDE_X, 0, 0, OUTSIDE_X, 0, 0]))
	asset.set_scales(PackedFloat32Array([0.08, 0.08, 0.08, 0.08, 0.08, 0.08]))
	asset.set_rotations(PackedFloat32Array([0, 0, 0, 1, 0, 0, 0, 1]))
	asset.set_sh_dc_coefficients(PackedFloat32Array([1.4, -1.4, -1.4, 1.4, -1.4, -1.4]))
	asset.set_opacity_logits(PackedFloat32Array([6.0, 6.0]))
	var object := GaussianSplatNode3D.new()
	object.splat_asset = asset
	object.position.y = -1.0
	root.add_child(object)

	for y in [1.0, -1.0]:
		var effector := SphereEffector3D.new()
		effector.enabled = true
		effector.scope_mode = SphereEffector3D.SCOPE_WORLD
		effector.radius = RADIUS
		effector.frequency = 1.3
		effector.falloff = FULL
		effector.position = Vector3(INSIDE_X - 0.5, y, 0)
		# Let the same script reach the image assertion on a pre-feature binary.
		if effector.has_method("set_position_mode"):
			effector.call("set_position_mode", ClassDB.class_get_integer_constant(&"SphereEffector3D", &"POSITION_MODE_STEADY_PUSH"))
		root.add_child(effector)
		_effectors.append(effector)
	return _check(not _world.effectors_enabled, "World should default to disabled effectors")


func _measure() -> Array[Vector2]:
	var image := root.get_texture().get_image()
	var sums: Array[Vector2] = [Vector2.ZERO, Vector2.ZERO, Vector2.ZERO, Vector2.ZERO]
	var counts := PackedInt32Array([0, 0, 0, 0])
	var split := _camera.unproject_position(Vector3(1.0, 0, 0))
	for y in range(image.get_height()):
		for x in range(image.get_width()):
			var c := image.get_pixel(x, y)
			if c.r > 0.25 and c.r > 2.0 * maxf(c.g, c.b):
				var i := (0 if y < split.y else 2) + (0 if x < split.x else 1)
				sums[i] += Vector2(x + 0.5, y + 0.5)
				counts[i] += 1
	for i in range(sums.size()):
		sums[i] = sums[i] / counts[i] if counts[i] >= 5 else Vector2(INF, INF)
	return sums


func _matches(centers: Array[Vector2], world_push: float, object_push: float) -> bool:
	var expected := [
		Vector3(INSIDE_X + world_push, 1, 0), Vector3(OUTSIDE_X, 1, 0),
		Vector3(INSIDE_X + object_push, -1, 0), Vector3(OUTSIDE_X, -1, 0),
	]
	for i in range(expected.size()):
		if centers[i].distance_to(_camera.unproject_position(expected[i])) > PIXEL_TOLERANCE:
			return false
	return true


func _expect(label: String, world_push: float, object_push: float, wait_msec := 4000) -> bool:
	var deadline := Time.get_ticks_msec() + wait_msec
	var centers: Array[Vector2] = []
	while Time.get_ticks_msec() < deadline:
		await GsRuntimeReport.frame_drawn()
		centers = _measure()
		if Time.get_ticks_msec() < deadline and _matches(centers, world_push, object_push):
			print("PASS %s. Observed %s" % [label, centers])
			_report.ok()
			return true
	return _check(false, "%s timed out. Observed %s" % [label, centers])


func _run() -> void:
	if not _check(RenderingServer.get_rendering_device() != null and DisplayServer.get_name() != "headless", "Native RD runtime required"):
		return
	ProjectSettings.set_setting(WIND_ENABLED, false)
	ProjectSettings.emit_signal("settings_changed")
	root.size = VIEW
	root.use_taa = false
	root.msaa_3d = Viewport.MSAA_DISABLED
	if not _build() or not await _expect("Zero-strength baseline", 0.0, 0.0, 30000):
		return
	for effector in _effectors:
		effector.strength = PUSH
	if not await _expect("Object push with world still opted out", 0.0, PUSH):
		return
	_world.effectors_enabled = true
	if not await _expect("Full push on unbaked world and object", PUSH, PUSH):
		return
	# With --fixed-fps 60 this samples the same positions half a second later.
	for i in range(30):
		await GsRuntimeReport.frame_drawn()
	var later := _measure()
	if not _check(_matches(later, PUSH, PUSH), "Push drifted after half a second. Observed %s" % [later]):
		return
	# The splats rest half a metre from the centre: 1 - 0.5 / 0.8 of the distance is left.
	for effector in _effectors:
		effector.falloff = 1.0
	var reduced := PUSH * (1.0 - 0.5 / RADIUS)
	if not await _expect("Falloff reduces the push towards the edge", reduced, reduced):
		return
	for effector in _effectors:
		effector.falloff = FULL
		effector.radius = 0.25
	if not await _expect("Smaller radius restores both splats", 0.0, 0.0):
		return
	for effector in _effectors:
		effector.radius = RADIUS
		effector.position.x = INSIDE_X + 0.5
	if not await _expect("Moving the sphere reverses both offsets", -PUSH, -PUSH):
		return
	for effector in _effectors:
		effector.strength = 0.0
	if not await _expect("Zero strength restores the original image", 0.0, 0.0):
		return
	_report.emit_pass()
	quit(0)
