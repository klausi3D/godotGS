extends SceneTree

# GS-COMBINED-1 harness (docs/architecture/adr-one-route-many-producers.md section 9).
#
# Builds the combined game scene from gs_combined_1_content.gd, renders 600 frames at a
# fixed 60 Hz scene step and writes one JSON record. The record holds what the frame
# *showed* (pixel probes, tracer centroids, masks, ROI luminance, image digests) and what
# the renderer *said* (a copy of the stats keys the spec names, copied only when present:
# a key the renderer does not publish stays absent, so the verdict fails it).
#
# This script decides nothing. tests/runtime/gs_combined_1_verdict.py applies every
# threshold, the fail-closed rule and the expectations file. The scenario's completion
# marker therefore means "the record is complete", never "the gate passed"; the runtime
# harness (run_runtime_validation.py) turns the verdict into the scenario result.
#
# Variants: test_gs_combined_1_variant_a.gd / _b.gd override _variant().
# test_gs_combined_1_plate.gd (painterly reference plates, not a gate) also overrides the
# hooks below; their defaults keep variants A and B exactly as before.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const Content := preload("gs_combined_1_content.gd")

const SCENARIOS := {"A": "GS-COMBINED-1 Variant A", "B": "GS-COMBINED-1 Variant B"}
const FRAMES := 600
const TIMING_COOLDOWN := 3  # Verdict P_MAX_FRAMES_BEHIND, the last submission's full reporting window.
const FROZEN_START := 240
const FROZEN_FRAMES := 120
const STEP := 1.0 / 60.0
const VIEW_SIZE := Vector2i(1280, 720)
const WARMUP_TIMEOUT_MSEC := 240_000
const WARMUP_STABLE_FRAMES := 30
const SHADOW_BALL_FIRST := 9 # Ordinary balls, leaving the pick target (8) alone.
const RUN_TIMEOUT_MSEC := 900_000
const BASELINE_TIMEOUT_MSEC := 120_000
const BASELINE_STABLE_FRAMES := 120
const RENDERER_ALIVE_MONITOR := "gaussian_splatting/telemetry_active"
const SCREENSHOT_FRAMES := [0, 100, 199, 240, 300, 399, 450, 599]

# Spec keys (ADR 9.3) first, then the PR1b / renderer counters the verdict also reads.
# Copied only if present; never defaulted.
const STATS_KEYS := [
	"frame_count", "main_view_frame_count", "world_drawn_splats", "object_drawn_splats", "sort_input_sources",
	"splat_composite_passes_frame", "route_skip_reason", "dropped_sources", "lights_dropped",
	"shadow_light_pass_kinds", "ledger_bytes", "device_allocated_bytes",
	"ledger_budget_bytes", "silent_truncation_frames",
	"hlod_reason", "hlod_active", "hlod_world_draw_records", "hlod_instance_draw_records",
	"hlod_instance_admitted_objects", "hlod_instance_refused_objects", "hlod_instance_visible_objects",
	"hlod_selected_splats", "hlod_instance_reserve_splats", "hlod_last_refusal_reason",
	"hlod_stream_paged", "hlod_stream_resident_nodes", "hlod_stream_drawn_nodes",
	"hlod_gpu_byte_accounting", "hlod_route_owned_bytes", "hlod_gpu_byte_upper_bound",
	"sort_dispatches_frame", "sort_dispatch_frame", "sorted_splats", "stage_sort_sorted_count",
	"cull_route_uid", "sort_route_uid", "route_uid", "selected_route_uid", "world_submission",
	"cull_visible_static_chunks", "cull_static_chunk_total", "payload_mode", "payload_streamable",
	"vram_cap_hit_frames", "vram_chunk_cap_hit",
	"stage_cull_status", "stage_sort_status", "stage_raster_status", "stage_composite_status",
]
# #1709: the route's memory, copied from the first warm-up frame on (warmup.memory) and into every recorded frame. The reallocations
# at the start of a run can fall before frame 0; the record must show them there too. Copied only if present.
const MEMORY_KEYS := [
	"device_allocated_bytes", "ledger_bytes", "hlod_route_owned_bytes", "hlod_route_live_bytes", "hlod_route_retiring_bytes",
	"hlod_route_peak_bytes", "hlod_route_live_bytes_by_source", "hlod_route_peak_bytes_by_source",
	"hlod_route_retiring_bytes_by_source", "hlod_route_freed_bytes_by_source", "raster_overlap_sort_capacity",
	"raster_overlap_sort_resize_peak_bytes", "hlod_instance_overlap_growths", "hlod_world_overlap_growths",
	"hlod_overlap_readmissions", "hlod_stream_resident_nodes",
]
# P family: frame time plus its serial and lag. Resolved top-level first, then in the
# nested dictionaries the renderer also publishes; the source is written to the record.
const TIMING_KEYS := {
	"gs_game_1_submission_frame": ["gs_game_1_submission_frame"],  # TESTS_ENABLED. Same clock as the GPU results.
	"gpu_coherent_frame_serial": ["gpu_coherent_frame_serial"],
	"gpu_frame_ms": ["gpu_frame_ms", "frame_gpu_ms", "gpu_frame_time_ms"],
	"gpu_frame_valid": ["gpu_frame_valid", "frame_gpu_valid", "gpu_frame_time_valid"],
	"gpu_timing_frame_serial": ["gpu_timing_frame_serial", "timing_frame_serial"],
	"gpu_timing_frames_behind": ["gpu_timing_frames_behind", "timing_frames_behind"],
}
const NESTED_STATS := ["production_metrics", "gpu_performance"]
# A6: the target is under the cursor when the splats up to and including its own cover at least this much of the ray.
const PICK_ALPHA := 0.5
# Every cursor ray is followed inside this box only: down to below the set ground, which covers it.
const PICK_WORLD_BOX := AABB(Vector3(-1.5, -0.25, -48.0), Vector3(3.0, 4.0, 52.0))

var _report: GsRuntimeReport
var _variant_id := ""
var _scene: Node3D
var _camera: Camera3D
var _world_node: GaussianSplatWorld3D
var _objects: Array = []
var _assets: Array = []
var _skeleton: Skeleton3D
var _character_root: Node3D
var _sun: DirectionalLight3D
var _omnis: Array = []
var _omni_roofs: Array[MeshInstance3D] = []
var _s3_mesh: MeshInstance3D
var _cursor_px := Vector2.ZERO
var _world_rays_ready := ERR_UNAVAILABLE  # prepare_ray_query_region()'s last answer for the whole world.
var _world_ray_splats := []  # [position, scale, opacity, is_fence] of the world splats that reach PICK_WORLD_BOX.
var _record: Dictionary = {}
var _out_dir := ""
var _world_stamp := "" # In the name of every world file of this run.
# Frame index -> the frame's viewport bytes (ZSTD), filled by worker tasks when the device completed the copy.
var _captures := {}
var _captures_mutex := Mutex.new()
var _capture_tasks: Array[int] = []


func _variant() -> String:
	return ""


# Plate hooks. The defaults are the gate's fixed values; only the plate variant overrides them.
func _scenario_name() -> String:
	return SCENARIOS[_variant_id]


func _sun_direction() -> Vector3:
	return Content.SUN_DIRECTION


func _output_dir() -> String:
	return ProjectSettings.globalize_path("user://gs_combined_1/%s" % _variant_id)


func _on_screenshot(_frame: int, _path: String) -> void:
	pass


func _requires_split_screen() -> bool:
	return true


func _record_extras() -> Dictionary:
	return {}


func _init() -> void:
	call_deferred("_run")


func _fail(reason: String) -> void:
	push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({"gs_combined_1_status": "failed", "reason": reason, "variant": _variant_id})])
	quit(1)


# Removes the world files of this run, after a pass and after a failure. The scene and its renderers are gone by now, so no
# file is open. The record and the pictures stay: run_runtime_validation.py reads them after this process has ended.
func _finalize() -> void:
	if _world_stamp.is_empty():
		return
	for file in DirAccess.get_files_at(_out_dir):
		if file.begins_with("world_%s." % _world_stamp) or file.begins_with("plain_%s." % _world_stamp):
			if DirAccess.remove_absolute(_out_dir.path_join(file)) != OK:
				push_warning("A world file of this run could not be removed: %s" % file)


# ------------------------------------------------------------------------------------------
# Scene


func _pin_settings() -> Dictionary:
	# The project file (tests/runtime/gs_combined_1_project/project.godot) pins the rest.
	var pinned := {
		"rendering/gaussian_splatting/instance_pipeline/enabled": true,
		"rendering/gaussian_splatting/sorting/force_cpu_sort": false,
		"rendering/gaussian_splatting/compression/per_chunk_quantization": 0,
	}
	for key in pinned:
		ProjectSettings.set_setting(key, pinned[key])
	ProjectSettings.emit_signal("settings_changed")
	return pinned


func _build_world_resource(world_info: Dictionary) -> Dictionary:
	var world := GaussianSplatWorld.new()
	world.gaussian_data = world_info["data"]
	var stamp := "%d_%d" % [OS.get_process_id(), Time.get_ticks_usec()]
	_world_stamp = stamp
	var info := {}
	if _variant_id == "B":
		if world.bake_hlod() != OK or not world.has_hlod_tree():
			return {"error": "bake_hlod failed"}
		# Cold cache: a fresh paged file per run.
		var path := "%s/world_%s.gsplatworld" % [_out_dir, stamp]
		if world.save_hlod_paged(path) != OK:
			return {"error": "save_hlod_paged failed"}
		var loaded: GaussianSplatWorld = ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)
		if loaded == null:
			return {"error": "paged world reload failed"}
		info = {"resource": loaded, "path": path, "streamed": loaded.has_hlod_paged_source(), "kind": "v4_paged_hlod"}
	else:
		# The way of a large world: a plain file, and its package from the out-of-core builder with the GSQ codec.
		var plain := "%s/plain_%s.gsplatworld" % [_out_dir, stamp]
		if world.save_to_file(plain) != OK:
			return {"error": "save_to_file failed"}
		var path := "%s/world_%s.gsplatworld" % [_out_dir, stamp]
		var report := GaussianSplatHlodAutoTree.build(plain, path, {
			"scratch_dir": _out_dir, "source_fingerprint": "0".repeat(64), "worker_count": 4, "codec": "gsq",
			"limits": {"max_ram_bytes": 4 << 30, "max_scratch_bytes": 8 << 30, "max_output_bytes": 4 << 30, "deadline_sec": 600.0},
		})
		DirAccess.remove_absolute(plain)
		if int(report.get("error", FAILED)) != OK:
			return {"error": "the out-of-core tree builder failed: %s" % report.get("reason", "?")}
		var loaded: GaussianSplatWorld = ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)
		if loaded == null:
			return {"error": "paged world reload failed"}
		info = {"resource": loaded, "path": path, "streamed": loaded.has_hlod_paged_source(), "kind": "v4_paged_hlod_gsq_auto_tree"}
	var res: GaussianSplatWorld = info["resource"]
	info["chunk_count"] = res.get_chunk_count()
	info["payload_mode"] = str(res.get_payload_mode())
	info["resident_only_reason"] = str(res.get_resident_only_reason())
	info["sh_degree"] = res.get_sh_degree()
	return info


