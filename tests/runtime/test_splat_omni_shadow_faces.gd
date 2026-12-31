extends SceneTree

# An omni lamp with a splat object that casts a shadow, in a closed room: all six walls stay lit.
#
# The camera sits exactly in the lamp. From there every shadow hides behind the object that casts it, so each of the six
# views of the walls must look the same whether the object casts a shadow or not, except at the object itself. That is
# the whole oracle; it needs no model of the light. A second camera beside the lamp must see the shadow, or the object
# would not cast one and equal pictures would prove nothing. In the corner it must see the shadow on all three walls, just
# past the edges between them: a shadow that ends at the seam of two cube faces leaves the first oracle content.
#
# The object hangs in front of each cube face in turn, and also in a corner where it reaches three faces. The same runs
# with a splat world (GaussianSplatWorld3D with an HLOD tree) as the caster instead of an object. A world casts into an
# omni lamp only what the main view shows (#1424), so a wide view that has the caster and the edges of the neighbouring
# faces in one picture belongs to every case.
#
# A mesh ball goes first, through the same judge. It shows what an omni lamp does without any splat: along the edges of the
# room, which are the seams of the shadow cube, single pixels change with the shadow. Those pixels are left out for every
# caster, and the mesh must pass without them, so the judge asks nothing of splats that meshes do not do.
#
# The side view of the right wall also runs with a sun and a spot. Local lights with a world outside the camera
# are measured separately (#1424). Append -- skip-side-caster to disable just the new positive shadow control.
# Append -- keep-light-on to leave the lamp burning. The exposed wall beside the shadow must catch it.
# GODOTGS_OMNI_FACES_IMAGES=<dir> writes images for a person to look at.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Splat Shadows In An Omni Lamp"
const VIEW := Vector2i(256, 256)
const LAMP := Vector3(1.0, 2.0, -3.0) # Not at the origin: nothing here may depend on that.
const ROOM := 3.0 # Metres from the lamp to each wall.
const AWAY := 1.4 # Metres from the lamp to the object.
const RADIUS := 0.25
const STARTUP_MSEC := 60_000
const TIMEOUT_MSEC := 240_000
const WIDE_FOV := 140.0
const SEAM := 0.955 # A direction whose two largest components are closer than this meets the room at an edge.
const OUTLINE := 1.3 # The splat ball in radii: its splats have a sigma of a tenth, and three of them.
const OUTLINE_MARGIN := deg_to_rad(1.5) # The shadow map's texels and filter.
const LIT_LIMIT := 3.0 / 255.0 # Two 8-bit steps and a rounding: the shadow map itself is the same in both pictures.

const FACES := {"right": Vector3.RIGHT, "left": Vector3.LEFT, "up": Vector3.UP, "down": Vector3.DOWN, "back": Vector3.BACK, "front": Vector3.FORWARD}

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"omni_faces_status": "not_started", "cases": {}, "side_views": {}, "offscreen_world": {}}
var _deadline := 0
var _failed := false
var _scene: Node3D
var _camera: Camera3D
var _lamp: OmniLight3D
var _left_wall: MeshInstance3D
var _paged_paths: Array[String] = []


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	if _failed:
		return
	_failed = true
	_metrics["omni_faces_status"] = "failed"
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


# The splats of a ball, centred on `at`.
func _ball(at: Vector3) -> Array:
	var positions := PackedVector3Array()
	var count := 1500
	for i in range(count):
		var h := 1.0 - (2.0 * i + 1.0) / count
		var a := i * PI * (3.0 - sqrt(5.0))
		var q := sqrt(1.0 - h * h)
		# On a 1/256 m grid: save_hlod_paged() needs centres that survive float reconstruction exactly (#1314).
		positions.append(((at + Vector3(q * cos(a), h, q * sin(a)) * RADIUS) * 256.0).round() / 256.0)
	return [positions, RADIUS * 0.1]


