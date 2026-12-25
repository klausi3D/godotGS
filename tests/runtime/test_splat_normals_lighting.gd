extends SceneTree

# Real-time light on splats with and without stored normals (#1862).
#
# The scene is a ball of flat splats: the thin axis of every splat points away from the centre, and every splat is turned
# about that axis by its own angle. One sun shines along +X and the camera looks along -Z. The light has two sides, so the
# left and the right of the ball are bright and the middle is dark. The oracle is the same ball with its exact normals
# stored in the asset.
#
# A source without normals must look like that ball, however it gets into the scene: the renderer then takes the thin axis.
# A stored normal must turn with the node, and with nothing else: the turned ball with normals must look like the turned ball
# without them, and like the same ball that was turned in its data.
#
# A second ball has round splats, which have no thinnest axis: without normals they take their Y axis, and a sun that is only
# pitched, the usual one, must light them like splats with that normal.
#
# GODOTGS_NORMALS_IMAGES=<dir> writes images for a person to look at.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Splat Normals In Sunlight"
const VIEW := Vector2i(256, 256)
const COUNT := 3000
const FLAT := Vector3(0.06, 0.06, 0.006) # Sigma in metres; the ball has a radius of 1 m. The thin axis is z.
const ROUND := Vector3(0.06, 0.06, 0.06) # The largest one.
const PITCH := Vector3(-60.0, 0.0, 0.0) # Degrees, for the round splats. Y gets 0.87 of the light, Z 0.5 and X none.
const STARTUP_MSEC := 60_000
const TIMEOUT_MSEC := 240_000
const TURN := Vector3(0.45, 0.8, 0.3) # Euler angles of the turned node.
const SAME_LIMIT := 0.02 # Mean difference of a pixel of the ball. The wrong normals differ by 0.07 and more.
const SIDES_OVER_MIDDLE := 0.06 # The sides of a lit ball are brighter than its middle by at least this. 0 for wrong normals.

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"normals_status": "not_started", "cases": {}}
var _deadline := 0
var _failed := false
var _scene: Node3D
var _sun: DirectionalLight3D
var _paths: Array[String] = []

var _positions := PackedVector3Array()
var _normals := PackedVector3Array()
var _rotations: Array[Quaternion] = []
var _scales := PackedVector3Array()


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	if _failed:
		return
	_failed = true
	_metrics["normals_status"] = "failed"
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


func _make_ball() -> void:
	for i in COUNT:
		var h := 1.0 - (2.0 * i + 1.0) / COUNT
		var a := i * PI * (3.0 - sqrt(5.0))
		var q := sqrt(1.0 - h * h)
		var normal := Vector3(q * cos(a), h, q * sin(a))
		# On a 1/256 m grid: save_hlod_paged() needs centres that survive float reconstruction exactly (#1314).
		_positions.append((normal * 256.0).round() / 256.0)
		_normals.append(normal)
		_scales.append(FLAT)
		_rotations.append((Quaternion(Vector3.BACK, normal) * Quaternion(Vector3.BACK, i * 0.7)).normalized())


# The same ball with round splats of several sizes. A few thin ones hide inside it, because the pages of a baked world store each axis of the
# scale in its own range: only in such a mix does a compressed world read three unequal scales for a round splat.
func _make_round() -> void:
	for i in COUNT:
		if i % 8 == 0:
			_positions[i] = (_positions[i] * 128.0).round() / 256.0
			_scales[i] = Vector3(0.05, 0.02, 0.003)
		else:
			_normals[i] = Vector3.UP
			_rotations[i] = Quaternion.IDENTITY
			_scales[i] = ROUND * (0.8 + 0.2 * fposmod(i * 0.618, 1.0))


func _path(extension: String) -> String:
	var path := "user://normals_%d_%d.%s" % [OS.get_process_id(), Time.get_ticks_usec(), extension]
	_paths.append(path)
	if extension == "ply":
		_paths.append(path.get_basename() + ".gsplatcache")
	return path


