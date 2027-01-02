extends SceneTree

# Throwaway measurement for #2050: what a route budget of 256 to 768 MiB does to generated worlds with the steam_deck tier at
# 1280x800, held in memory and streamed from a file. No verdict here: numbers and pictures only.
const BUDGET := "rendering/gaussian_splatting/hlod/route_vram_budget_mb"
const SIZE := Vector2i(1280, 800)
const SETTLE_MSEC := 25_000
const KEYS := ["hlod_active", "hlod_reason", "hlod_streaming", "hlod_stream_paged", "hlod_budget_g_bytes", "hlod_budget_g_source",
	"hlod_budget_admission", "hlod_budget_admission_reason", "hlod_budget_admission_last_refusal", "hlod_budget_class_o_bytes",
	"hlod_budget_class_f_bytes", "hlod_budget_class_w_bytes", "hlod_budget_class_overlap_bytes", "hlod_route_owned_bytes",
	"hlod_route_live_bytes", "hlod_route_retiring_bytes", "hlod_route_peak_bytes", "hlod_route_device_bytes",
	"hlod_route_live_bytes_by_source", "hlod_route_peak_bytes_by_source", "hlod_budget_f_terms", "hlod_world_absent_frames",
	"hlod_world_draw_records", "world_drawn_splats", "hlod_selected_splats", "hlod_stream_pages_resident", "hlod_stream_pages_capacity",
	"hlod_stream_drawn_nodes", "hlod_stream_desired_nodes", "hlod_route_splat_reserve", "hlod_refused_views", "hlod_last_refusal_reason",
	"hlod_budget_bound_frames", "max_splats_refusals", "max_splats_last_refusal", "raster_feature_quantized_storage",
	"hlod_instance_row_count", "hlod_instance_packed_row_splats", "overflow_drop_events", "raster_tile_cap_drop_events"]
const IDLE := ["hlod_stream_loading_nodes", "hlod_stream_pages_in_flight", "hlod_stream_requested_this_frame", "hlod_stream_uploaded_this_frame"]

var _out := ""
var _rows: Array = []
var _camera: Camera3D
var _scene: Node3D
var _files: Array[String] = []


func _init() -> void:
	call_deferred("_run")


func _write() -> void:
	var file := FileAccess.open(_out.path_join("tier_budget.json"), FileAccess.WRITE)
	file.store_string(JSON.stringify(_rows, " ", false, true))
	file.close()


func _height(x: float, z: float) -> float:
	return 0.8 * sin(x * 0.21) * cos(z * 0.17) + 0.15 * sin(x * 1.3 + z)


func _snap(p: Vector3) -> Vector3:
	return (p * 4096.0).round() / 4096.0


# 60 % rolling ground of 60 x 60 m, 40 % on 36 blocks that stand on it. Patterned colours, so that a coarser cut shows.
func _data(count: int, side := 60.0, blocks := 36) -> GaussianData:
	var rng := RandomNumberGenerator.new()
	rng.seed = 2050
	var boxes: Array = []
	for i in blocks:
		var x := rng.randf_range(-0.45, 0.45) * side
		var z := rng.randf_range(-0.45, 0.45) * side
		if absf(x) < 2.5 and absf(z) < 9.0:
			x += 6.0
		boxes.append([Vector3(x, _height(x, z), z), Vector3(rng.randf_range(0.5, 2.0), rng.randf_range(1.0, 5.0), rng.randf_range(0.5, 2.0)),
			Color.from_hsv(rng.randf(), 0.6, 0.8)])
	var ground := int(count * (0.6 if blocks > 0 else 1.0))
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var opacities := PackedFloat32Array()
	var sh := PackedFloat32Array()
	var rotations: Array[Quaternion] = []
	positions.resize(count)
	scales.resize(count)
	opacities.resize(count)
	opacities.fill(0.9)
	sh.resize(count * 3)
	rotations.resize(count)
	rotations.fill(Quaternion())
	var step := side / sqrt(float(ground))
	var block_scale := sqrt(36.0 * 30.0 / maxf(1.0, count - ground)) * 0.6
	for i in count:
		var p: Vector3
		var c: Color
		var s := step * 0.7
		if i < ground:
			var x := rng.randf_range(-0.5, 0.5) * side
			var z := rng.randf_range(-0.5, 0.5) * side
			p = Vector3(x, _height(x, z), z)
			var tile := (int(floor(x * 2.0)) + int(floor(z * 2.0))) & 1
			c = Color(0.25, 0.4, 0.15) if tile == 0 else Color(0.5, 0.45, 0.3)
			c = c * rng.randf_range(0.7, 1.2)
		else:
			var box: Array = boxes[i % blocks]
			var h: Vector3 = box[1]
			var u := rng.randf_range(-1.0, 1.0)
			var v := rng.randf()
			match rng.randi() % 5:
				0: p = Vector3(h.x, v * h.y, u * h.z)
				1: p = Vector3(-h.x, v * h.y, u * h.z)
				2: p = Vector3(u * h.x, v * h.y, h.z)
				3: p = Vector3(u * h.x, v * h.y, -h.z)
				_: p = Vector3(u * h.x, h.y, (v * 2.0 - 1.0) * h.z)
			var brick := (int(floor(p.y * 4.0)) + int(floor((p.x + p.z) * 2.0))) & 1
			c = box[2] * (1.0 if brick == 0 else 0.55)
			p += box[0]
			s = block_scale
		positions[i] = _snap(p)
		scales[i] = Vector3(s, s * 0.35 if i < ground else s, s)
		sh[i * 3] = (c.r - 0.5) / 0.28209479
		sh[i * 3 + 1] = (c.g - 0.5) / 0.28209479
		sh[i * 3 + 2] = (c.b - 0.5) / 0.28209479
	var data := GaussianData.new()
	data.resize(count)
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(sh)
	return data