func _object(at: Vector3) -> GaussianSplatNode3D:
	var ball := _ball(Vector3.ZERO)
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var colors := PackedFloat32Array()
	var opacities := PackedFloat32Array()
	for p in ball[0]:
		positions.append_array([p.x, p.y, p.z])
		scales.append_array([ball[1], ball[1], ball[1]])
		rotations.append_array([0.0, 0.0, 0.0, 1.0])
		colors.append_array([0.4, -0.4, -0.4])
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
	node.position = at
	return node


func _world(at: Vector3) -> GaussianSplatWorld3D:
	var ball := _ball(at)
	var positions: PackedVector3Array = ball[0]
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	var sh := PackedFloat32Array()
	for p in positions:
		scales.append(Vector3.ONE * ball[1])
		rotations.append(Quaternion())
		opacities.append(0.98)
		sh.append_array([1.4, -1.4, -1.4])
	var data := GaussianData.new()
	data.resize(positions.size())
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(sh)
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if world.bake_hlod() != OK:
		return null
	var path := "user://omni_faces_%d_%d.gsplatworld" % [OS.get_process_id(), Time.get_ticks_usec()]
	if world.save_hlod_paged(path) != OK:
		return null
	_paged_paths.append(path)
	var node := GaussianSplatWorld3D.new()
	node.set_auto_apply_on_ready(false)
	node.world = ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)
	node.set_hlod_tau_px(1.0)
	return node


func _build_room() -> void:
	_scene = Node3D.new()
	get_root().add_child(_scene)
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color(0.1, 0.1, 0.1)
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	_scene.add_child(world_environment)
	_camera = Camera3D.new()
	_camera.near = 0.05
	_scene.add_child(_camera)
	_camera.make_current()
	_lamp = OmniLight3D.new()
	_lamp.position = LAMP
	_lamp.omni_range = 9.0
	_lamp.light_energy = 1.5
	_lamp.shadow_enabled = true
	_scene.add_child(_lamp)
	for face in FACES:
		var wall := MeshInstance3D.new()
		var box := BoxMesh.new()
		box.size = Vector3.ONE * 2.0 * ROOM + (Vector3.ONE * 0.4 - (FACES[face] as Vector3).abs() * (2.0 * ROOM + 0.2))
		wall.mesh = box
		wall.position = LAMP + (FACES[face] as Vector3) * (ROOM + 0.1)
		_scene.add_child(wall)
		if face == "left":
			_left_wall = wall


func _look(from: Vector3, direction: Vector3, fov := 90.0) -> void: # 90 degrees: exactly one cube face.
	_camera.fov = fov
	_camera.look_at_from_position(from, from + direction, Vector3.FORWARD if absf(direction.normalized().y) > 0.9 else Vector3.UP)


# The view, once it stands still: the shadow map of a changed caster is there a frame later.
func _picture() -> Image:
	var previous: Image = null
	var equal := 0
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	while equal < 3:
		await GsRuntimeReport.frame_drawn()
		var img := get_root().get_texture().get_image()
		if img == null or img.is_empty() or img.get_size() != VIEW:
			_fail("missing or incorrectly sized room image")
			return null
		equal = equal + 1 if previous != null and img.get_data() == previous.get_data() else 0
		previous = img
		if not _check(Time.get_ticks_msec() < limit, "the picture never stood still"):
			return null
	return previous


func _save(img: Image, name: String) -> void:
	var dir := OS.get_environment("GODOTGS_OMNI_FACES_IMAGES")
	if not dir.is_empty():
		img.save_png(dir.path_join("omni_faces_%s.png" % name))


func _mesh(at: Vector3) -> MeshInstance3D:
	var node := MeshInstance3D.new()
	var sphere := SphereMesh.new()
	sphere.radius = RADIUS
	sphere.height = 2.0 * RADIUS
	node.mesh = sphere
	var red := StandardMaterial3D.new()
	red.albedo_color = Color(1.0, 0.1, 0.1)
	red.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	node.material_override = red
	node.position = at
	return node