func _box_arrays(lo: Vector3, hi: Vector3, bone: int) -> Array:
	var verts := PackedVector3Array()
	var normals := PackedVector3Array()
	var bones := PackedInt32Array()
	var weights := PackedFloat32Array()
	var faces := [
		[Vector3(0, 0, 1), [Vector3(lo.x, lo.y, hi.z), Vector3(hi.x, lo.y, hi.z), Vector3(hi.x, hi.y, hi.z), Vector3(lo.x, hi.y, hi.z)]],
		[Vector3(0, 0, -1), [Vector3(hi.x, lo.y, lo.z), Vector3(lo.x, lo.y, lo.z), Vector3(lo.x, hi.y, lo.z), Vector3(hi.x, hi.y, lo.z)]],
		[Vector3(1, 0, 0), [Vector3(hi.x, lo.y, hi.z), Vector3(hi.x, lo.y, lo.z), Vector3(hi.x, hi.y, lo.z), Vector3(hi.x, hi.y, hi.z)]],
		[Vector3(-1, 0, 0), [Vector3(lo.x, lo.y, lo.z), Vector3(lo.x, lo.y, hi.z), Vector3(lo.x, hi.y, hi.z), Vector3(lo.x, hi.y, lo.z)]],
		[Vector3(0, 1, 0), [Vector3(lo.x, hi.y, hi.z), Vector3(hi.x, hi.y, hi.z), Vector3(hi.x, hi.y, lo.z), Vector3(lo.x, hi.y, lo.z)]],
		[Vector3(0, -1, 0), [Vector3(lo.x, lo.y, lo.z), Vector3(hi.x, lo.y, lo.z), Vector3(hi.x, lo.y, hi.z), Vector3(lo.x, lo.y, hi.z)]],
	]
	for face in faces:
		var q: Array = face[1]
		# The corners go round counter-clockwise seen from outside; Godot draws the side that is clockwise (#1310).
		for idx in [0, 2, 1, 0, 3, 2]:
			verts.append(q[idx])
			normals.append(face[0])
			bones.append_array(PackedInt32Array([bone, 0, 0, 0]))
			weights.append_array(PackedFloat32Array([1.0, 0.0, 0.0, 0.0]))
	return [verts, normals, bones, weights]


# Character boxes in skeleton space at rest: [lo, hi, bone].
const CHAR_BOXES := [[Vector3(-0.25, 0.2, -0.15), Vector3(0.25, 1.4, 0.15), 0],
		[Vector3(0.26, 0.6, -0.07), Vector3(0.4, 1.25, 0.07), 1]]
const SHOULDER := Vector3(0.33, 1.25, 0.0)


func _build_character() -> void:
	_character_root = Node3D.new()
	_character_root.name = "Character"
	_scene.add_child(_character_root)
	_skeleton = Skeleton3D.new()
	_skeleton.name = "Skeleton"
	_character_root.add_child(_skeleton)
	_skeleton.add_bone("torso")
	_skeleton.add_bone("arm")
	_skeleton.set_bone_parent(1, 0)
	_skeleton.set_bone_rest(0, Transform3D())
	_skeleton.set_bone_rest(1, Transform3D(Basis(), SHOULDER))
	_skeleton.reset_bone_poses()
	var verts := PackedVector3Array()
	var normals := PackedVector3Array()
	var bones := PackedInt32Array()
	var weights := PackedFloat32Array()
	for box in CHAR_BOXES:
		var a := _box_arrays(box[0], box[1], box[2])
		verts.append_array(a[0])
		normals.append_array(a[1])
		bones.append_array(a[2])
		weights.append_array(a[3])
	var arrays := []
	arrays.resize(Mesh.ARRAY_MAX)
	arrays[Mesh.ARRAY_VERTEX] = verts
	arrays[Mesh.ARRAY_NORMAL] = normals
	arrays[Mesh.ARRAY_BONES] = bones
	arrays[Mesh.ARRAY_WEIGHTS] = weights
	var mesh := ArrayMesh.new()
	mesh.add_surface_from_arrays(Mesh.PRIMITIVE_TRIANGLES, arrays)
	var mat := StandardMaterial3D.new()
	mat.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	mat.albedo_color = Content.CHARACTER_COLOR
	mesh.surface_set_material(0, mat)
	var skin := Skin.new()
	skin.add_bind(0, Transform3D())
	skin.add_bind(1, Transform3D(Basis(), SHOULDER).affine_inverse())
	var mi := MeshInstance3D.new()
	mi.name = "Body"
	mi.mesh = mesh
	mi.skin = skin
	mi.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_ON
	_skeleton.add_child(mi)
	mi.skeleton = mi.get_path_to(_skeleton)


# The Godot part of the scene: everything but the splats. B1 measures Godot's own device buffers with exactly this.
func _build_scene() -> void:
	_scene = Node3D.new()
	_scene.name = "GsCombined1"
	get_root().add_child(_scene)
	var env := Environment.new()
	env.background_mode = Environment.BG_COLOR
	env.background_color = Color.BLACK
	env.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	env.ambient_light_color = Color(0.25, 0.25, 0.25)
	env.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var we := WorldEnvironment.new()
	we.environment = env
	_scene.add_child(we)
	_camera = Camera3D.new()
	_camera.fov = 75.0
	_camera.near = 0.1
	_camera.far = 1500.0
	_scene.add_child(_camera)
	_camera.make_current()
	_build_character()
	_sun = DirectionalLight3D.new()
	_sun.shadow_enabled = true
	_scene.add_child(_sun)
	_sun.look_at_from_position(Vector3.ZERO, _sun_direction(), Vector3.UP)
	for k in range(4):
		var o := OmniLight3D.new()
		o.shadow_enabled = true
		o.omni_range = Content.OMNI_RANGE
		o.position = Content.OMNI_POSITIONS[k]
		_scene.add_child(o)
		_omnis.append(o)
		var roof := MeshInstance3D.new()
		var roof_mesh := BoxMesh.new()
		roof_mesh.size = Content.OMNI_ROOF_SIZE
		roof.mesh = roof_mesh
		var ground: Vector3 = Content.OMNI_POSITIONS[k] * Vector3(1, 0, 1)
		# Offset towards the sun so the roof's shadow, not the roof, covers the ROI.
		roof.position = ground - Content.SUN_DIRECTION * (Content.OMNI_ROOF_HEIGHT / -Content.SUN_DIRECTION.y)
		roof.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_ON
		_scene.add_child(roof)
		_omni_roofs.append(roof)
	var floor_mi := MeshInstance3D.new()
	var plane := PlaneMesh.new()
	plane.size = Content.S2_FLOOR_SIZE
	var floor_mat := StandardMaterial3D.new()
	floor_mat.albedo_color = Color(0.6, 0.6, 0.6)
	plane.material = floor_mat
	floor_mi.mesh = plane
	floor_mi.position = Content.S2_FLOOR_CENTER
	_scene.add_child(floor_mi)
	_s3_mesh = MeshInstance3D.new()
	var box := BoxMesh.new()
	box.size = Vector3(0.8, 0.8, 0.8)
	var box_mat := StandardMaterial3D.new()
	box_mat.albedo_color = Color(0.8, 0.8, 0.2)
	box.material = box_mat
	_s3_mesh.mesh = box
	_s3_mesh.position = Content.S3_MESH_CENTER
	_s3_mesh.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_ON
	_scene.add_child(_s3_mesh)


func _add_splats(world_res: GaussianSplatWorld) -> void:
	_world_node = GaussianSplatWorld3D.new()
	_world_node.name = "World"
	_world_node.set_auto_apply_on_ready(false)
	_world_node.world = world_res
	_scene.add_child(_world_node)
	_world_node.apply_world()
	for index in range(Content.ASSET_COUNT):
		_assets.append(Content.build_asset(index))
	for i in range(32):
		var n := GaussianSplatNode3D.new()
		n.name = "Object%02d" % i
		n.set_splat_asset(_assets[Content.asset_index(i)]["asset"])
		n.transform = Content.object_transform(i, 0.0)
		# The property is registered as `rendering/cast_shadow`; set("cast_shadow", ...) was a
		# silent no-op that left every object a non-caster. Use the bound setter; _run checks it.
		n.set_cast_shadow(true)
		_scene.add_child(n)
		_objects.append(n)


# 1 while any splat renderer is alive in the process, whether or not a node owns it; 0 when none is; null without the monitor.
func _splat_renderer_alive() -> Variant:
	if not Performance.has_custom_monitor(RENDERER_ALIVE_MONITOR):
		return null
	return Performance.get_custom_monitor(RENDERER_ALIVE_MONITOR)


func _copy_keys(p_stats: Dictionary, p_keys: Array) -> Dictionary:
	var out := {}
	for key in p_keys:
		if p_stats.has(key):
			out[key] = p_stats[key]
	return out


# B1 (owner decision 2026-12-14): the device buffers Godot holds for this scene, measured in every run before the first
# splat node exists. Not after the splats are removed: 100 MB (A) and 219 MB (B) of splat buffers were still alive then
# (RTX 3090, 2026-12-14). Buffers only: device_allocated_bytes counts every device buffer but only the splat route's own
# textures, so Godot's textures are not in it and must not be subtracted.
# The scripted inputs move meanwhile. The value counts once it held for BASELINE_STABLE_FRAMES frames, inside a wall-clock
# bound; a splat node or renderer seen in any of these frames is recorded, and the verdict then refuses the baseline.
func _measure_device_baseline(rd: RenderingDevice) -> Dictionary:
	var out := {"stable": false, "frames": 0, "msec": 0, "timeout_msec": BASELINE_TIMEOUT_MSEC, "splat_nodes": 0}
	var start := Time.get_ticks_msec()
	var held := 0
	var last := -1
	while held < BASELINE_STABLE_FRAMES:
		var f: int = out["frames"] % FRAMES
		_apply_inputs(f, f * STEP)
		await RenderingServer.frame_post_draw
		out["msec"] = Time.get_ticks_msec() - start
		if out["msec"] > BASELINE_TIMEOUT_MSEC:
			return out
		out["frames"] += 1
		for type in ["GaussianSplatWorld3D", "GaussianSplatNode3D"]:
			out["splat_nodes"] = maxi(out["splat_nodes"], get_root().find_children("*", type, true, false).size())
		var alive: Variant = _splat_renderer_alive()
		if alive != null:
			out["splat_renderer_alive"] = maxi(out.get("splat_renderer_alive", 0), int(alive))
		var bytes := rd.get_memory_usage(RenderingDevice.MEMORY_BUFFERS)
		held = held + 1 if bytes == last else 0
		last = bytes
	out["stable"] = true
	out["buffer_bytes"] = last
	return out