# The ball as an asset that a script fills. `turn` turns the data itself.
func _asset(with_normals: bool, turn := Quaternion.IDENTITY) -> GaussianSplatAsset:
	var positions := PackedFloat32Array()
	var normals := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var opacities := PackedFloat32Array()
	var colors := PackedFloat32Array()
	for i in COUNT:
		var p := turn * _positions[i]
		var n := turn * _normals[i]
		var r := (turn * _rotations[i]).normalized()
		positions.append_array([p.x, p.y, p.z])
		normals.append_array([n.x, n.y, n.z])
		scales.append_array([_scales[i].x, _scales[i].y, _scales[i].z])
		rotations.append_array([r.w, r.x, r.y, r.z])
		opacities.append(3.0)
		colors.append_array([0.0, 0.0, 0.0])
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(COUNT)
	asset.set_positions(positions)
	asset.set_scales(scales)
	asset.set_rotations(rotations)
	asset.set_sh_dc_coefficients(colors)
	asset.set_opacity_logits(opacities)
	if with_normals:
		asset.set_normals(normals)
	return asset


func _write_ply(with_normals: bool) -> String:
	var path := _path("ply")
	var names := ["x", "y", "z"] + (["nx", "ny", "nz"] if with_normals else [])
	names += ["f_dc_0", "f_dc_1", "f_dc_2", "opacity", "scale_0", "scale_1", "scale_2", "rot_0", "rot_1", "rot_2", "rot_3"]
	var file := FileAccess.open(path, FileAccess.WRITE)
	file.store_string("ply\nformat binary_little_endian 1.0\nelement vertex %d\n" % COUNT)
	for name in names:
		file.store_string("property float %s\n" % name)
	file.store_string("end_header\n")
	for i in COUNT:
		var p := _positions[i]
		var n := _normals[i]
		var r := _rotations[i]
		var values := [p.x, p.y, p.z] + ([n.x, n.y, n.z] if with_normals else [])
		values += [0.0, 0.0, 0.0, 3.0, log(_scales[i].x), log(_scales[i].y), log(_scales[i].z), r.w, r.x, r.y, r.z]
		for value in values:
			file.store_float(value)
	file.close()
	return path


# SPZ version 2: a header of 16 bytes and the gzipped columns. The format has no normals.
func _write_spz() -> String:
	var path := _path("spz")
	var at := PackedByteArray()
	var scales := PackedByteArray()
	var turns := PackedByteArray()
	for i in COUNT:
		for axis in 3:
			var fixed := roundi(_positions[i][axis] * 4096.0)
			at.append_array([fixed & 0xff, (fixed >> 8) & 0xff, (fixed >> 16) & 0xff])
			scales.append(roundi((log(_scales[i][axis]) + 10.0) * 16.0))
		var r := _rotations[i] if _rotations[i].w >= 0.0 else -_rotations[i]
		for value in [r.x, r.y, r.z]:
			turns.append(clampi(roundi(value * 127.5 + 127.5), 0, 255))
	var payload := at
	var alphas := PackedByteArray()
	alphas.resize(COUNT)
	alphas.fill(243) # sigmoid(3)
	var colors := PackedByteArray()
	colors.resize(3 * COUNT)
	colors.fill(128)
	payload.append_array(alphas)
	payload.append_array(colors)
	payload.append_array(scales)
	payload.append_array(turns)
	var file := FileAccess.open(path, FileAccess.WRITE)
	file.store_32(0x5053474e)
	file.store_32(2)
	file.store_32(COUNT)
	for value in [0, 12, 0, 0]: # SH degree, fraction bits, flags, reserved.
		file.store_8(value)
	file.store_buffer(payload.compress(FileAccess.COMPRESSION_GZIP))
	file.close()
	return path


func _node(asset: GaussianSplatAsset) -> GaussianSplatNode3D:
	var node := GaussianSplatNode3D.new()
	node.splat_asset = asset
	return node


func _file_asset(path: String) -> GaussianSplatAsset:
	var asset := GaussianSplatAsset.new()
	return asset if asset.load_from_file(path) == OK else null


func _script_node() -> GaussianSplatNode3D:
	var colors := PackedColorArray()
	var opacities := PackedFloat32Array()
	var sh := PackedFloat32Array()
	for i in COUNT:
		opacities.append(0.9526)
		sh.append_array([0.0, 0.0, 0.0])
	var node := GaussianSplatNode3D.new()
	_scene.add_child(node)
	node.set_splat_data(_positions, colors, _scales, opacities, _rotations, sh)
	return node