func _at_seam(x: int, y: int) -> bool:
	var d := _camera.project_ray_normal(Vector2(x + 0.5, y + 0.5)).abs()
	var sorted := [d.x, d.y, d.z]
	sorted.sort()
	return sorted[1] > SEAM * sorted[2]


# The largest and the mean change of brightness between two pictures, outside the caster's own outline and off the seams.
func _difference(a: Image, b: Image, caster: Vector3) -> Dictionary:
	var to_caster := caster - _camera.global_position
	var outline := cos(asin(OUTLINE * RADIUS / to_caster.length()) + OUTLINE_MARGIN)
	to_caster = to_caster.normalized()
	var worst := 0.0
	var sum := 0.0
	var count := 0
	var seam := 0.0
	for y in range(0, VIEW.y, 2):
		for x in range(0, VIEW.x, 2):
			if _camera.project_ray_normal(Vector2(x + 0.5, y + 0.5)).dot(to_caster) > outline:
				continue
			var d := absf(a.get_pixel(x, y).g - b.get_pixel(x, y).g)
			if _at_seam(x, y):
				seam = maxf(seam, d)
				continue
			worst = maxf(worst, d)
			sum += d
			count += 1
	return {"worst": worst, "mean": sum / maxf(1.0, count), "seam": seam}


func _set_casting(caster: Node3D, on: bool) -> void:
	if caster is MeshInstance3D:
		caster.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_ON if on else GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	else:
		caster.call("set_cast_shadow", on)


# One caster: all views from the lamp with and without its shadow, then one view that must show the shadow.
func _run_case(label: String, caster: Node3D, at: Vector3) -> bool:
	if not _check(caster != null, "%s: the caster could not be built" % label):
		return false
	_scene.add_child(caster)
	if caster is GaussianSplatWorld3D:
		caster.apply_world()
	var dark := []
	var worst := 0.0
	var seam := 0.0
	var plain := {}
	var direction := (at - LAMP).normalized()
	var side := direction.cross(Vector3.UP if absf(direction.y) < 0.9 else Vector3.RIGHT).normalized()
	# The caster must be drawn before its shadow means anything.
	_look(LAMP, direction)
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	while true:
		var ready := await _picture()
		if ready == null:
			return false
		var c := ready.get_pixel(VIEW.x / 2, VIEW.y / 2)
		# The deadline first: a caster that appears late is a failure, too.
		if not _check(Time.get_ticks_msec() < limit, "%s: the caster was not in the image in time: %s" % [label, c]):
			return false
		if c.r > 2.0 * c.g:
			break
	var views := FACES.duplicate()
	views["wide"] = direction
	for casting in [false, true]:
		_set_casting(caster, casting)
		for face in views:
			_look(LAMP, views[face], WIDE_FOV if face == "wide" else 90.0)
			var img := await _picture()
			if img == null:
				return false
			_save(img, "%s_%s_%s" % [label, face, "shadow" if casting else "plain"])
			if not casting:
				plain[face] = img
				continue
			var change := _difference(plain[face], img, at)
			worst = maxf(worst, change["worst"])
			seam = maxf(seam, change["seam"])
			if change["worst"] > LIT_LIMIT:
				dark.append("%s by %.2f (mean %.3f)" % [face, change["worst"], change["mean"]])
	# From beside the lamp the shadow shows: the wall behind the caster gets darker where the lamp's ray through it ends.
	# For a caster in a corner also on the other two walls, a little past the edge and well inside the shadow.
	var from := LAMP + side * 1.2
	var probes := {"middle": direction}
	for face in FACES:
		var normal: Vector3 = FACES[face]
		if direction.dot(normal) > 0.3 and direction.abs().max_axis_index() != normal.abs().max_axis_index():
			probes[face] = direction.slerp(normal, 0.6 * asin(RADIUS / AWAY) / direction.angle_to(normal))
	var shadows := {}
	for on in [true, false]:
		_set_casting(caster, on)
		for probe in probes:
			var shadow_at := LAMP + (probes[probe] as Vector3) * _wall_distance(probes[probe])
			_look(from, shadow_at - from)
			var img := await _picture()
			if img == null:
				return false
			_save(img, "%s_shadow_%s_%s" % [label, probe, "on" if on else "off"])
			shadows[probe] = (shadows.get(probe, []) as Array) + [img.get_pixel(VIEW.x / 2, VIEW.y / 2).g]
	_metrics["cases"][label] = {"worst_change": worst, "seam_change": seam, "dark": dark, "shadow_with_and_without": shadows}
	if label in ["object_right", "world_right"] and not await _side_lights(caster, at, label):
		return false
	caster.queue_free()
	await process_frame
	for probe in shadows:
		if not _check(shadows[probe][0] < 0.6 * shadows[probe][1], "%s: no shadow on the wall at '%s': %f with, %f without" % [label, probe, shadows[probe][0], shadows[probe][1]]):
			return false
	return _check(dark.is_empty(), "%s: walls get darker although the shadow is hidden behind the caster: %s" % [label, ", ".join(dark)])