func _apply_inputs(frame: int, t: float) -> void:
	_camera.global_transform = Content.camera_transform(t)
	for i in range(_objects.size()):
		_objects[i].transform = Content.object_transform(i, t)
	var pose := Content.character_pose(frame)
	_character_root.transform = Transform3D(Basis(Vector3.UP, Content.CHARACTER_POSE_YAW[pose]),
			Vector3(Content.CHARACTER_X, 0.0, Content.CHARACTER_POSE_Z[pose]))
	_skeleton.set_bone_pose_rotation(1, Quaternion(Vector3.RIGHT, Content.character_arm_angle(t)))
	_sun.light_energy = Content.sun_intensity(t)
	for k in range(4):
		_omnis[k].light_energy = Content.omni_intensity(k, t)


func _input_digest(t: float, shadow_probe := false) -> String:
	var parts := [_camera.global_transform, t, Engine.time_scale, "wind:none", "effectors:none"]
	for i in range(_objects.size()):
		var n: GaussianSplatNode3D = _objects[i]
		if shadow_probe:
			var asset := n.get_splat_asset()
			parts.append([n.get_instance_id(), n.is_visible_in_tree(), n.get_cast_shadow(),
					asset.get_instance_id() if asset != null else null])
		if shadow_probe and i >= SHADOW_BALL_FIRST and i < SHADOW_BALL_FIRST + _omnis.size():
			parts.append(n.global_transform.basis) # The snapshot measures these four translations separately.
		else:
			parts.append(n.global_transform)
	if shadow_probe:
		parts.append([_camera.fov, _camera.near, _camera.far, _world_node.global_transform])
		for child in _scene.find_children("*", "MeshInstance3D", true, false):
			var mesh := child as MeshInstance3D
			parts.append([mesh.global_transform, mesh.cast_shadow, mesh.is_visible_in_tree()])
	parts.append(_character_root.global_transform)
	for b in range(_skeleton.get_bone_count()):
		parts.append(_skeleton.get_bone_global_pose(b))
	parts.append([_sun.global_transform, _sun.light_energy])
	for o in _omnis:
		parts.append([o.global_transform, o.light_energy])
		if shadow_probe:
			parts.append(o.omni_range)
	var ctx := HashingContext.new()
	ctx.start(HashingContext.HASH_SHA256)
	ctx.update(var_to_str(parts).to_utf8_buffer())
	return ctx.finish().hex_encode()


# ------------------------------------------------------------------------------------------
# Geometry helpers (CPU reference)


static func _ray_aabb(origin: Vector3, dir: Vector3, box: AABB) -> float:
	# Entry distance along the ray, or INF.
	var tmin := -INF
	var tmax := INF
	for a in range(3):
		var o := origin[a]
		var d := dir[a]
		var lo := box.position[a]
		var hi := box.end[a]
		if absf(d) < 1e-9:
			if o < lo or o > hi:
				return INF
			continue
		var t1 := (lo - o) / d
		var t2 := (hi - o) / d
		tmin = maxf(tmin, minf(t1, t2))
		tmax = minf(tmax, maxf(t1, t2))
	if tmax < maxf(tmin, 0.0):
		return INF
	return maxf(tmin, 0.0)


static func _ray_obb(origin: Vector3, dir: Vector3, inv: Transform3D, box: AABB) -> float:
	# `inv` is the inverse of a rigid transform, so local and world distances agree.
	return _ray_aabb(inv * origin, inv.basis * dir, box)


static func _ray_sphere(origin: Vector3, dir: Vector3, center: Vector3, radius: float) -> float:
	var oc := origin - center
	var b := oc.dot(dir)
	var c := oc.dot(oc) - radius * radius
	var disc := b * b - c
	if disc < 0.0:
		return INF
	var t := -b - sqrt(disc)
	return t if t > 0.0 else (0.0 if c < 0.0 else INF)


func _fence_hit(origin: Vector3, dir: Vector3) -> Dictionary:
	if absf(dir.z) < 1e-9:
		return {}
	var t := (Content.FENCE_Z - origin.z) / dir.z
	if t <= 0.0:
		return {}
	var p := origin + dir * t
	return {"t": t, "p": p, "on_fence": p.x > Content.FENCE_X.x and p.x < Content.FENCE_X.y and p.y > Content.FENCE_Y.x and p.y < Content.FENCE_Y.y}


func _slot_margin(x: float) -> float:
	# Signed distance to the nearest slot edge: > 0 inside a slot, < 0 on fence material.
	var best := -INF
	for cx in Content.card_centers():
		best = maxf(best, minf(x - cx, cx + Content.SLOT_WIDTH - x))
	return best


func _character_boxes() -> Array:
	var out := []
	var skel_xf := _skeleton.global_transform
	for box in CHAR_BOXES:
		var bone: int = box[2]
		var rest_inv := Transform3D() if bone == 0 else Transform3D(Basis(), SHOULDER).affine_inverse()
		var xf := skel_xf * _skeleton.get_bone_global_pose(bone) * rest_inv
		out.append([xf, AABB(box[0], box[1] - box[0]), xf.affine_inverse()])
	return out


# Per-frame occluder spheres: [center, radius, owner index, screen centre or null, screen radius].
var _spheres: Array = []


func _build_sphere_cache() -> void:
	_spheres = []
	var focal := VIEW_SIZE.y / (2.0 * tan(deg_to_rad(_camera.fov) * 0.5))
	var origin := _camera.global_position
	for j in range(_objects.size()):
		var a: Dictionary = _assets[Content.asset_index(j)]
		var xf: Transform3D = _objects[j].global_transform
		var ring_points := []
		for t in a["tracers"]:
			ring_points.append(xf * t)
		# The ring sphere is only a broad phase: a ray that enters it is occluded only if it
		# passes within TRACER_FOOTPRINT of one of the 16 tracer splats (run 1 over-excluded A4 probes).
		for sph in [[xf * a["body_center"], a["body_radius"], []],
				[xf * a["ring_center"], Content.TRACER_RING_RADIUS + 0.1, ring_points]]:
			var c: Vector3 = sph[0]
			var r: float = sph[1]
			var screen = null if _camera.is_position_behind(c) else _camera.unproject_position(c)
			var depth := maxf((c - origin).length() - r, 0.05)
			_spheres.append([c, r, j, screen, r * focal / depth + 2.0, sph[2]])


func _spheres_near(lo: Vector2, hi: Vector2) -> Array:
	var out := []
	for sph in _spheres:
		var sc = sph[3]
		if sc == null:
			continue
		var r: float = sph[4]
		if sc.x + r >= lo.x and sc.x - r <= hi.x and sc.y + r >= lo.y and sc.y - r <= hi.y:
			out.append(sph)
	return out


func _slab_box(inset: float) -> AABB:
	var lo := Vector3(Content.SLAB_X.x + inset, Content.SLAB_Y.x + inset, Content.SLAB_Z.x)
	var hi := Vector3(Content.SLAB_X.y - inset, Content.SLAB_Y.y - inset, Content.SLAB_Z.y)
	return AABB(lo, hi - lo)


# Anything other than `skip_object` that the camera ray meets before `limit`.
func _occluded(origin: Vector3, dir: Vector3, limit: float, skip_object: int, char_boxes: Array, check_fence := true, check_slab := true, spheres = null) -> bool:
	for sph in (_spheres if spheres == null else spheres):
		if sph[2] == skip_object:
			continue
		if _ray_sphere(origin, dir, sph[0], sph[1]) < limit:
			var points: Array = sph[5]
			if points.is_empty():
				return true
			for q in points:
				if _ray_sphere(origin, dir, q, Content.TRACER_FOOTPRINT) < limit:
					return true
	for cb in char_boxes:
		if _ray_obb(origin, dir, cb[2], cb[1]) < limit:
			return true
	if check_slab and _ray_aabb(origin, dir, _slab_box(-0.1)) < limit:
		return true
	if _ray_aabb(origin, dir, AABB(Content.S3_MESH_CENTER - Vector3(0.45, 0.45, 0.45), Vector3(0.9, 0.9, 0.9))) < limit:
		return true
	if check_fence:
		var fh := _fence_hit(origin, dir)
		if not fh.is_empty() and fh["t"] < limit and fh["on_fence"] and _slot_margin(fh["p"].x) < 0.05:
			return true
	return false


# ------------------------------------------------------------------------------------------
# Per-frame measurements


static func _px(img: Image, p: Vector2) -> Color:
	var x := clampi(int(floor(p.x)), 0, img.get_width() - 1)
	var y := clampi(int(floor(p.y)), 0, img.get_height() - 1)
	return img.get_pixel(x, y)


static func _rgb(c: Color) -> Array:
	return [c.r, c.g, c.b]


static func _luma(c: Color) -> float:
	return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b


static func _patch_luma(img: Image, p: Vector2, r: int) -> Variant:
	var cx := int(floor(p.x))
	var cy := int(floor(p.y))
	if cx - r < 0 or cy - r < 0 or cx + r >= img.get_width() or cy + r >= img.get_height():
		return null
	var s := 0.0
	for y in range(cy - r, cy + r + 1):
		for x in range(cx - r, cx + r + 1):
			s += _luma(img.get_pixel(x, y))
	return s / float((2 * r + 1) * (2 * r + 1))


func _on_screen(p: Vector3, margin: float) -> Variant:
	if _camera.is_position_behind(p):
		return null
	var s := _camera.unproject_position(p)
	if s.x < margin or s.y < margin or s.x > VIEW_SIZE.x - margin or s.y > VIEW_SIZE.y - margin:
		return null
	return s


