extends RefCounted

# Look through the front window, then past the curtain edge. Finish on a
# chrome sphere on the room's table, with a bright coat for the probe to see.
const FRONT_END := 180
const BACK_END := 360
const FRAMES := 600
const BALL := Vector3(-2.2, 1.095, 0.1)
const BALL_LAYER := 2

var _camera: Transform3D
var _actor: Transform3D
var _actor_visible: bool
var _particles_visible: bool
var _sphere: MeshInstance3D
var _probe: ReflectionProbe
var _sky: Sky
var _previous_sky: Sky
var _previous_source: int
var _probe_requested := false
var _frames := 0
var _valid := true
var _front := 0
var _particles := 0
var _behind := 0
var _edge_clear := 0
var _reflect := 0


func setup(room, plan: Dictionary) -> void:
	_probe_requested = plan.get("reflection_probe", false)
	_previous_sky = room.environment.sky
	_previous_source = room.environment.reflected_light_source
	_camera = room.camera.transform
	_actor = room.character.transform
	_actor_visible = room.character.visible
	_particles_visible = room.particles.visible
	room.character.visible = false
	room.particles.visible = false

	var mesh := SphereMesh.new()
	mesh.radius = 0.35
	mesh.height = 0.7
	var chrome := StandardMaterial3D.new()
	chrome.metallic = 1.0
	chrome.roughness = 0.08
	_sphere = MeshInstance3D.new()
	_sphere.mesh = mesh
	_sphere.material_override = chrome
	_sphere.position = BALL
	_sphere.layers = BALL_LAYER

	# The optional six-face probe also requests unsupported HLOD views (#1555).
	# The default uses the same sky for the entire chrome pass.
	if not _probe_requested:
		_sky = Sky.new()
		_sky.sky_material = ProceduralSkyMaterial.new()
		return
	_probe = ReflectionProbe.new()
	_probe.position = BALL
	_probe.size = Vector3(5, 4, 5)
	_probe.update_mode = ReflectionProbe.UPDATE_ONCE
	_probe.cull_mask = 1
	_probe.reflection_mask = BALL_LAYER


func _glass_in_view(camera: Camera3D, glass: MeshInstance3D) -> bool:
	var mat := glass.material_override as StandardMaterial3D
	return glass.is_visible_in_tree() and glass.mesh is QuadMesh and mat != null \
			and mat.transparency == BaseMaterial3D.TRANSPARENCY_ALPHA and mat.albedo_color.a > 0.0 \
			and mat.albedo_color.a < 1.0 and camera.is_position_in_frustum(glass.global_position)


func sample(room, local_frame: int) -> void:
	var camera: Camera3D = room.camera
	_valid = _valid and local_frame == _frames and room.level == 0 and camera.current \
			and room.world.is_visible_in_tree() and room.world.world != null
	_frames += 1
	if local_frame < FRONT_END:
		_window(room, camera, local_frame)
	elif local_frame < BACK_END:
		_curtain(room, camera, local_frame)
	else:
		_chrome(room, camera, local_frame)


func _window(room, camera: Camera3D, local_frame: int) -> void:
	# Frozen, seeded particles as in the measurement room. The camera supplies parallax.
	var t := smoothstep(0, FRONT_END - 1, local_frame)
	camera.position = Vector3(lerpf(-1.1, -0.1, t), 1.3, 2.1)
	camera.look_at(room.window.global_position)
	var dust: GPUParticles3D = room.particles
	dust.visible = local_frame >= 90
	if _glass_in_view(camera, room.window) and is_equal_approx(room.window.position.z, room.WINDOW_Z):
		_front += 1
	if dust.is_visible_in_tree() and dust.emitting and dust.amount > 0 and dust.draw_pass_1 != null \
			and dust.use_fixed_seed and dust.speed_scale == 0.0 \
			and camera.is_position_in_frustum(dust.global_position) \
			and dust.position.z > room.window.position.z:
		_particles += 1


func _curtain(room, camera: Camera3D, local_frame: int) -> void:
	var t := smoothstep(FRONT_END, BACK_END - 1, local_frame)
	camera.position = Vector3(lerpf(0.45, 2.75, t), 1.15, 3.5)
	camera.look_at(room.pane.global_position)
	# Geometric sight lines only. The centre stays behind the splat curtain
	# while the right edge comes into view near the end of the traverse.
	var curtain: AABB = room.CURTAIN
	var eye := camera.global_position
	var centre: Vector3 = room.pane.global_position
	if not _glass_in_view(camera, room.pane):
		return
	var edge: Vector3 = centre + Vector3.RIGHT * (room.pane.mesh.size.x / 2.0 - 0.05)
	if centre.z < curtain.position.z \
			and curtain.intersects_segment(eye, centre) != null:
		_behind += 1
		if camera.is_position_in_frustum(edge) and curtain.intersects_segment(eye, edge) == null:
			_edge_clear += 1


func _chrome(room, camera: Camera3D, local_frame: int) -> void:
	if local_frame == BACK_END:
		room.character.position = Vector3(-1.28, 0.0, 0.72)
		room.character.rotation.y = -2.15
		room.character.visible = true
		room.stage.add_child(_sphere)
		if _probe_requested:
			room.stage.add_child(_probe)
		else:
			room.environment.sky = _sky
			room.environment.reflected_light_source = Environment.REFLECTION_SOURCE_SKY
	var angle := lerpf(-0.45, 0.5, smoothstep(BACK_END, FRAMES - 1, local_frame))
	camera.position = BALL + Vector3(1.2 * sin(angle), 0.3, 1.2 * cos(angle))
	camera.look_at(BALL)
	var mat := _sphere.material_override as StandardMaterial3D
	var active: bool
	if _probe_requested:
		active = _probe.is_visible_in_tree() and _probe.intensity > 0.0 \
				and _probe.position == _sphere.position and _probe.update_mode == ReflectionProbe.UPDATE_ONCE \
				and _probe.cull_mask == 1 and (_probe.cull_mask & _sphere.layers) == 0 \
				and (_probe.reflection_mask & _sphere.layers) != 0
	else:
		active = room.environment.sky == _sky and room.environment.reflected_light_source == Environment.REFLECTION_SOURCE_SKY
	if active and _sphere.is_visible_in_tree() and _sphere.mesh != null and mat != null \
			and mat.metallic == 1.0 and mat.roughness < 0.1 \
			and camera.is_position_in_frustum(_sphere.global_position) \
			and (_sphere.layers & camera.cull_mask) != 0 and room.character.is_visible_in_tree():
		_reflect += 1


func finish(room) -> Dictionary:
	if _probe_requested:
		_probe.free()
	else:
		room.environment.reflected_light_source = _previous_source
		room.environment.sky = _previous_sky
	_sphere.free()
	room.camera.transform = _camera
	room.character.transform = _actor
	room.character.visible = _actor_visible
	room.particles.visible = _particles_visible
	return {
		"complete": _valid and _frames == FRAMES and _front == FRONT_END and _particles == 90
				and _behind == BACK_END - FRONT_END and _edge_clear > 0 and _edge_clear < _behind
				and _reflect == FRAMES - BACK_END,
		"front_window_frames": _front,
		"particle_emitter_frames": _particles,
		"pane_centre_behind_curtain_frames": _behind,
		"pane_edge_clear_frames": _edge_clear,
		"reflective_mesh_frames": _reflect,
		"reflection_source": "probe" if _probe_requested else "sky",
		"splat_reflections": "UNSUPPORTED #1555",
		"blind_spot": "No particle, compositing or reflection pixels measured.",
	}
