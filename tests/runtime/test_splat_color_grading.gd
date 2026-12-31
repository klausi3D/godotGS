extends SceneTree

# Two opaque patches in the same view exercise the world and object grading rows independently.
# Leave the splat settings at their defaults and light the scene only with the captured colour.
const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Splat Color Grading"
const GRADING := &"rendering/color_grading"
const BASE := Color(0.25, 0.375, 0.1875)
const OBJECT_AT := Vector3(-0.9, 0.0, 0.0)
const WORLD_AT := Vector3(0.9, 0.0, 0.0)
const STARTUP_MSEC := 30_000
# Allow RGB packing, image quantization and the small residual transparency of the patches.
const TOLERANCE := 5.0 / 255.0

var _report := GsRuntimeReport.new(SCENARIO)
var _camera: Camera3D
var _failed := false


func _init() -> void:
	call_deferred("_run")


func _check(condition: bool, message: String) -> bool:
	if condition:
		_report.ok()
	else:
		_failed = true
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, message])
	return condition


func _make_walls(object: GaussianSplatNode3D, world: GaussianSplatWorld3D) -> bool:
	var object_positions := PackedFloat32Array()
	var object_scales := PackedFloat32Array()
	var object_rotations := PackedFloat32Array()
	var logits := PackedFloat32Array()
	var world_positions := PackedVector3Array()
	var world_scales := PackedVector3Array()
	var world_rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	var object_dc := PackedFloat32Array()
	var world_dc := PackedFloat32Array()
	var encoded_object := PackedFloat32Array([BASE.r - 0.5, BASE.g - 0.5, BASE.b - 0.5])
	# Raw GaussianData uses legacy DC: RGB = 1.5 * sigmoid(DC) - 0.25.
	var encoded_world := PackedFloat32Array()
	for channel: float in [BASE.r, BASE.g, BASE.b]:
		encoded_world.append(log((channel + 0.25) / (1.25 - channel)))
	var scale := Vector3(0.045, 0.045, 0.006)
	for y in range(-12, 13):
		for x in range(-12, 13):
			var p := Vector3(x * 0.038, y * 0.038, 0.0)
			object_positions.append_array([p.x, p.y, p.z])
			object_scales.append_array([scale.x, scale.y, scale.z])
			object_rotations.append_array([0.0, 0.0, 0.0, 1.0])
			logits.append(6.0)
			# V4 needs centres that survive the relative-to-absolute float round trip (#1314).
			world_positions.append(((p + WORLD_AT) * 256.0).round() / 256.0)
			world_scales.append(scale)
			world_rotations.append(Quaternion.IDENTITY)
			opacities.append(1.0 / (1.0 + exp(-6.0)))
			object_dc.append_array(encoded_object)
			world_dc.append_array(encoded_world)
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(logits.size())
	asset.set_positions(object_positions)
	asset.set_scales(object_scales)
	asset.set_rotations(object_rotations)
	asset.set_opacity_logits(logits)
	asset.set_sh_dc_coefficients(object_dc)
	object.splat_asset = asset
	object.position = OBJECT_AT

	var data := GaussianData.new()
	data.resize(opacities.size())
	data.set_positions(world_positions)
	data.set_scales(world_scales)
	data.set_rotations(world_rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(world_dc)
	var resource := GaussianSplatWorld.new()
	resource.gaussian_data = data
	if not _check(resource.bake_hlod() == OK, "Could not bake the synthetic world"):
		return false
	world.world = resource
	return true


func _pixel(image: Image, at: Vector3) -> Color:
	var centre := Vector2i(_camera.unproject_position(at))
	return image.get_pixel(centre.x, centre.y)


func _expected(ev: float) -> Color:
	# Exposure scales the encoded DC colour by 2^EV before lighting. The other grading controls are neutral.
	return BASE * pow(2.0, ev)


func _difference(a: Color, b: Color) -> float:
	return maxf(absf(a.r - b.r), maxf(absf(a.g - b.g), absf(a.b - b.b)))


func _patch(image: Image, at: Vector3, expected: Color, label: String) -> void:
	if not _check(image != null and not image.is_empty(), label + ": missing frame"):
		return
	var drawn := _pixel(image, at)
	var message := "%s drew %s, expected %s (RGB tolerance %.4f)" % [label, drawn, expected, TOLERANCE]
	if _check(_difference(drawn, expected) <= TOLERANCE, message):
		print(message)


func _stable_picture(world: GaussianSplatWorld3D, object_color: Color, world_color: Color, phase: String) -> Image:
	var deadline := Time.get_ticks_msec() + STARTUP_MSEC
	var previous: Image
	var last: Image
	while Time.get_ticks_msec() < deadline:
		await GsRuntimeReport.frame_drawn()
		var image := get_root().get_texture().get_image()
		var renderer := world.get_renderer()
		var stats := renderer.get_render_stats() if renderer != null else {}
		if image == null or image.is_empty() or stats.get("hlod_reason") != "active":
			previous = null
			continue
		last = image
		if _difference(_pixel(image, OBJECT_AT), object_color) > TOLERANCE or _difference(_pixel(image, WORLD_AT), world_color) > TOLERANCE:
			previous = null
			continue
		if previous != null and image.get_data() == previous.get_data() and Time.get_ticks_msec() < deadline:
			_report.ok()
			return image
		previous = image
	if last != null:
		_patch(last, OBJECT_AT, object_color, phase + " last object")
		_patch(last, WORLD_AT, world_color, phase + " last world")
	_check(false, phase + ": world and object did not draw the expected stable picture on HLOD")
	return null


func _save_scene(scene: Node3D, world: GaussianSplatWorld, asset: GaussianSplatAsset, path: String) -> bool:
	# Keep both payloads external. Serializing an inline asset queries the empty default
	# asset's data getters. Only the two live grading resources need to be embedded.
	var world_path := path.get_basename() + ".gsplatworld"
	var object_path := path.get_basename() + ".ply"
	if not _check(world.save_hlod_paged(world_path) == OK, "Could not save the synthetic V4 HLOD package"):
		return false
	if not _check(asset.is_loaded() and asset.save_to_file(object_path) == OK, "Could not save the synthetic object"):
		return false
	world.resource_path = world_path
	asset.resource_path = object_path
	var packed := PackedScene.new()
	if not _check(packed.pack(scene) == OK, "Could not pack the two graded walls"):
		return false
	return _check(ResourceSaver.save(packed, path) == OK, "Could not save the graded scene")


func _check_reload(path: String, old_world: GaussianSplatWorld, old_asset: GaussianSplatAsset,
		old_object_grade: ColorGradingResource, old_world_grade: ColorGradingResource) -> bool:
	var packed := ResourceLoader.load(path, "PackedScene", ResourceLoader.CACHE_MODE_IGNORE_DEEP) as PackedScene
	if not _check(packed != null, "Could not reload the scene from disk"):
		return false
	var scene := packed.instantiate()
	if not _check(scene != null, "Could not instantiate the reloaded scene"):
		return false
	get_root().add_child(scene)
	var ok := await _check_loaded_walls(scene, old_world, old_asset, old_object_grade, old_world_grade)
	scene.free()
	return ok


func _check_loaded_walls(scene: Node, old_world: GaussianSplatWorld, old_asset: GaussianSplatAsset,
		old_object_grade: ColorGradingResource, old_world_grade: ColorGradingResource) -> bool:
	var object := scene.get_node_or_null("Object") as GaussianSplatNode3D
	var world := scene.get_node_or_null("World") as GaussianSplatWorld3D
	if not _check(object != null and object.splat_asset != null and object.splat_asset != old_asset and
			object.splat_asset.is_loaded(), "Missing freshly loaded object asset"):
		return false
	if not _check(world != null and world.world != null and world.world != old_world, "Missing freshly loaded world"):
		return false
	if not _check(world.world.has_hlod_paged_source() and not world.world.has_resident_gaussian_data(),
			"Reload must open the V4 package as a paged world"):
		return false
	var object_grade := object.get(GRADING) as ColorGradingResource
	var world_grade := world.get(GRADING) as ColorGradingResource
	if not _check(object_grade != null and world_grade != null and object_grade != world_grade and
			object_grade != old_object_grade and world_grade != old_world_grade, "Expected two new grading resources"):
		return false
	if not _check(object_grade.enabled and object_grade.exposure == -1.0 and world_grade.enabled and world_grade.exposure == 1.0,
			"Reload must preserve active grades (object -1 EV, world +1 EV)"):
		return false

	# Keep the oracle independent of the loaded values. A swap of the GPU rows must fail.
	var image := await _stable_picture(world, _expected(-1.0), _expected(1.0), "Reload")
	if image == null:
		return false
	var stats := world.get_renderer().get_render_stats()
	if not _check(stats.get("hlod_streaming", false) and stats.get("hlod_stream_paged", false) and
			int(stats.get("hlod_world_draw_records", 0)) > 0 and int(stats.get("hlod_instance_draw_records", 0)) > 0,
			"Reload must draw both the paged HLOD world and the object"):
		return false
	_patch(image, OBJECT_AT, _expected(-1.0), "Reloaded object")
	_patch(image, WORLD_AT, _expected(1.0), "Reloaded world")

	object_grade.enabled = false
	await GsRuntimeReport.frame_drawn()
	image = get_root().get_texture().get_image()
	_patch(image, OBJECT_AT, BASE, "Reloaded object disabled")
	_patch(image, WORLD_AT, _expected(1.0), "Reloaded world still graded")

	world_grade.enabled = false
	await GsRuntimeReport.frame_drawn()
	image = get_root().get_texture().get_image()
	_patch(image, OBJECT_AT, BASE, "Reloaded object still neutral")
	_patch(image, WORLD_AT, BASE, "Reloaded world disabled")
	return not _failed


func _check_manual_bake() -> bool:
	# Only manual data supports baking. Check the reversible state, not visual parity with live grading (#1124).
	var manual := GaussianSplatNode3D.new()
	get_root().add_child(manual)
	manual.set_splat_data(PackedVector3Array([Vector3.ZERO]), PackedColorArray([BASE]))
	var grade := ColorGradingResource.new()
	grade.exposure = 1.0
	manual.set(GRADING, grade)
	if not _check(grade.enabled and not manual.is_color_grading_baked(), "Manual grading must start live"):
		return false
	if not _check(manual.bake_color_grading() == OK and manual.is_color_grading_baked() and not grade.enabled,
			"Baking manual data must disable live grading"):
		return false
	return _check(manual.restore_color_grading() == OK and not manual.is_color_grading_baked() and grade.enabled,
			"Restoring manual data must re-enable live grading")


func _run() -> void:
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		quit(1)
		return
	get_root().size = Vector2i(256, 256)
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_DISABLED
	_camera = Camera3D.new()
	_camera.position.z = 3.0
	_camera.environment = environment
	get_root().add_child(_camera)
	_camera.make_current()
	var object := GaussianSplatNode3D.new()
	var world := GaussianSplatWorld3D.new()
	if not _make_walls(object, world):
		object.free()
		world.free()
		quit(1)
		return
	var scene := Node3D.new()
	scene.name = "Walls"
	world.name = "World"
	object.name = "Object"
	scene.add_child(world)
	scene.add_child(object)
	world.owner = scene
	object.owner = scene
	get_root().add_child(scene)
	var baseline := await _stable_picture(world, BASE, BASE, "Baseline")
	if baseline == null:
		quit(1)
		return
	var renderer := world.get_renderer()
	# The instance ID of the prepared world: any number but 0, negative too. And how often its buffers were built.
	var source: int = renderer.get_render_stats().get("hlod_source_generation", 0)
	var builds: int = renderer.get_render_stats().get("hlod_bundle_builds", 0)
	_check(source != 0 and builds > 0, "The baseline must use a prepared world")

	var object_grade := ColorGradingResource.new()
	object_grade.exposure = 1.0
	object.set(GRADING, object_grade)
	await GsRuntimeReport.frame_drawn()
	var image := get_root().get_texture().get_image()
	_patch(image, OBJECT_AT, _expected(1.0), "Object assignment")
	_patch(image, WORLD_AT, BASE, "World while only the object is graded")

	var world_grade := ColorGradingResource.new()
	world_grade.exposure = -1.0
	# Use the property by name so this script still parses against the base binary.
	world.set(GRADING, world_grade)
	await GsRuntimeReport.frame_drawn()
	image = get_root().get_texture().get_image()
	_patch(image, WORLD_AT, _expected(-1.0), "World assignment")
	_patch(image, OBJECT_AT, _expected(1.0), "Object while the world has a different grade")

	object_grade.exposure = -1.0
	world_grade.exposure = 1.0
	await GsRuntimeReport.frame_drawn()
	image = get_root().get_texture().get_image()
	_patch(image, OBJECT_AT, _expected(-1.0), "Object resource edit")
	_patch(image, WORLD_AT, _expected(1.0), "World resource edit")

	# Check the grading-only interval before saving. Changing a resource path can rebuild the world.
	object.set(GRADING, null)
	world.set(GRADING, null)
	await GsRuntimeReport.frame_drawn()
	image = get_root().get_texture().get_image()
	_patch(image, OBJECT_AT, _pixel(baseline, OBJECT_AT), "Object reset")
	_patch(image, WORLD_AT, _pixel(baseline, WORLD_AT), "World reset")
	_check(image != null and image.get_data() == baseline.get_data(), "Resetting both grades must restore the first picture")
	_check(world.get_renderer() == renderer and renderer.get_render_stats().get("hlod_source_generation", 0) == source and
			renderer.get_render_stats().get("hlod_bundle_builds", 0) == builds, "Grading must not build the world again")

	if _failed:
		quit(1)
		return

	var base_path := "user://grading_%d_%d" % [OS.get_process_id(), Time.get_ticks_usec()]
	var path := base_path + ".tscn"
	var files := [path, base_path + ".gsplatworld", base_path + ".ply", base_path + ".gsplatcache"]
	for file in files:
		if not _check(not FileAccess.file_exists(file), "Temporary grading path already in use"):
			quit(1)
			return
	# No draw between reapplying the grades and unloading. The last picture is still neutral.
	object.set(GRADING, object_grade)
	world.set(GRADING, world_grade)
	var old_world := world.world
	var old_asset := object.splat_asset
	get_root().remove_child(scene)
	renderer = null
	var saved := _save_scene(scene, old_world, old_asset, path)
	scene.free()
	var reloaded := false
	if saved and not _failed:
		reloaded = await _check_reload(path, old_world, old_asset, object_grade, world_grade)
	# Outstanding page reads can keep the file open on Windows until the streamer drains.
	var deadline := Time.get_ticks_msec() + STARTUP_MSEC
	for file in files:
		while FileAccess.file_exists(file):
			if DirAccess.remove_absolute(ProjectSettings.globalize_path(file)) == OK:
				break
			if Time.get_ticks_msec() >= deadline:
				_check(false, "Could not remove temporary grading fixture " + file)
				break
			await GsRuntimeReport.frame_drawn()
	if _failed or not reloaded or not _check_manual_bake():
		quit(1)
	else:
		_report.emit_pass()
		quit(0)