# Green at the shadow centre and at an exposed point in the same picture. The narrow view uses only the centre.
func _wall_sample(label: String, beside := VIEW / 2) -> Vector2:
	var img := await _picture()
	if img == null:
		return Vector2(-1.0, -1.0)
	_save(img, label)
	return Vector2(img.get_pixel(VIEW.x / 2, VIEW.y / 2).g, img.get_pixelv(beside).g)


func _side_lights(caster: Node3D, at: Vector3, label: String) -> bool:
	# Let the sun in from the left. From beside the lamp both the caster and its shadow fit in the wide view.
	_lamp.hide()
	_left_wall.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	var from := LAMP + Vector3.BACK * 1.2
	var to_wall := LAMP + Vector3.RIGHT * ROOM - from
	var to_ball := at - from
	var outline := asin(OUTLINE * RADIUS / to_ball.length()) + OUTLINE_MARGIN
	var separation := to_wall.angle_to(to_ball)
	for kind in ["sun", "spot", "omni"]:
		var name := "%s_side_%s" % [label, kind]
		_look(from, to_wall)
		if not _check(separation > outline and separation + outline < deg_to_rad(_camera.fov / 2.0),
				"%s: caster overlaps the wall probe or leaves the view" % name):
			return false
		# 1.25 m above centre is 22.6 degrees off the lamp axis. The ball including its
		# splat outline and filter covers less than 15 degrees from the lamp.
		var exposed_at := LAMP + Vector3.RIGHT * ROOM + Vector3.UP * 1.25
		var beside := Vector2i(_camera.unproject_position(exposed_at))
		if not _check(Rect2i(Vector2i.ZERO, VIEW).has_point(beside), "%s: exposed probe leaves the view" % name):
			return false
		var light: Light3D = {"sun": DirectionalLight3D, "spot": SpotLight3D, "omni": OmniLight3D}[kind].new()
		light.light_energy = _lamp.light_energy
		light.shadow_enabled = true
		if light is SpotLight3D:
			light.spot_range = _lamp.omni_range
		elif light is OmniLight3D:
			light.omni_range = _lamp.omni_range
		_scene.add_child(light)
		light.look_at_from_position(LAMP, at)
		_set_casting(caster, false)
		var lit := await _wall_sample(name + "_lit", beside)
		_set_casting(caster, not OS.get_cmdline_user_args().has("skip-side-caster"))
		var shadow := await _wall_sample(name + "_shadow", beside)
		if not OS.get_cmdline_user_args().has("keep-light-on"):
			light.light_energy = 0.0
		var zero := await _wall_sample(name + "_zero", beside)
		_scene.remove_child(light)
		var removed := await _wall_sample(name + "_removed", beside)
		_metrics["side_views"][name] = {"lit": lit.x, "shadow": shadow.x, "zero": zero.x, "removed": removed.x,
				"beside": {"lit": lit.y, "casting": shadow.y, "zero": zero.y, "removed": removed.y}}
		if _failed or not (_check(lit.x > removed.x + LIT_LIMIT, "%s: no light on the wall" % name)
				and _check(shadow.x < 0.6 * lit.x, "%s: missing splat shadow on the mesh" % name)
				and _check(shadow.y > removed.y + LIT_LIMIT and absf(shadow.y - lit.y) < LIT_LIMIT,
						"%s: direct light lost beside the shadow" % name)
				and _check(absf(zero.y - removed.y) < LIT_LIMIT, "%s: energy zero differs from removed beside the shadow" % name)
				and _check(absf(zero.x - removed.x) < LIT_LIMIT, "%s: energy zero differs from removed" % name)):
			light.free()
			return false
		if caster is GaussianSplatWorld3D and kind != "sun":
			# Narrow the view until even its diagonal cannot reach the ball. Toggle casting here to avoid
			# mistaking a cached shadow from the wide view for a new one. Local lights use the main view's
			# world draw list (#1424), so record the actual contrast without claiming offscreen support.
			_look(from, to_wall, 6.0)
			var diagonal := atan(sqrt(2.0) * tan(deg_to_rad(_camera.fov / 2.0)))
			if not _check(separation > diagonal + outline, "%s: caster still in view" % name):
				light.free()
				return false
			var ambient := (await _wall_sample(name + "_narrow_removed")).x
			_set_casting(caster, false)
			light.light_energy = _lamp.light_energy
			_scene.add_child(light)
			var exposed := (await _wall_sample(name + "_narrow_lit")).x
			_set_casting(caster, true)
			var shaded := (await _wall_sample(name + "_narrow_shadow")).x
			_metrics["offscreen_world"][kind] = {"scope": "diagnostic_only", "removed": ambient,
					"lit": exposed, "casting": shaded, "difference": exposed - shaded}
			if _failed or not _check(exposed > ambient + LIT_LIMIT, "%s: no light in the narrow view" % name):
				return false
		light.free()
	_lamp.show()
	_left_wall.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_ON
	return true