func _measure_a4(img: Image, char_boxes: Array) -> Array:
	var probes := []
	var origin := _camera.global_position
	for k in range(8):
		var xf: Transform3D = _objects[k].global_transform
		var cx: float = Content.card_centers()[k]
		var zc := xf.origin.z
		var entry := {"probe": k, "card_z": zc}
		var p_probe := Vector3(cx - Content.PROBE_OFFSET, Content.CARD_Y, zc)
		var p_obj := Vector3(cx + Content.object_ref_offset(k), Content.CARD_Y, zc)
		var p_world := Vector3(cx - Content.PROBE_OFFSET, Content.CARD_Y + Content.CARD_HALF + Content.WORLD_REF_RISE, Content.FENCE_Z)
		var excluded := ""
		if absf(zc - Content.FENCE_Z) < 0.05:
			excluded = "coplanar"
		var screens := []
		for p in [p_probe, p_obj, p_world]:
			var s = _on_screen(p, 4.0)
			if s == null:
				excluded = "off_screen"
				break
			screens.append(s)
		if excluded == "" or excluded == "coplanar":
			# Validate the layers each ray actually meets (CPU geometry).
			var d_probe := (p_probe - origin).normalized()
			var fh := _fence_hit(origin, d_probe)
			if fh.is_empty() or not fh["on_fence"] or _slot_margin(fh["p"].x) > -0.06:
				excluded = excluded if excluded != "" else "probe_ray_misses_fence"
			var d_obj := (p_obj - origin).normalized()
			var fo := _fence_hit(origin, d_obj)
			if fo.is_empty() or _slot_margin(fo["p"].x) < 0.06:
				excluded = excluded if excluded != "" else "object_ref_ray_hits_fence"
			var far := (p_probe - origin).length() + 1.0
			for d in [d_probe, d_obj, (p_world - origin).normalized()]:
				if _occluded(origin, d, far, k, char_boxes, false):
					excluded = excluded if excluded != "" else "occluded_by_other_layer"
		if excluded != "" or screens.size() != 3:
			entry["cpu_front"] = "excluded"
			entry["excluded"] = excluded
		else:
			entry["cpu_front"] = "object" if zc > Content.FENCE_Z else "world"
			entry["pixel"] = _rgb(_px(img, screens[0]))
			entry["object_ref"] = _rgb(_px(img, screens[1]))
			entry["world_ref"] = _rgb(_px(img, screens[2]))
			entry["screen"] = [screens[0].x, screens[0].y]
		probes.append(entry)
	return probes


func _measure_a5(img: Image, char_boxes: Array) -> Dictionary:
	# Every tracer of the scene ends up exactly once in `measured` (parallel to `errors`) or under a reason of `excluded`,
	# by its id: object * tracers per object + tracer. The verdict refuses a frame that does not add up (#1694).
	var errors := []
	var measured := []
	var excluded := {}
	var failures := []
	var origin := _camera.global_position
	var r := 3
	# Every tracer's screen position, binned, so crowding is judged across objects too:
	# a neighbour ring's tracer inside the window biases the centroid (run 1).
	var bins := {}
	for i in range(_objects.size()):
		var xf_i: Transform3D = _objects[i].global_transform
		for t in _assets[Content.asset_index(i)]["tracers"]:
			var wp: Vector3 = xf_i * t
			if _camera.is_position_behind(wp):
				continue
			var sp := _camera.unproject_position(wp)
			var key := Vector2i(int(floor(sp.x / 16.0)), int(floor(sp.y / 16.0)))
			if not bins.has(key):
				bins[key] = []
			bins[key].append(sp)
	for i in range(_objects.size()):
		var a: Dictionary = _assets[Content.asset_index(i)]
		var xf: Transform3D = _objects[i].global_transform
		var pts := []
		for t in a["tracers"]:
			pts.append(xf * t)
		var screens := []
		for p in pts:
			screens.append(null if _camera.is_position_behind(p) else _camera.unproject_position(p))
		for ti in range(pts.size()):
			var s = screens[ti]
			var why := ""
			if s == null or s.x < 8 or s.y < 8 or s.x > VIEW_SIZE.x - 8 or s.y > VIEW_SIZE.y - 8:
				why = "off_screen"
			else:
				var tracer_pos: Vector3 = pts[ti]
				var dist := (tracer_pos - origin).length()
				# Footprint below one pixel cannot be centroided to 0.5 px.
				var px_per_m: float = VIEW_SIZE.y / (2.0 * dist * tan(deg_to_rad(_camera.fov) * 0.5))
				if Content.TRACER_SCALE * px_per_m < 0.5:
					why = "sub_pixel"
				else:
					var key := Vector2i(int(floor(s.x / 16.0)), int(floor(s.y / 16.0)))
					var others := 0
					for dy in range(-1, 2):
						for dx in range(-1, 2):
							for other in bins.get(key + Vector2i(dx, dy), []):
								if (other - s).length() < 2 * r + 2:
									others += 1
					if others > 1:  # itself is in the bins once
						why = "crowded"
					if why == "" and _occluded(origin, (tracer_pos - origin).normalized(), dist - 0.05, i, char_boxes):
						why = "occluded"
			var tracer_id := i * Content.TRACERS + ti
			if why != "":
				excluded.get_or_add(why, []).append(tracer_id)
				continue
			# Background-subtracted luminance centroid in a (2r+1)^2 window.
			var cx := int(floor(s.x))
			var cy := int(floor(s.y))
			var border := []
			for y in range(cy - r, cy + r + 1):
				for x in range(cx - r, cx + r + 1):
					if absi(x - cx) == r or absi(y - cy) == r:
						border.append(_luma(img.get_pixel(x, y)))
			border.sort()
			var bg: float = border[border.size() / 2]
			# A white tracer over a bright background (lit ground) has too little contrast
			# for a 0.5 px centroid; run 3 counted those as misses. Fixed rule, not a fit.
			if bg > 0.45:
				excluded.get_or_add("low_contrast", []).append(tracer_id)
				continue
			var sw := 0.0
			var sx := 0.0
			var sy := 0.0
			for y in range(cy - r, cy + r + 1):
				for x in range(cx - r, cx + r + 1):
					var w := maxf(0.0, _luma(img.get_pixel(x, y)) - bg - 0.05)
					sw += w
					sx += w * (x + 0.5)
					sy += w * (y + 0.5)
			var err := 99.0
			var offset = null
			if sw >= 0.3:
				offset = Vector2(sx / sw, sy / sw) - s
				err = offset.length()
			# sw < 0.3: CPU says visible, frame shows no tracer -- a failure, not an exclusion.
			errors.append(err)
			measured.append(tracer_id)
			if err > 0.5 and failures.size() < 12:
				failures.append({"object": i, "tracer": ti, "screen": [s.x, s.y], "error_px": err,
						"offset_px": null if offset == null else [offset.x, offset.y], "weight": sw, "bg": bg})
	return {"errors_px": errors, "measured": measured, "excluded": excluded, "failures": failures}


func _measure_character(img: Image, frame: int, char_boxes: Array) -> Dictionary:
	var pose := Content.character_pose(frame)
	var origin := _camera.global_position
	# Screen bbox of the character boxes.
	var lo := Vector2(INF, INF)
	var hi := Vector2(-INF, -INF)
	for cb in char_boxes:
		var xf: Transform3D = cb[0]
		var box: AABB = cb[1]
		for c in range(8):
			var s := _camera.unproject_position(xf * box.get_endpoint(c))
			lo = lo.min(s)
			hi = hi.max(s)
	var x0 := maxi(1, int(floor(lo.x)) - 1)
	var y0 := maxi(1, int(floor(lo.y)) - 1)
	var x1 := mini(VIEW_SIZE.x - 2, int(ceil(hi.x)) + 1)
	var y1 := mini(VIEW_SIZE.y - 2, int(ceil(hi.y)) + 1)
	var inner := _slab_box(Content.SLAB_INSET)
	var outer := _slab_box(-0.1)
	var near := _spheres_near(Vector2(x0, y0), Vector2(x1, y1))
	# Hit map over the bbox plus a 1 px border: distance to the character, INF for a miss.
	var w := x1 - x0 + 3
	var h := y1 - y0 + 3
	var tmap := PackedFloat32Array()
	tmap.resize(w * h)
	for gy in range(h):
		for gx in range(w):
			var sp := Vector2(x0 - 1 + gx + 0.5, y0 - 1 + gy + 0.5)
			var o := _camera.project_ray_origin(sp)
			var dir := _camera.project_ray_normal(sp)
			var best := INF
			for cb in char_boxes:
				best = minf(best, _ray_obb(o, dir, cb[2], cb[1]))
			tmap[gy * w + gx] = best
	var reference := 0
	var agree := 0
	var excluded := 0
	var debug: Image = null
	if frame in SCREENSHOT_FRAMES:
		# For human review: white = expected visible, dark = expected hidden, blue = excluded;
		# red marks a pixel where the frame disagrees with the reference.
		debug = Image.create(x1 - x0 + 1, y1 - y0 + 1, false, Image.FORMAT_RGB8)
		debug.fill(Color(0.3, 0.3, 0.3))
	for y in range(y0, y1 + 1):
		for x in range(x0, x1 + 1):
			var gx := x - x0 + 1
			var gy := y - y0 + 1
			var t_char: float = tmap[gy * w + gx]
			# 1 px erosion: the pixel and its 4 neighbours must all hit the character.
			if t_char == INF or tmap[gy * w + gx - 1] == INF or tmap[gy * w + gx + 1] == INF \
					or tmap[(gy - 1) * w + gx] == INF or tmap[(gy + 1) * w + gx] == INF:
				continue
			var sp0 := Vector2(x + 0.5, y + 0.5)
			var d0 := _camera.project_ray_normal(sp0)
			var o0 := _camera.project_ray_origin(sp0)
			var t_inner := _ray_aabb(o0, d0, inner)
			var t_outer := _ray_aabb(o0, d0, outer)
			# Rays through the slab's soft border, or that meet the slab and the character
			# within 5 cm of each other, have no reliable reference.
			if (t_outer < INF and t_inner == INF) or (t_inner < INF and absf(t_inner - t_char) < 0.05) \
					or _occluded(o0, d0, t_char - 0.02, -1, [], true, false, near):
				excluded += 1
				if debug != null:
					debug.set_pixel(x - x0, y - y0, Color(0.1, 0.2, 0.9))
				continue
			var expect_visible := t_inner == INF or t_char < t_inner
			var c := img.get_pixel(x, y)
			var shown := c.r > 0.6 and c.b > 0.6 and c.g < 0.35
			reference += 1
			if shown == expect_visible:
				agree += 1
			if debug != null:
				debug.set_pixel(x - x0, y - y0, Color(1, 0, 0) if shown != expect_visible else (Color.WHITE if expect_visible else Color(0.05, 0.05, 0.05)))
	if debug != null:
		debug.save_png("%s/character_reference_%03d.png" % [_out_dir, frame])
	return {"pose": pose, "reference_pixels": reference, "agreeing_pixels": agree, "excluded_pixels": excluded}


