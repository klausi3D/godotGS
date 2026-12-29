extends "gs_room_1_harness.gd"

# #1554. Only the optional wall probe uses this script. Keep the same
# camera, generated geometry, lighting and settling rules as wall_close.
func _pictures() -> void:
	_show_all()
	_hide_lamps(true)
	_record["msaa"] = get_root().msaa_3d
	_record["samples"] = []
	for pose in _plan["poses"]:
		_at_wall(pose["distance"])
		_room.camera.rotation_degrees.y += pose["yaw"]
		_room.world.visible = pose["wall"]
		var captured := []
		for color in [Color.BLACK, Color.WHITE]:
			_room.environment.background_color = color
			var key: String = pose["name"] + ("_black" if color == Color.BLACK else "_white")
			var image := await _save("references", key)
			if not _record["problem"].is_empty() or image == null:
				return
			var drawn := _drawn_splats()
			if _room.world.visible and drawn <= 0:
				_stop("missing wall draw " + key)
				return
			captured.append({
				"key": key, "draw": Engine.get_frames_drawn(), "splats": drawn,
				"yaw": _room.camera.rotation_degrees.y - 90.0,
				"distance": _room.camera.position.x + Room.HALF[0].x + 0.25,
				"background": _room.environment.background_color.r,
			})
		_record["samples"].append(captured)