# What scripts/bake_gsplatworld.gd does with a file, and then the paged world that the HLOD route draws.
# `compressed` is the way of a large world: a plain file, and its package from the out-of-core builder with the GSQ codec.
func _world(path: String, compressed := false) -> GaussianSplatWorld3D:
	var container := GaussianSplatContainer.new()
	container.add_child(_node(_file_asset(path)))
	container.merge_children()
	var world := container.export_world_resource()
	container.free()
	if world == null:
		return null
	var out := _path("gsplatworld")
	if compressed:
		var plain := _path("gsplatworld")
		if world.save_to_file(plain) != OK:
			return null
		var report := GaussianSplatHlodAutoTree.build(plain, out, {
			"scratch_dir": ProjectSettings.globalize_path("user://"), "source_fingerprint": "0".repeat(64), "worker_count": 2,
			"codec": "gsq", "limits": {"max_ram_bytes": 1 << 30, "max_scratch_bytes": 1 << 30, "max_output_bytes": 1 << 30,
				"deadline_sec": 60.0}})
		if int(report.get("error", FAILED)) != OK:
			print("The tree builder failed: %s" % report)
			return null
	elif world.bake_hlod() != OK or world.save_hlod_paged(out) != OK:
		return null
	var node := GaussianSplatWorld3D.new()
	node.set_auto_apply_on_ready(false)
	node.world = ResourceLoader.load(out, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)
	node.set_hlod_tau_px(0.25)
	return node


func _build_scene() -> void:
	_scene = Node3D.new()
	get_root().add_child(_scene)
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_DISABLED
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	_scene.add_child(world_environment)
	var camera := Camera3D.new()
	camera.fov = 50.0
	camera.position = Vector3(0.0, 0.0, 3.0)
	_scene.add_child(camera)
	camera.make_current()
	_sun = DirectionalLight3D.new()
	_scene.add_child(_sun)
	_sun.look_at_from_position(Vector3.ZERO, Vector3.RIGHT) # Shines along +X.


# The view, once it stands still and shows the ball.
func _picture(label: String) -> Image:
	var previous: Image = null
	var equal := 0
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	while equal < 3:
		await GsRuntimeReport.frame_drawn()
		var img := get_root().get_texture().get_image()
		var shows := img.get_pixel(VIEW.x / 2, VIEW.y / 2).g > 0.02
		equal = equal + 1 if shows and previous != null and img.get_data() == previous.get_data() else 0
		previous = img
		if not _check(Time.get_ticks_msec() < limit, "%s: the ball was not in the image in time, or never stood still" % label):
			return null
	return previous


# Mean over the pixels inside the ball's outline. A radius of 1 m at 3 m and 50 degrees is 97 pixels.
func _difference(a: Image, b: Image) -> float:
	var sum := 0.0
	var count := 0
	for y in range(0, VIEW.y, 2):
		for x in range(0, VIEW.x, 2):
			if Vector2(x - VIEW.x / 2, y - VIEW.y / 2).length() < 90.0:
				sum += absf(a.get_pixel(x, y).g - b.get_pixel(x, y).g)
				count += 1
	return sum / count


func _mean(img: Image, from: Vector2i, to: Vector2i) -> float:
	var sum := 0.0
	for y in range(from.y, to.y):
		for x in range(from.x, to.x):
			sum += img.get_pixel(x, y).g
	return sum / ((to.x - from.x) * (to.y - from.y))


# How much brighter the sides are than the middle. The colour without light is the same everywhere.
func _gradient(img: Image) -> float:
	var sides := _mean(img, Vector2i(48, 108), Vector2i(68, 148)) + _mean(img, Vector2i(188, 108), Vector2i(208, 148))
	return 0.5 * sides - _mean(img, Vector2i(118, 108), Vector2i(138, 148))