func _measure_lights(img: Image) -> Dictionary:
	var out := {}
	var s = _on_screen(Content.SUN_ROI, 6.0)
	out["directional"] = {"intensity": _sun.light_energy, "roi_luma": null if s == null else _patch_luma(img, s, 2)}
	for k in range(4):
		var p: Vector3 = Content.OMNI_POSITIONS[k]
		var ground := Vector3(p.x, 0.0, p.z)
		var so = _on_screen(ground, 6.0)
		out["omni_%d" % k] = {"intensity": _omnis[k].light_energy, "roi_luma": null if so == null else _patch_luma(img, so, 2)}
	return out


func _footprint(caster: Vector3, receiver_y: float) -> Vector3:
	var d := Content.SUN_DIRECTION
	return caster + d * ((receiver_y - caster.y) / d.y)


# Where S2 to S4 look for the shadow. The lit control is SHADOW_CONTROL_OFFSET beside it.
func _shadow_points() -> Dictionary:
	return {
		# Ring casters: the ROI sits under the tube (+0.4 m in x), not under the hole.
		"mesh_floor_under_splat_object": _footprint(Content.S2_CASTER + Vector3(0.4, 0, 0), Content.S2_FLOOR_CENTER.y),
		"splat_ground_under_mesh": _footprint(Content.S3_MESH_CENTER, 0.0),
		"splat_object_over_splat_world": _footprint(Content.S4_CASTER + Vector3(0.4, 0, 0), 0.0),
	}


func _measure_shadows(img: Image) -> Dictionary:
	var setups := _shadow_points()
	var out := {}
	for name in setups:
		var p: Vector3 = setups[name]
		var s = _on_screen(p, 6.0)
		var c = _on_screen(p + Content.SHADOW_CONTROL_OFFSET, 6.0)
		out[name] = {"shadow_luma": null if s == null else _patch_luma(img, s, 1),
				"control_luma": null if c == null else _patch_luma(img, c, 1)}
	return out


func _frustum_objects() -> Array:
	var planes := _camera.get_frustum()
	var out := []
	for i in range(_objects.size()):
		var a: Dictionary = _assets[Content.asset_index(i)]
		var xf: Transform3D = _objects[i].global_transform
		var box: AABB = xf * a["body_aabb"]
		var inside := true
		for pl in planes:
			var all_out := true
			for c in range(8):
				if not pl.is_point_over(box.get_endpoint(c)):
					all_out = false
					break
			if all_out:
				inside = false
				break
		if inside:
			out.append(i)
	return out


# Loads the whole world for ray queries, as a level start would. A world the engine cannot test answers ERR_UNAVAILABLE.
func _prepare_world_rays() -> int:
	var director: Object = Engine.get_singleton("GaussianSplatSceneDirector")
	if director == null or not director.has_method("prepare_ray_query_region"):
		return ERR_UNAVAILABLE
	return director.prepare_ray_query_region(_scene.get_world_3d(), _world_node.world.bounds)


func _collect_world_ray_splats(world_info: Dictionary) -> void:
	var positions: PackedVector3Array = world_info["positions"]
	var scales: PackedVector3Array = world_info["scales"]
	var opacities: PackedFloat32Array = world_info["opacities"]
	var fence_first: int = world_info["fence_first"]
	var fence_end: int = fence_first + world_info["counts"]["fence"]
	for i in range(positions.size()):
		var extent := 5.0 * scales[i]
		if AABB(positions[i] - extent, 2.0 * extent).intersects(PICK_WORLD_BOX):
			_world_ray_splats.append([positions[i], scales[i], opacities[i], i >= fence_first and i < fence_end])


# The engine's answer, asked live: right after the frame's inputs moved the objects and before the frame is drawn, as a game
# asks it. Only the answer and the world's residency are taken here; the reference is computed after the run.
func _pick_live() -> Dictionary:
	var director: Object = Engine.get_singleton("GaussianSplatSceneDirector")
	if director == null or not director.has_method("intersect_ray"):
		return {"api_available": false, "api": ""}
	var o := _camera.project_ray_origin(_cursor_px)
	var query := GaussianSplatRayQueryParameters3D.create(o, o + _camera.project_ray_normal(_cursor_px) * _camera.far)
	query.alpha_threshold = PICK_ALPHA
	var result := GaussianSplatRayQueryResult3D.new()
	var start := Time.get_ticks_usec()
	var hit: bool = director.intersect_ray(_scene.get_world_3d(), query, result)
	return {"api_available": true, "api": "GaussianSplatSceneDirector.intersect_ray", "query_usec": Time.get_ticks_usec() - start,
			"hit_key": str(result.collider_id) if hit else null, "hit_distance": result.distance if hit else null,
			"partial": result.partial,
			"world_splats_on_cpu": _world_rays_ready == OK or _world_node.world.get("payload/has_resident_data")}


# The CPU reference for that answer, from the harness's own splats and the world resource. It never reads the answer.
func _pick_reference(char_boxes: Array, world_splats_on_cpu: bool) -> Dictionary:
	var target := Content.PICK_TARGET_INDEX
	var o := _camera.project_ray_origin(_cursor_px)
	var d := _camera.project_ray_normal(_cursor_px)
	var crossed := _object_splats_on_ray(o, d)
	var first := _first_covering(crossed)
	crossed.append_array(_world_splats_on_ray(o, d))
	var first_of_all := _first_covering(crossed)
	var limit: float = first["t"] if not first.is_empty() else _camera.far
	var under: bool = first.get("object", -1) == target and not _occluded(o, d, limit, -1, char_boxes, true, true, [])
	# A region is resident when its splats have a CPU copy. Regions the ray does not enter before the hit do not matter.
	var regions: Array = _world_node.world.get_chunk_aabbs()
	if regions.is_empty():
		regions = [_world_node.world.bounds]  # A paged HLOD world publishes no region list to scripts.
	var enters_region := regions.any(func(box: AABB) -> bool: return _ray_aabb(o, d, box) < limit)
	return {"target_under_cursor": under, "target_key": str(_objects[target].get_instance_id()),
			"reference_object": first.get("object"), "reference_distance": first.get("t"),
			# The same with the world's splats: what the query must answer when nothing on the ray is missing.
			"world_key": str(_world_node.get_instance_id()), "reference_hit": _reference_hit(first_of_all, o, d),
			"ray_region_resident": world_splats_on_cpu or not enters_region}


# Each object's key and the colour its asset is authored in (SH DC only), for A6's image check.
func _pick_colors() -> Dictionary:
	var out := {}
	for j in range(_objects.size()):
		out[str(_objects[j].get_instance_id())] = _rgb(Content.ASSET_COLORS[j / 8])
	return out


func _reference_hit(first: Dictionary, o: Vector3, d: Vector3) -> Dictionary:
	if first.is_empty() or not PICK_WORLD_BOX.has_point(o + d * first["t"]):
		return {"known": false}  # Past the part of the world that the reference knows.
	var object: int = first["object"]
	return {"known": true, "key": str((_objects[object] if object >= 0 else _world_node).get_instance_id()),
			"distance": first["t"], "fence_share": first["fence_share"]}


# [distance, alpha, -1, is_fence] of every world splat that the ray passes near enough to count.
func _world_splats_on_ray(o: Vector3, d: Vector3) -> Array:
	var crossed := []
	for splat in _world_ray_splats:
		var s: Vector3 = splat[1]
		# In units of sigma the splat is a unit sphere; the distance of a line from a point is |r x d| / |d|.
		var r: Vector3 = (splat[0] - o) / s
		var u := d / s
		var length_squared := u.length_squared()
		var q := r.cross(u).length_squared() / length_squared
		if q > 23.0:  # As far as the objects' reach (4.71 sigma, rounded up).
			continue
		var t := r.dot(u) / length_squared
		var alpha := exp(-0.5 * q) * minf(splat[2], 0.99)
		if t >= 0.0 and alpha > 1.0 / 255.0:
			crossed.append([t, alpha, -1, splat[3]])
	return crossed


# Every object splat near the ray: [distance, alpha, object, false].
func _object_splats_on_ray(origin: Vector3, dir: Vector3) -> Array:
	var crossed := []  # [distance, alpha, object]
	for j in range(_objects.size()):
		var inv: Transform3D = _objects[j].global_transform.affine_inverse()
		var o := inv * origin
		var d := inv.basis * dir
		var a: Dictionary = _assets[Content.asset_index(j)]
		var reach: AABB = a["asset_reach"]
		if _ray_aabb(o, d, reach) == INF:
			continue
		var positions: PackedFloat32Array = a["positions"]
		var scales: PackedFloat32Array = a["scales"]
		var logits: PackedFloat32Array = a["opacity_logits"]
		for i in range(logits.size()):
			var s := Vector3(scales[3 * i], scales[3 * i + 1], scales[3 * i + 2])
			# In units of sigma the splat is a unit sphere; the distance of a line from a point is |r x d| / |d|.
			var r := (Vector3(positions[3 * i], positions[3 * i + 1], positions[3 * i + 2]) - o) / s
			var u := d / s
			var t := r.dot(u) / u.length_squared()
			# The raster caps the opacity before the falloff (tile_binning.glsl, base_opacity).
			var alpha := exp(-0.5 * r.cross(u).length_squared() / u.length_squared()) * minf(1.0 / (1.0 + exp(-logits[i])), 0.99)
			if t >= 0.0 and alpha > 1.0 / 255.0:
				crossed.append([t, alpha, j, false])
	return crossed


# The splat that brings the covered share of the ray to PICK_ALPHA, front to back: its object (-1 for the world) and
# distance. fence_share is the fence's part of everything the ray sees.
func _first_covering(crossed: Array) -> Dictionary:
	crossed.sort_custom(func(a: Array, b: Array) -> bool: return a[0] < b[0])
	var open := 1.0
	var fence := 0.0
	var first := {}
	for splat in crossed:
		if splat[3]:
			fence += open * splat[1]
		open *= 1.0 - splat[1]
		if first.is_empty() and 1.0 - open >= PICK_ALPHA:
			first = {"object": splat[2], "t": splat[0]}
	if not first.is_empty():
		first["fence_share"] = fence
	return first


func _resolve_timing(stats: Dictionary) -> Dictionary:
	var out := {}
	var sources := {}
	for key in TIMING_KEYS:
		for alias in TIMING_KEYS[key]:
			if stats.has(alias):
				out[key] = stats[alias]
				sources[key] = alias
				break
		if out.has(key):
			continue
		for nest in NESTED_STATS:
			var d = stats.get(nest)
			if typeof(d) == TYPE_DICTIONARY:
				for alias in TIMING_KEYS[key]:
					if d.has(alias):
						out[key] = d[alias]
						sources[key] = "%s.%s" % [nest, alias]
						break
			if out.has(key):
				break
	if out.has("gpu_frame_ms"):
		var value: Variant = out["gpu_frame_ms"]
		if not bool(out.get("gpu_frame_valid", false)) or value == null or not is_finite(float(value)):
			out["gpu_frame_ms"] = null
	return {"values": out, "sources": sources}