func _pose(index: int, t := 0.0) -> void:
	if index == 0:
		_camera.position = Vector3(0.0, _height(0.0, 8.0) + 1.7, 8.0 - t)
		_camera.look_at(Vector3(0.0, 1.4, -10.0 - t))
	else:
		_camera.position = Vector3(18.0, 14.0, 26.0)
		_camera.look_at(Vector3.ZERO)


func _settle(node: Node3D) -> Dictionary:
	var start := Time.get_ticks_msec()
	var equal := 0
	var last := {}
	var before := []
	while Time.get_ticks_msec() - start < SETTLE_MSEC:
		await RenderingServer.frame_post_draw
		var renderer: Object = node.get_renderer()
		if renderer == null:
			continue
		last = renderer.get_render_stats()
		var now := [last.get("world_drawn_splats"), last.get("hlod_stream_pages_resident"), last.get("hlod_reason"), last.get("hlod_stream_drawn_nodes")]
		var idle := true
		for key in IDLE:
			idle = idle and int(last.get(key, 0) if last.get(key) != null else 0) == 0
		equal = equal + 1 if idle and now == before else 0
		before = now
		if equal >= 90:
			break
	last["settle_ms"] = Time.get_ticks_msec() - start
	last["settled"] = equal >= 90
	return last


func _keep(stats: Dictionary) -> Dictionary:
	var out := {"settle_ms": stats.get("settle_ms"), "settled": stats.get("settled")}
	for key in KEYS:
		out[key] = stats.get(key)
	var effective: Dictionary = stats.get("effective_config_snapshot", {})
	out["sh_bands"] = effective.get("sh_bands")
	return out


