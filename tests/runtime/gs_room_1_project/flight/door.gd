extends RefCounted

# A continuous approach followed by the same level change a player requests.
const Room := preload("res://room.gd")
const CROSS := 300
var _changed := false
var _observed := -1


func setup(room: Room, _plan: Dictionary) -> void:
	if room.level != 0:
		room.problem = "door must start in the room"


func sample(room: Room, local_frame: int) -> void:
	if local_frame < CROSS:
		var t := smoothstep(0.0, CROSS - 1.0, local_frame)
		# Walk down the centre aisle, then turn into the doorway.
		room.camera.position = Vector3(1.6 * smoothstep(0.46, 1.0, t), Room.EYE, 3.4 - 6.85 * t)
		room.camera.rotation = Vector3(-0.08, -0.26 * sin(PI * t), 0.0)
	else:
		if local_frame == CROSS:
			room.enter(1)
		if room.pending_level >= 0:
			return
		if not _changed:
			_changed = room.level == 1 and room.world.world != null
			_observed = local_frame
		var t := smoothstep(CROSS, 479.0, local_frame)
		room.camera.position = Vector3(0, Room.EYE + 1.4 * t, 4.5 + 0.5 * t)
		room.camera.rotation = Vector3(-0.1 - 0.25 * t, 0, 0)


func finish(room: Room) -> Dictionary:
	return {"complete": _changed and room.level == 1, "request_local_frame": CROSS, "observed_local_frame": _observed}