func _shoot(label: String, node: Node3D, turned := false) -> Image:
	if not _check(node != null, "%s: could not be built" % label):
		return null
	if node.get_parent() == null:
		_scene.add_child(node)
	if turned:
		node.rotation = TURN
	if node is GaussianSplatWorld3D:
		node.apply_world()
	var img := await _picture(label)
	node.queue_free()
	await process_frame
	var dir := OS.get_environment("GODOTGS_NORMALS_IMAGES")
	if img != null and not dir.is_empty():
		img.save_png(dir.path_join("normals_%s.png" % label))
	return img


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		return
	get_root().size = VIEW
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	ProjectSettings.set_setting("rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled", true)
	ProjectSettings.set_setting("rendering/gaussian_splatting/animation/wind_enabled", false)
	# All of the sun and half of the captured colour: the light side is then far brighter than the dark one, however light is added.
	ProjectSettings.set_setting("rendering/gaussian_splatting/lighting/direct_light_scale", 1.0)
	ProjectSettings.set_setting("rendering/gaussian_splatting/lighting/indirect_sh_scale", 0.5)
	ProjectSettings.emit_signal("settings_changed")
	_make_ball()
	_build_scene()
	var turn := Basis.from_euler(TURN).get_rotation_quaternion()
	var ply := _write_ply(false)
	var ply_normals := _write_ply(true)

	_sun.visible = false
	var dark := await _shoot("no_sun", _node(_asset(true)))
	if dark == null:
		return
	_sun.visible = true
	var exact := await _shoot("exact", _node(_asset(true)))
	if exact == null:
		return
	var exact_turned := await _shoot("exact_turned_in_data", _node(_asset(true, turn)))
	if exact_turned == null:
		return
	# The sun must do something, and the exact ball must show it, or equal pictures would prove nothing.
	_metrics["sun"] = _difference(dark, exact)
	_metrics["exact_gradient"] = _gradient(exact)
	if not _check(_metrics["sun"] > 0.05, "the sun does not light the splats: %f" % _metrics["sun"]):
		return
	if not _check(_metrics["exact_gradient"] > SIDES_OVER_MIDDLE, "the exact ball has no light gradient: %f" % _metrics["exact_gradient"]):
		return

	# Every case is measured before any is judged, so that a failure names all of them.
	var wrong := PackedStringArray()
	for label in ["asset", "ply", "spz", "script", "world", "asset_turned", "world_turned", "normals_ply", "normals_turned",
			"normals_ply_turned", "normals_world_turned"]:
		var node: Node3D
		match label:
			"asset", "asset_turned": node = _node(_asset(false))
			"ply": node = _node(_file_asset(ply))
			"spz": node = _node(_file_asset(_write_spz()))
			"script": node = _script_node()
			"world", "world_turned": node = _world(ply)
			"normals_turned": node = _node(_asset(true))
			"normals_ply", "normals_ply_turned": node = _node(_file_asset(ply_normals))
			"normals_world_turned": node = _world(ply_normals)
		var turned: bool = label.ends_with("turned")
		var img := await _shoot(label, node, turned)
		if img == null:
			return
		var difference := _difference(img, exact_turned if turned else exact)
		var gradient := _gradient(img)
		_metrics["cases"][label] = {"difference": difference, "gradient": gradient}
		if difference > SAME_LIMIT or gradient < SIDES_OVER_MIDDLE:
			wrong.append("%s (difference %.3f, sides over middle %.3f)" % [label, difference, gradient])
		else:
			_report.ok()

	# The round splats. No gradient here: they all have the same normal.
	_make_round()
	_sun.rotation_degrees = PITCH
	_sun.visible = false
	var round_dark := await _shoot("round_no_sun", _node(_asset(true)))
	if round_dark == null:
		return
	_sun.visible = true
	var round_exact := await _shoot("round_exact", _node(_asset(true)))
	if round_exact == null:
		return
	_metrics["round_sun"] = _difference(round_dark, round_exact)
	if not _check(_metrics["round_sun"] > 0.05, "the sun does not light the round splats: %f" % _metrics["round_sun"]):
		return
	var round_ply := _write_ply(false)
	for label in ["round_asset", "round_ply", "round_spz", "round_script", "round_world", "round_world_gsq"]:
		var node: Node3D
		match label:
			"round_asset": node = _node(_asset(false))
			"round_ply": node = _node(_file_asset(round_ply))
			"round_spz": node = _node(_file_asset(_write_spz()))
			"round_script": node = _script_node()
			"round_world": node = _world(round_ply)
			"round_world_gsq": node = _world(round_ply, true)
		var img := await _shoot(label, node)
		if img == null:
			return
		var difference := _difference(img, round_exact)
		_metrics["cases"][label] = {"difference": difference}
		if difference > SAME_LIMIT:
			wrong.append("%s (difference %.3f)" % [label, difference])
		else:
			_report.ok()

	_scene.queue_free()
	var limit := Time.get_ticks_msec() + 20_000
	while not _paths.is_empty() and Time.get_ticks_msec() < limit:
		await GsRuntimeReport.frame_drawn()
		if not FileAccess.file_exists(_paths[-1]) or DirAccess.remove_absolute(ProjectSettings.globalize_path(_paths[-1])) == OK:
			_paths.pop_back()
	if not _check(_paths.is_empty(), "a file was not released: %s" % ", ".join(_paths)):
		return
	if not _check(wrong.is_empty(), "lit unlike the ball with exact normals: %s" % ", ".join(wrong)):
		return
	_metrics["normals_status"] = "passed"
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	_report.emit_pass()
	quit(0)