func _renderer() -> GaussianSplatRenderer:
	var r: GaussianSplatRenderer = _world_node.get_renderer()
	if r == null and not _objects.is_empty() and _objects[0].has_method("get_renderer"):
		r = _objects[0].get_renderer()
	return r


# ------------------------------------------------------------------------------------------
# Image capture without a device flush (#530)
#
# A synchronous readback (Texture2D.get_image()) flushes the device frame, and the flush discards the GPU timestamps the
# device has ready for the next view. Measured on this scene (RTX 3090, 2026-12-14): 20 markers ready after
# frame_post_draw, 0 after get_image(), so 1 of 600 frames had timing; 600 of 600 without the readback. The recorded
# frames are therefore copied with texture_get_data_async(): the timed frames ARE the judged frames. The image rows are
# measured after the run (_measure_captures), because CPU work between two frames leaves the GPU idle and changes the time
# it reports (25 ms of idle per frame: p50 10.2 ms instead of 3.0 ms).


func _request_capture(rd: RenderingDevice, frame: int) -> String:
	var texture := RenderingServer.texture_get_rd_texture(get_root().get_texture().get_rid())
	if not texture.is_valid():
		return "the viewport has no device texture"
	var format := rd.texture_get_format(texture)
	if format.format != RenderingDevice.DATA_FORMAT_R8G8B8A8_UNORM or Vector2i(format.width, format.height) != VIEW_SIZE:
		return "unexpected viewport texture: format %d, %dx%d" % [format.format, format.width, format.height]
	if rd.texture_get_data_async(texture, 0, _store_capture.bind(frame)) != OK:
		return "texture_get_data_async refused"
	return ""


# Preserve the last judged viewport for the synchronous cross-check. Reading it back here would
# discard pending timestamps, and reading the viewport after cooldown would compare different draws.
func _save_last_view(rd: RenderingDevice) -> RID:
	var texture := RenderingServer.texture_get_rd_texture(get_root().get_texture().get_rid())
	var format := RDTextureFormat.new()
	format.format = RenderingDevice.DATA_FORMAT_R8G8B8A8_UNORM  # Checked by _request_capture.
	format.width = VIEW_SIZE.x
	format.height = VIEW_SIZE.y
	format.usage_bits = RenderingDevice.TEXTURE_USAGE_CAN_COPY_TO_BIT | RenderingDevice.TEXTURE_USAGE_CAN_COPY_FROM_BIT | RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT
	var saved := rd.texture_create(format, RDTextureView.new())
	if not saved.is_valid():
		return RID()
	var extent := Vector3(VIEW_SIZE.x, VIEW_SIZE.y, 1)
	if rd.texture_copy(texture, saved, Vector3.ZERO, Vector3.ZERO, extent, 0, 0, 0, 0) != OK:
		rd.free_rid(saved)
		return RID()
	return saved


# Called between two frames: the compression runs on a worker thread, so it adds no GPU idle time there.
func _store_capture(bytes: PackedByteArray, frame: int) -> void:
	_capture_tasks.append(WorkerThreadPool.add_task(_compress_capture.bind(bytes, frame)))


func _compress_capture(bytes: PackedByteArray, frame: int) -> void:
	var packed := bytes.compress(FileAccess.COMPRESSION_ZSTD)
	_captures_mutex.lock()
	_captures[frame] = packed
	_captures_mutex.unlock()


func _captured_image(frame: int, format: Image.Format) -> Image:
	if not _captures.has(frame):
		return null
	var size := VIEW_SIZE.x * VIEW_SIZE.y * 4
	var packed: PackedByteArray = _captures[frame]
	var bytes := packed.decompress(size, FileAccess.COMPRESSION_ZSTD)
	if bytes.size() != size:
		return null
	var img := Image.create_from_data(VIEW_SIZE.x, VIEW_SIZE.y, false, Image.FORMAT_RGBA8, bytes)
	img.convert(format)
	return img


# The image rows of every recorded frame. Each frame's inputs are applied again and must give the digest recorded while the
# frame was drawn: the CPU reference (camera, objects, skeleton) is then the one the image shows. No frame is drawn here.
# `reference` is a synchronous readback of the saved last frame. Its asynchronous copy must hold the same bytes.
func _measure_captures(frames: Array, reference: Image, deadline: int, shots: Dictionary) -> String:
	if reference == null or reference.get_size() != VIEW_SIZE:
		return "viewport capture missing at frame %d" % (frames.size() - 1)
	for task in _capture_tasks:
		WorkerThreadPool.wait_for_task_completion(task)
	for rec in frames:
		var f: int = rec["frame"]
		if Time.get_ticks_msec() > deadline:
			return "run exceeded its wall-clock bound while measuring frame %d" % f
		var img := _captured_image(f, reference.get_format())
		if img == null:
			return "viewport capture missing at frame %d" % f
		if f == frames.size() - 1 and img.get_data() != reference.get_data():
			return "the asynchronous capture of frame %d differs from the synchronous readback" % f
		_apply_inputs(f, rec["t"])
		if _input_digest(rec["t"]) != rec["input_digest"]:
			return "the inputs of frame %d could not be reproduced for its measurement" % f
		var ctx := HashingContext.new()
		ctx.start(HashingContext.HASH_SHA256)
		ctx.update(img.get_data())
		rec["frame_digest"] = ctx.finish().hex_encode()
		var char_boxes := _character_boxes()
		_build_sphere_cache()
		rec["frustum_objects"] = _frustum_objects()
		rec["a4_probes"] = _measure_a4(img, char_boxes)
		rec["a5_tracers"] = _measure_a5(img, char_boxes)
		if rec["pick"]["api_available"]:
			rec["pick"].merge(_pick_reference(char_boxes, rec["pick"]["world_splats_on_cpu"]))
			# The image's own witness: what the drawn frame shows at the cursor. The answer and the CPU reference share a
			# model of the splats; the image does not.
			rec["pick"]["cursor_rgb"] = _rgb(_px(img, _cursor_px))
		rec["character"] = _measure_character(img, f, char_boxes)
		rec["lights"] = _measure_lights(img)
		rec["shadow_rois"] = _measure_shadows(img)
		_report.ok()
		if f in SCREENSHOT_FRAMES:
			var path := "%s/frame_%03d.png" % [_out_dir, f]
			if img.save_png(path) == OK:
				shots[str(f)] = path
				_on_screenshot(f, path)
	return ""


# ------------------------------------------------------------------------------------------
# Required V1 capture. The timed main run, including its delayed GPU results,
# is over before either SubViewport exists. Only the two children draw the world.
# The window shows the pair; the probes read each full-resolution source texture.


func _split_view(side: int) -> SubViewport:
	var view := SubViewport.new()
	view.world_3d = root.find_world_3d()
	view.size = VIEW_SIZE
	view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	view.msaa_3d = Viewport.MSAA_DISABLED
	view.use_taa = false
	_scene.add_child(view)
	var camera := Camera3D.new()
	camera.fov = _camera.fov
	camera.near = _camera.near
	camera.far = _camera.far
	view.add_child(camera)
	camera.make_current()
	var panel := TextureRect.new()
	panel.texture = view.get_texture()
	panel.expand_mode = TextureRect.EXPAND_IGNORE_SIZE
	panel.size = Vector2(VIEW_SIZE) * 0.5
	panel.position = Vector2(side * panel.size.x, panel.size.y * 0.5)
	_scene.add_child(panel)
	return view


static func _split_pose(xf: Transform3D) -> Array:
	var pose := []
	for v in [xf.origin, xf.basis.x, xf.basis.y, xf.basis.z]:
		pose.append_array([v.x, v.y, v.z])
	return pose


func _split_stats(renderer: GaussianSplatRenderer) -> Dictionary:
	# A single consuming read per server frame. Rendering order need not match
	# screen order. Never fill gaps from the renderer's last-view counters.
	var pair: Array = renderer.call("test_get_split_view_stats")
	var by_id := {}
	for row in pair:
		if not row.has("viewport_id") or not row.has("server_frame"):
			return {}
		var key := str(row["viewport_id"])
		if by_id.has(key):
			return {}
		row["viewport_id"] = key
		by_id[key] = row
	return by_id


func _split_sample(view: Dictionary, camera: Camera3D, image: Image, frame: int, t: float,
		engine_frame: int, pose: Array, stats: Dictionary) -> String:
	var row := {"frame": frame, "t": t, "engine_frame": engine_frame, "camera": pose,
			"viewport_id": stats["viewport_id"], "server_frame": stats["server_frame"], "stats": stats}
	if stats.get("camera_transform") is Transform3D:
		row["rendered_camera"] = _split_pose(stats["camera_transform"])
	stats.erase("camera_transform")
	var by_instance: Variant = stats.get("object_drawn_splats_by_instance")
	if by_instance is Dictionary:
		var drawn := []
		for obj in _objects:
			drawn.append(by_instance.get(obj.get_instance_id()))
		stats["object_drawn_splats"] = drawn
	stats.erase("object_drawn_splats_by_instance")
	image.convert(Image.FORMAT_RGBA8)
	var ctx := HashingContext.new()
	ctx.start(HashingContext.HASH_SHA256)
	ctx.update(image.get_data())
	row["frame_digest"] = ctx.finish().hex_encode()
	# The same CPU geometry and occlusion test as A1/A4, projected from
	# this camera. Nothing yields while the helpers use this view.
	var main := _camera
	_camera = camera
	_build_sphere_cache()
	row["frustum_objects"] = _frustum_objects()
	row["a4_probes"] = _measure_a4(image, _character_boxes())
	# Exclusions also belong to one camera and one draw, even when poses repeat.
	var viewport_id := str(camera.get_viewport().get_viewport_rid().get_id())
	for probe in row["a4_probes"]:
		probe["viewport_id"] = viewport_id
		probe["server_frame"] = row["server_frame"]
	_camera = main
	view["frames"].append(row)
	if frame in SCREENSHOT_FRAMES:
		var path := "%s/split_%s_%03d.png" % [_out_dir, view["viewport_id"], frame]
		if image.save_png(path) != OK:
			return "cannot save " + path
		view["screenshots"][str(frame)] = path
	return ""


