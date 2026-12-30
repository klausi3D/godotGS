extends RefCounted

const Room := preload("res://room.gd")
const CROSS := 120
var _changed := false
var _observed := -1


func setup(room: Room, _plan: Dictionary) -> void:
	if room.level != 1:
		room.problem = "return must start in the yard"


func sample(room: Room, local_frame: int) -> void:
	if local_frame < CROSS:
		var t := smoothstep(0.0, CROSS - 1.0, local_frame)
		room.camera.position = Vector3(0, lerpf(4.5, Room.EYE, t), lerpf(5.0, -5.3, t))
		room.camera.rotation = Vector3(lerpf(-0.65, -0.08, t), 0, 0)
	else:
		if local_frame == CROSS:
			room.enter(0)
		if room.pending_level >= 0:
			return
		if not _changed:
			_changed = room.level == 0 and room.world.world != null
			_observed = local_frame
			room.dim(0, 1.0)
			room.dim(1, 1.0)
			room.particles.speed_scale = 0.0
		var t := smoothstep(CROSS, 299.0, local_frame)
		room.camera.position = Vector3(0, Room.EYE, lerpf(2.4, 3.4, t))
		room.camera.rotation = Vector3(-0.08, 0, 0)


func finish(room: Room) -> Dictionary:
	return {"complete": _changed and room.level == 0, "request_local_frame": CROSS, "observed_local_frame": _observed}
