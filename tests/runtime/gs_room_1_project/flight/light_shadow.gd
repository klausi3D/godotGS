extends RefCounted

# One shot for the light changes, then the shadow view of GS-ROOM-1.
# Count the scene states submitted to the renderer. No pixel or GPU timing claims.
const DIM_END := 180
const MOVE_END := 420
const OFF_END := 480
const FRAMES := 720

var _camera: Transform3D
var _actor: Transform3D
var _limbs: Array[Transform3D] = []
var _energies: Array[float] = []
var _lamp_position: Vector3
var _bulb_position: Vector3
var _frames := 0
var _valid := true
var _dimming_steps := 0
var _previous_energy := 0.0
var _excursion := 0.0
var _off_frames := 0
var _shadow_frames := 0
var _caster_travel := 0.0
var _previous_z := 0.0


func setup(room, _plan: Dictionary) -> void:
	_camera = room.camera.transform
	_actor = room.character.transform
	for limb in room.limbs:
		_limbs.append(limb.transform)
	for lamp in room.lamps:
		_energies.append(lamp.light_energy)
	_lamp_position = room.lamps[1].position
	_bulb_position = room.bulbs[1].position
	room.dim(0, 0.0)
	room.camera.position = Vector3(-0.55, 1.55, 3.7)
	room.camera.look_at(Vector3(-0.45, 1.4, 0.15))


func sample(room, local_frame: int) -> void:
	_valid = _valid and local_frame == _frames and room.level == 0 and room.world.world != null
	_frames += 1
	var lamp: OmniLight3D = room.lamps[1]
	var bulb: MeshInstance3D = room.bulbs[1]
	if local_frame < DIM_END:
		room.dim(1, lerpf(4.0, 0.2, smoothstep(0.0, DIM_END - 1, local_frame)))
	elif local_frame < MOVE_END:
		var t := float(local_frame - DIM_END) / (MOVE_END - DIM_END - 1)
		room.dim(1, lerpf(0.2, 4.0, smoothstep(0.0, 0.25, t)))
		lamp.position = _lamp_position + Vector3.RIGHT * 1.25 * (1.0 - cos(TAU * t))
		bulb.position = lamp.position
	elif local_frame < OFF_END:
		room.dim(1, 0.0)
	else:
		if local_frame == OFF_END:
			room.dim(1, 16.0)
			room.camera.position = Vector3(0.6, 1.7, 3.6)
			room.camera.rotation_degrees = Vector3(-28.0, -60.0, 0.0)
		shadow_pose(room, local_frame)

	_observe(room, lamp, bulb, local_frame)


# Repeated by the separate picture check, outside the measured flight.
static func shadow_pose(room, local_frame: int) -> void:
	var t := float(local_frame - OFF_END) / (FRAMES - OFF_END - 1)
	room.pose(2.35 - 0.6 * cos(TAU * t), PI / 2.0, sin(8.0 * PI * t))


func _observe(room, lamp: OmniLight3D, bulb: MeshInstance3D, local_frame: int) -> void:
	if not (room.camera.current and room.world.is_visible_in_tree() and lamp.is_visible_in_tree()
			and bulb.is_visible_in_tree() and lamp.position.is_equal_approx(bulb.position)
			and room.lamps[0].light_energy == 0.0):
		_valid = false
	if local_frame < DIM_END:
		if lamp.light_energy > 0.0 and lamp.light_energy < _previous_energy:
			_dimming_steps += 1
		_previous_energy = lamp.light_energy
	elif local_frame < MOVE_END:
		if lamp.light_energy > 0.0 and room.camera.is_position_in_frustum(bulb.global_position):
			_excursion = maxf(_excursion, lamp.position.distance_to(_lamp_position))
	elif local_frame < OFF_END:
		if lamp.light_energy == 0.0:
			_off_frames += 1
	else:
		if room.character.get_child_count() == 0:
			return
		var torso := room.character.get_child(0) as MeshInstance3D
		if lamp.position.is_equal_approx(_lamp_position) and lamp.shadow_enabled \
				and lamp.light_energy == 16.0 \
				and torso != null and torso.mesh != null and torso.is_visible_in_tree() \
				and torso.cast_shadow == GeometryInstance3D.SHADOW_CASTING_SETTING_ON \
				and lamp.global_position.distance_to(torso.global_position) < lamp.omni_range \
				and room.camera.is_position_in_frustum(torso.global_position):
			_shadow_frames += 1
			if _shadow_frames > 1:
				_caster_travel += absf(torso.global_position.z - _previous_z)
			_previous_z = torso.global_position.z


func finish(room) -> Dictionary:
	room.camera.transform = _camera
	room.character.transform = _actor
	for i in _limbs.size():
		room.limbs[i].transform = _limbs[i]
	room.lamps[1].position = _lamp_position
	room.bulbs[1].position = _bulb_position
	for i in _energies.size():
		room.dim(i, _energies[i])
	return {
		"complete": _valid and _frames == FRAMES and _dimming_steps == DIM_END - 1
				and _previous_energy < 0.21 and _excursion > 2.4 and _off_frames == OFF_END - MOVE_END
				and _shadow_frames == FRAMES - OFF_END and _caster_travel > 2.3,
		"dimming_steps": _dimming_steps,
		"lamp_excursion_m": _excursion,
		"both_off_frames": _off_frames,
		"fixed_light_caster_frames": _shadow_frames,
		"caster_travel_m": _caster_travel,
		"blind_spot": "Light and shadow on splats are not measured.",
	}