func _split_frames(renderer: GaussianSplatRenderer, views: Array[SubViewport], run: Dictionary) -> String:
	var records: Array = run["views"]
	var deadline := Time.get_ticks_msec() + WARMUP_TIMEOUT_MSEC
	var stable := 0
	var frame := 0
	while frame < FRAMES:
		var warming := stable < WARMUP_STABLE_FRAMES
		var frozen := frame >= FROZEN_START and frame < FROZEN_START + FROZEN_FRAMES
		var t := (FROZEN_START if frozen else frame) * STEP
		_apply_inputs(frame, t)
		for side in 2:
			# Stay within the reference camera's sweep. Even in the frozen
			# segment the eyes are 60 cm apart and look at the same target.
			var eye := _camera.global_position
			eye.x = 0.5 * (eye.x + (2 * side - 1) * Content.CAMERA_SWAY.x)
			views[side].get_camera_3d().look_at_from_position(eye, Content.CAMERA_TARGET)
		await RenderingServer.frame_pre_draw
		var engine_frame := Engine.get_frames_drawn()
		var poses := []
		for view in views:
			poses.append(_split_pose(view.get_camera_3d().global_transform))
		await GsRuntimeReport.frame_drawn()
		var images: Array[Image] = []
		for view in views:
			var image := view.get_texture().get_image()
			if image == null or image.get_size() != VIEW_SIZE:
				return "missing or wrong-sized viewport image at frame %d" % frame
			images.append(image)
		# Capture what the window displayed, including panel placement and scaling,
		# on the same draw as both source images.
		if not warming and frame in SCREENSHOT_FRAMES:
			var texture := root.get_texture()
			var window: Image = texture.get_image() if texture != null else null
			if window == null or window.is_empty() or window.get_size() != VIEW_SIZE:
				return "missing or wrong-sized split window image at frame %d" % frame
			var path := "%s/split_root_%03d.png" % [_out_dir, frame]
			if window.save_png(path) != OK:
				return "cannot save " + path
			run["screenshots"][str(frame)] = path
		var pair := _split_stats(renderer)
		if Time.get_ticks_msec() > deadline:
			return "split warm-up timed out" if warming else "split run timed out at frame %d" % frame
		var left: String = records[0]["viewport_id"]
		var right: String = records[1]["viewport_id"]
		var paired: bool = pair.size() == 2 and pair.has(left) and pair.has(right) and pair[left]["server_frame"] == pair[right]["server_frame"]
		if warming:
			var ready: bool = paired
			for stats in pair.values():
				ready = ready and int(stats.get("hlod_world_draw_records", 0)) > 0 and int(stats.get("hlod_instance_draw_records", 0)) > 0
			stable = stable + 1 if ready else 0
			if stable == WARMUP_STABLE_FRAMES:
				for record in records:
					var stats: Dictionary = pair[record["viewport_id"]]
					var serial := _copy_keys(stats, ["viewport_id", "server_frame", "frame_count", "main_view_frame_count"])
					serial["engine_frame"] = engine_frame
					record["serial_before"] = serial
				deadline = Time.get_ticks_msec() + RUN_TIMEOUT_MSEC
		else:
			if not paired:
				return "no matching server-frame pair at frame %d" % frame
			for side in 2:
				var record: Dictionary = records[side]
				var problem := _split_sample(record, views[side].get_camera_3d(), images[side], frame, t,
						engine_frame, poses[side], pair[record["viewport_id"]])
				if problem != "":
					return problem
			frame += 1
		# With a render thread frame_drawn() already waited for this tick.
		if not GsRuntimeReport.has_render_thread():
			await process_frame
	return ""


func _split_screen(renderer: GaussianSplatRenderer) -> Dictionary:
	var run := {"schema": "gs-combined-1/split/v1", "variant": _variant_id, "complete": false,
			"problem": "split capture unavailable", "size": [VIEW_SIZE.x, VIEW_SIZE.y], "frames_requested": FRAMES,
			"views": [], "screenshots": {}}
	if renderer == null or not renderer.has_method("test_set_split_viewports") or not renderer.has_method("test_get_split_view_stats"):
		run["problem"] = "split capture requires the per-view counters of a tests-enabled build"
		return run
	await process_frame
	root.disable_3d = true
	var views: Array[SubViewport] = [_split_view(0), _split_view(1)]
	for view in views:
		run["views"].append({"viewport_id": str(view.get_viewport_rid().get_id()),
				"world_id": str(view.find_world_3d().scenario.get_id()), "frames": [], "screenshots": {}})
	if renderer.call("test_set_split_viewports", views[0].get_viewport_rid(), views[1].get_viewport_rid()) == true:
		run["problem"] = await _split_frames(renderer, views, run)
		renderer.call("test_set_split_viewports", RID(), RID())
		run["complete"] = run["problem"] == ""
	return run


# ------------------------------------------------------------------------------------------
# Run


# Current frame only. Godot names a light by scene instance RID. Keep a missing entry absent,
# a malformed one visible and a changed RID distinct from the lamp that warmed the atlas.
func _shadow_snapshot(stats: Dictionary) -> Dictionary:
	var out := _copy_keys(stats, ["frame_count", "main_view_frame_count", "shadow_light_frame", "shadow_caster_frame",
			"shadow_caster_passes_cast", "shadow_caster_passes_refused", "shadow_no_caster_rastered", "shadow_light_overflow_passes"])
	if stats.has("shadow_casters_rastered"):
		out["shadow_casters_rastered_total"] = stats["shadow_casters_rastered"]
	var lights := {"directional": _sun}
	var roof_x := {}
	for k in range(_omnis.size()):
		var label := "omni_%d" % k
		lights[label] = _omnis[k]
		roof_x[label] = _omni_roofs[k].global_position.x
	out["shadow_run"] = _world_stamp
	out["shadow_roof_x"] = roof_x
	var ids := {}
	var per_light = stats.get("shadow_casters_rastered_per_light")
	var kinds = stats.get("shadow_light_pass_kinds")
	var named := {}
	var faces := {}
	for label in lights:
		var light: Light3D = lights[label]
		var rid := light.get_instance().get_id()
		if light.shadow_enabled:
			ids[label] = str(rid) # Preserve all bits across JSON.
		if per_light is Dictionary and per_light.has(rid):
			named[label] = per_light[rid]
		if kinds is Dictionary and kinds.has(rid):
			faces[label] = kinds[rid]
	out["shadow_light_ids"] = ids
	if per_light is Dictionary:
		out["shadow_casters_rastered"] = named
	if kinds is Dictionary:
		out["shadow_light_faces"] = faces
	return out


# #2009. The roofs stay still. Start with one ordinary ball parked one metre
# from each lamp, then move exactly one of them per draw, out and back within
# its lamp's range. Return all balls to the gameplay positions before the
# separate mesh control. No object is created, hidden or reparented.
func _set_shadow_balls(step: int) -> void:
	if step == 0:
		for k in range(_omnis.size()):
			_objects[SHADOW_BALL_FIRST + k].global_position = _omnis[k].global_position + Vector3.BACK
	elif step <= 2 * _omnis.size():
		var k := (step - 1) / 2
		var dx := 0.5 if step % 2 == 1 else 0.0
		_objects[SHADOW_BALL_FIRST + k].global_position = _omnis[k].global_position + Vector3(dx, 0, 1)
	else:
		for k in range(_omnis.size()):
			var index := SHADOW_BALL_FIRST + k
			_objects[index].transform = Content.object_transform(index, 0.0)


func _shadow_ball_snapshot(stats: Dictionary) -> Dictionary:
	var balls := {}
	for k in range(_omnis.size()):
		var ball: GaussianSplatNode3D = _objects[SHADOW_BALL_FIRST + k]
		var lamp: OmniLight3D = _omnis[k]
		var offset := ball.global_position - lamp.global_position
		balls["omni_%d" % k] = {"id": str(ball.get_instance_id()), "offset": [offset.x, offset.y, offset.z],
				"range": lamp.omni_range, "active": ball.get_cast_shadow() and ball.is_visible_in_tree()
				and lamp.shadow_enabled and lamp.is_visible_in_tree() and lamp.light_energy > 0.0}
	return {"engine_frame": Engine.get_frames_drawn(), "stats": _shadow_snapshot(stats),
			"balls": balls, "fixed_digest": _input_digest(0.0, true)}