func _arm(label: String, world: GaussianSplatWorld, budget: int, objects: Array) -> void:
	ProjectSettings.set_setting(BUDGET, budget)
	_pose(0)
	var node := GaussianSplatWorld3D.new()
	node.world = world
	_scene.add_child(node)
	var parts: Array[Node] = [node]
	for i in objects.size() * 4:
		var object := GaussianSplatNode3D.new()
		object.set_splat_data(objects[i % objects.size()])
		object.position = Vector3(-3.0 + 2.0 * (i % 4), 1.2, 2.0 - 3.0 * (i / 4))
		_scene.add_child(object)
		parts.append(object)
	var row := {"label": label, "budget_mb": budget}
	row["node_max_splats"] = node.max_splat_count
	var stats := await _settle(node)
	row["renderer_max_splats"] = node.get_renderer().max_splats if node.get_renderer() != null else null
	row["warnings"] = node.get_configuration_warnings()
	if _rows.is_empty():
		var file := FileAccess.open(_out.path_join("all_stats.json"), FileAccess.WRITE)
		file.store_string(JSON.stringify(stats, " ", false, true))
		file.close()
	row["near"] = _keep(stats)
	root.get_texture().get_image().save_png(_out.path_join("%s_%d_near.png" % [label, budget]))
	# A walk of 6 m and a turn, 240 frames: frames without the world, and the fewest splats drawn.
	var fewest := 1 << 30
	var dark := 0
	var reasons := {}
	for i in 240:
		_pose(0, i / 40.0)
		_camera.rotate_y(sin(TAU * i / 240.0) * 1.2)
		await RenderingServer.frame_post_draw
		var renderer: Object = node.get_renderer()
		if renderer == null:
			continue
		var s: Dictionary = renderer.get_render_stats()
		var drawn := int(s.get("hlod_world_draw_records", 0))
		fewest = mini(fewest, drawn)
		if drawn == 0 or not bool(s.get("hlod_active", false)):
			dark += 1
			reasons[str(s.get("hlod_reason"))] = true
	row["walk"] = {"dark_frames": dark, "fewest_records": fewest, "dark_reasons": reasons.keys()}
	_pose(1)
	row["overview"] = _keep(await _settle(node))
	root.get_texture().get_image().save_png(_out.path_join("%s_%d_overview.png" % [label, budget]))
	_rows.append(row)
	_write()
	var n: Dictionary = row["near"]
	print("ARM %s %d MiB: %s %s active=%s drawn=%s pages=%s/%s live=%s peak=%s W=%s F=%s dark=%d" % [label, budget, n["hlod_budget_admission"],
		n["hlod_budget_admission_reason"], n["hlod_active"], n["hlod_world_draw_records"], n["hlod_stream_pages_resident"], n["hlod_stream_pages_capacity"],
		n["hlod_route_live_bytes"], n["hlod_route_peak_bytes"], n["hlod_budget_class_w_bytes"], n["hlod_budget_class_f_bytes"], dark])
	for part in parts:
		part.queue_free()
	for i in 40:
		await RenderingServer.frame_post_draw


func _run() -> void:
	_out = OS.get_environment("GODOTGS_OUTPUT_DIR")
	for i in 8:
		await process_frame
	root.size = SIZE
	for i in 8:
		await process_frame
	print("window %s tier %s adapter %s" % [root.size, ProjectSettings.get_setting("rendering/gaussian_splatting/quality/tier_preset"), RenderingServer.get_video_adapter_name()])
	_scene = Node3D.new()
	root.add_child(_scene)
	_camera = Camera3D.new()
	_camera.fov = 70.0
	_scene.add_child(_camera)
	_camera.current = true
	var env := WorldEnvironment.new()
	env.environment = Environment.new()
	env.environment.background_mode = Environment.BG_COLOR
	env.environment.background_color = Color(0.5, 0.65, 0.85)
	_scene.add_child(env)
	var objects: Array = []
	for i in 4:
		objects.append(_data(20000 + i * 4, 1.5, 0))
	for count: int in [300_000, 1_000_000, 2_000_000]:
		var start := Time.get_ticks_msec()
		var world := GaussianSplatWorld.new()
		world.gaussian_data = _data(count)
		var made := Time.get_ticks_msec()
		var error := world.bake_hlod()
		var path := "user://tier_budget_%d_%d.gsplatworld" % [OS.get_process_id(), count]
		var saved := world.save_hlod_paged(path)
		print("world %d: made %d ms, bake %s %d ms, save %s" % [count, made - start, error, Time.get_ticks_msec() - made, saved])
		_files.append(path)
		for budget: int in [256, 384, 512, 768, 0]:
			await _arm("whole_%dk" % (count / 1000), world, budget, [])
		if count == 1_000_000:
			for budget: int in [256, 384, 512, 768]:
				await _arm("whole_objects_%dk" % (count / 1000), world, budget, objects)
		world = null
		for budget: int in [256, 384, 512, 768, 0]:
			var paged := ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatWorld
			await _arm("streamed_%dk" % (count / 1000), paged, budget, [])
			if count == 1_000_000 and budget > 0:
				paged = ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatWorld
				await _arm("streamed_objects_%dk" % (count / 1000), paged, budget, objects)
			paged = null
	_scene.queue_free()
	for i in 60:
		await process_frame
	for path in _files:
		DirAccess.remove_absolute(ProjectSettings.globalize_path(path))
	quit(0)