func _wall_distance(direction: Vector3) -> float:
	return ROOM / maxf(absf(direction.x), maxf(absf(direction.y), absf(direction.z)))


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		return
	get_root().size = VIEW
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	ProjectSettings.set_setting("rendering/gaussian_splatting/animation/wind_enabled", false)
	ProjectSettings.emit_signal("settings_changed")
	_build_room()
	var places := FACES.duplicate()
	places["corner"] = Vector3(1.0, 0.9, -0.95) # Reaches the views of three faces.
	for place in ["down", "right", "corner"]:
		var at: Vector3 = LAMP + (places[place] as Vector3).normalized() * AWAY
		if not await _run_case("mesh_" + place, _mesh(at), at):
			return
	for place in places:
		var at: Vector3 = LAMP + (places[place] as Vector3).normalized() * AWAY
		if not await _run_case("object_" + place, _object(at), at):
			return
	for place in ["down", "right", "corner"]:
		var at: Vector3 = LAMP + (places[place] as Vector3).normalized() * AWAY
		if not await _run_case("world_" + place, _world(at), at):
			return
	if not _check(_metrics["side_views"].size() == 6 and _metrics["offscreen_world"].size() == 2,
			"missing side views or offscreen world diagnostics"):
		return
	_scene.queue_free()
	var limit := Time.get_ticks_msec() + 20_000
	while not _paged_paths.is_empty() and Time.get_ticks_msec() < limit:
		await GsRuntimeReport.frame_drawn()
		if DirAccess.remove_absolute(ProjectSettings.globalize_path(_paged_paths[-1])) == OK:
			_paged_paths.pop_back()
	if not _check(_paged_paths.is_empty(), "a paged world file was not released"):
		return
	_metrics["omni_faces_status"] = "passed"
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_report.emit_pass()
	quit(0)