func _run() -> void:
	_variant_id = _variant()
	if not SCENARIOS.has(_variant_id):
		_fail("unknown variant %s" % _variant_id)
		return
	_report = GsRuntimeReport.new(_scenario_name())
	var deadline := Time.get_ticks_msec() + RUN_TIMEOUT_MSEC
	if not FileAccess.file_exists("res://project.godot") or Engine.is_editor_hint():
		_fail("A native game project, without editor or project manager, is required")
		return
	var rd := RenderingServer.get_rendering_device()
	if rd == null or OS.has_feature("headless"):
		_fail("Native RenderingDevice required")
		return
	_out_dir = _output_dir()
	DirAccess.make_dir_recursive_absolute(_out_dir)
	var pinned := _pin_settings()
	get_root().size = VIEW_SIZE
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	RenderingServer.set_default_clear_color(Color.BLACK)
	var world_info := Content.build_world()
	var world := _build_world_resource(world_info)
	if world.has("error"):
		_fail(world["error"])
		return
	_build_scene()
	var baseline := await _measure_device_baseline(rd)
	_add_splats(world["resource"])
	_collect_world_ray_splats(world_info)
	var shadow_light_ids := {"directional": _sun.get_instance().get_id()}
	for k in range(_omnis.size()):
		shadow_light_ids["omni_%d" % k] = _omnis[k].get_instance().get_id()
	for light_name in shadow_light_ids:
		if int(shadow_light_ids[light_name]) == 0:
			_fail("shadow caster light %s has zero scene instance RID (get_instance())" % light_name)
			return
	for obj in _objects:
		if not obj.get_cast_shadow():
			_fail("%s is not a shadow caster after set_cast_shadow(true): S1-S4 would measure a scene without splat casters" % obj.name)
			return
	_report.ok()
	_apply_inputs(0, 0.0)
	# The centre of the pixel the path crosses: the pick ray, the CPU reference and A6's image check then all use the point
	# the renderer samples for that pixel.
	_cursor_px = _camera.unproject_position(Content.PICK_PATH_CENTER).floor() + Vector2(0.5, 0.5)
	# Warm-up: pump frames until the world and the objects both draw, or a wall-clock
	# deadline. The deadline binds the pass (tests/AGENTS.md): elapsed time is read after
	# each awaited frame, and a frame that ended past the deadline never counts towards
	# readiness. Expiry fails the run; the verdict re-checks msec <= timeout_msec.
	var warm := {"ready": false, "frames": 0, "msec": 0, "timeout_msec": WARMUP_TIMEOUT_MSEC, "memory": []}
	var warm_start := Time.get_ticks_msec()
	var stable := 0
	# The last warm-up frame's serials: the verdict judges frame 0's freshness against them
	# (#1519), so the first recorded frame is never fresh by default. Absent key stays absent.
	var serial_before := {}
	_world_rays_ready = _prepare_world_rays()
	# Record both controls after readiness, outside the 600 gameplay frames.
	# The final ball snapshot also anchors the existing roof motion control.
	var roof_start := WARMUP_STABLE_FRAMES + 2 + 2 * _omnis.size()
	var rest: Array[Vector3] = []
	for roof in _omni_roofs:
		rest.append(roof.position)
	var probe := {}
	while stable < roof_start + 2:
		if GsRuntimeReport.has_render_thread():
			# A queued post-draw can refer to an older pose. Wait for this
			# submission and drain it before sampling counters or moving again.
			await RenderingServer.frame_pre_draw
			await GsRuntimeReport.frame_drawn()
			RenderingServer.force_sync()
		else:
			await RenderingServer.frame_post_draw
		if _world_rays_ready == ERR_BUSY:
			_world_rays_ready = _prepare_world_rays()
		serial_before = {}
		var elapsed := Time.get_ticks_msec() - warm_start
		warm["msec"] = elapsed
		if elapsed > WARMUP_TIMEOUT_MSEC:
			break
		warm["frames"] += 1
		var r := _renderer()
		var st: Dictionary = r.get_render_stats() if r != null else {}
		if stable == roof_start:
			probe["moved"] = {"engine_frame": Engine.get_frames_drawn(), "stats": _shadow_snapshot(st)}
			for k in range(_omni_roofs.size()):
				_omni_roofs[k].position = rest[k]
		if r == null:
			if stable >= WARMUP_STABLE_FRAMES:
				break # A missing draw cannot be retried as a fresh control.
			stable = 0
			continue
		warm["memory"].append(_copy_keys(st, MEMORY_KEYS))
		serial_before = {"engine_frame": Engine.get_frames_drawn(),
				"gs_game_1_submission_frame": _resolve_timing(st)["values"].get("gs_game_1_submission_frame")}
		if st.has("main_view_frame_count"):
			serial_before["main_view_frame_count"] = st["main_view_frame_count"]
		var ready := r.has_rendered_content() and _world_rays_ready != ERR_BUSY
		ready = ready and str(st.get("hlod_reason", "")) == "active" and int(st.get("hlod_world_draw_records", 0)) > 0 and int(st.get("hlod_instance_draw_records", 0)) > 0
		if not ready and stable >= WARMUP_STABLE_FRAMES:
			break
		stable = stable + 1 if ready else 0
		if stable == WARMUP_STABLE_FRAMES:
			# Pin the lamp assignments to the scene's independent object order.
			var object_ids := []
			for obj in _objects:
				object_ids.append(str(obj.get_instance_id()))
			probe = {"scenario": _scenario_name(), "splats": [], "object_ids": object_ids}
		if stable >= WARMUP_STABLE_FRAMES and stable < roof_start:
			probe["splats"].append(_shadow_ball_snapshot(st))
			_set_shadow_balls(stable - WARMUP_STABLE_FRAMES)
		elif stable == roof_start:
			probe["before"] = _shadow_ball_snapshot(st)
			for k in range(_omni_roofs.size()):
				_omni_roofs[k].position = rest[k] + Vector3.RIGHT * 0.25
		elif stable == roof_start + 2:
			probe["restored"] = {"engine_frame": Engine.get_frames_drawn(), "stats": _shadow_snapshot(st)}
	warm["shadow_probe"] = probe
	warm["ready"] = stable >= roof_start + 2
	if not warm["ready"]:
		_fail("warm-up not ready within %d ms (%d frames, %d stable): the world and objects never both drew in time" % [WARMUP_TIMEOUT_MSEC, warm["frames"], stable])
		return
	# The control of the baseline's renderer check: the same monitor must read 1 now.
	baseline["splat_renderer_alive_with_splats"] = _splat_renderer_alive()
	var renderer := _renderer()
	var frames := []
	var stats_keys_frame0 := []
	var timing_sources := {}
	var shots := {}
	for f in range(FRAMES):
		if Time.get_ticks_msec() > deadline:
			_fail("run exceeded its wall-clock bound at frame %d" % f)
			return
		var frozen := f >= FROZEN_START and f < FROZEN_START + FROZEN_FRAMES
		var t := (FROZEN_START if frozen else f) * STEP
		_apply_inputs(f, t)
		var pick := _pick_live()
		await RenderingServer.frame_post_draw
		var rec := {"frame": f, "engine_frame": Engine.get_frames_drawn(), "t": t, "frozen": frozen, "pick": pick,
				"unix_time": Time.get_unix_time_from_system()}  # Matches gpu_state.json, nothing else reads it.
		var stats: Dictionary = renderer.get_render_stats() if renderer != null else {}
		if f == 0:
			stats_keys_frame0 = stats.keys()
		var copied := _copy_keys(stats, STATS_KEYS)
		copied.merge(_copy_keys(stats, MEMORY_KEYS))
		copied.merge(_shadow_snapshot(stats))
		# A1 (#1313): the renderer keys each object's drawn splats by the node's instance id; the verdict indexes them by
		# the harness's object order (the frustum mask's indices). An object the renderer did not report stays null (missing).
		if stats.has("object_drawn_splats_by_instance") and stats["object_drawn_splats_by_instance"] is Dictionary:
			var by_instance: Dictionary = stats["object_drawn_splats_by_instance"]
			var drawn := []
			for obj in _objects:
				var key: int = obj.get_instance_id()
				drawn.append(by_instance[key] if by_instance.has(key) else null)
			copied["object_drawn_splats"] = drawn
		var timing := _resolve_timing(stats)
		for key in timing["values"]:
			copied[key] = timing["values"][key]
		if f == 0:
			timing_sources = timing["sources"]
		rec["stats"] = copied
		var capture_error := _request_capture(rd, f)
		if capture_error != "":
			_fail("viewport capture failed at frame %d: %s" % [f, capture_error])
			return
		rec["input_digest"] = _input_digest(t)
		frames.append(rec)
	var saved := _save_last_view(rd)
	if not saved.is_valid():
		_fail("could not save the last viewport for the synchronous capture check")
		return
	# These draws only observe delayed results. No new inputs, judged frames or capture samples.
	var timing_cooldown := []
	for i in range(TIMING_COOLDOWN):
		await RenderingServer.frame_post_draw
		if Time.get_ticks_msec() > deadline:
			rd.free_rid(saved)
			_fail("run exceeded its wall-clock bound at timing cooldown %d" % i)
			return
		var stats: Dictionary = renderer.get_render_stats() if renderer != null else {}
		var observation: Dictionary = _resolve_timing(stats)["values"]
		observation.merge(_copy_keys(stats, ["main_view_frame_count"]))
		timing_cooldown.append({"engine_frame": Engine.get_frames_drawn(), "stats": observation})
	# Only now can a synchronous readback flush the device and finish any pending copies.
	var reference_bytes := rd.texture_get_data(saved, 0)
	rd.free_rid(saved)
	if reference_bytes.size() != VIEW_SIZE.x * VIEW_SIZE.y * 4:
		_fail("could not read back the last saved viewport")
		return
	var reference := Image.create_from_data(VIEW_SIZE.x, VIEW_SIZE.y, false, Image.FORMAT_RGBA8, reference_bytes)
	var measure_error := _measure_captures(frames, reference, deadline, shots)
	if measure_error != "":
		_fail(measure_error)
		return
	var adapter := RenderingServer.get_video_adapter_name()
	var gpu_class := "rtx3090" if "3090" in adapter else ("rtx3080" if "3080" in adapter else "unknown")
	_record = {
		"schema": "gs-combined-1/record/v1",
		"variant": _variant_id,
		"scenario": _scenario_name(),
		"frames_requested": FRAMES,
		"segments": {"frozen": [FROZEN_START, FROZEN_START + FROZEN_FRAMES],
				"character": {"front": [0, 200], "inside": [200, 400], "behind": [400, 600]}},
		"taa_enabled": get_root().use_taa,
		"gpu_adapter": adapter,
		"gpu_class": gpu_class,
		# An editor binary reports is_debug_build() at every optimisation level, so the lane
		# that built the binary declares it. Absent means not optimised (P1/P2 then invalid).
		"build_optimized": OS.get_environment("GS_COMBINED_1_BUILD_OPTIMIZED") == "1",
		"build_optimized_source": "env:GS_COMBINED_1_BUILD_OPTIMIZED",
		"engine_version": Engine.get_version_info(),
		"pinned_settings": pinned,
		"route_note": "there is one route, and no setting chooses it",
		"world": {"kind": world["kind"], "streamed": world["streamed"], "chunk_count": world["chunk_count"],
				"payload_mode": world["payload_mode"], "resident_only_reason": world["resident_only_reason"],
				"sh_degree": world["sh_degree"], "splats": world_info["splats"], "counts": world_info["counts"],
				"content_digest": world_info["digest"], "area_m2": world_info["area_m2"]},
		"objects": {"count": _objects.size(), "assets": 4, "tracers_per_object": Content.TRACERS,
				"pick_target": Content.PICK_TARGET_INDEX, "interpenetrating": 8, "pick_colors": _pick_colors()},
		"world_fence_color": _rgb(Content.FENCE_COLOR),
		"world_rays_prepared": _world_rays_ready,
		"shader_time_note": "No material in the scene reads TIME and no wind or effector is present; the harness cannot freeze the engine's own shader clock.",
		"device_baseline": baseline,
		"warmup": warm,
		"serial_before": serial_before,
		"stats_keys_frame0": stats_keys_frame0,
		"timing_sources": timing_sources,
		"timing_cooldown": timing_cooldown,
		"screenshots": shots,
		"frames": frames,
	}
	_record.merge(_record_extras())
	if _requires_split_screen():
		_record["split_screen"] = await _split_screen(renderer)
	var record_path := "%s/record.json" % _out_dir
	var fa := FileAccess.open(record_path, FileAccess.WRITE)
	if fa == null:
		_fail("cannot write record %s" % record_path)
		return
	fa.store_string(JSON.stringify(_record))
	fa.close()
	if _requires_split_screen() and _record.get("split_screen", {}).get("complete") != true:
		_fail("split screen: %s" % _record.get("split_screen", {}).get("problem", "missing capture"))
		return
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({
		"gs_combined_1_status": "record_complete", "variant": _variant_id, "record_path": record_path,
		"frames": frames.size(), "warmup": warm, "world_streamed": world["streamed"], "gpu_adapter": adapter,
		"screenshots": shots})])
	_report.emit_pass({"record_path": record_path})
	_scene.queue_free()
	await RenderingServer.frame_post_draw
	quit(0)
