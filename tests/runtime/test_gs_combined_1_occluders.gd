extends "gs_combined_1_harness.gd"

# GS-COMBINED-1: the CPU occlusion test behind the A4 and A5 references, run headless on the harness's own functions.
# A ray at any tracer of a ring must count as occluded, whichever half of the ring it is in. The broad phase once sat at
# the top of the ring, and the lower half was never looked at: A4 probes behind it counted as renderer errors.

const OCCLUDER_SCENARIO := "GS Combined Occluder Geometry"


func _scenario_name() -> String:
	return OCCLUDER_SCENARIO


func _run() -> void:
	_report = GsRuntimeReport.new(OCCLUDER_SCENARIO)
	_camera = Camera3D.new()
	get_root().add_child(_camera)
	_camera.look_at_from_position(Vector3(0.0, 60.0, 6.0), Vector3(0.0, 60.0, 0.0), Vector3.UP)
	for kind in range(4):
		_assets.append(Content.build_asset(kind))
	# One object per asset, far above the scene's own occluders, alone in front of the camera in its turn.
	for i in range(32):
		var node := Node3D.new()
		get_root().add_child(node)
		node.position = Vector3(1000.0 + 10.0 * i, 60.0, 0.0)
		_objects.append(node)
	for kind in range(4):
		var node: Node3D = _objects[kind * 8]
		var parked := node.position
		node.position = Vector3(0.0, 60.0, 0.0)
		_build_sphere_cache()
		var origin := _camera.global_position
		var tracers: Array = _assets[kind]["tracers"]
		var missed := []
		for i in range(tracers.size()):
			var p: Vector3 = node.global_transform * tracers[i]
			if not _occluded(origin, (p - origin).normalized(), 100.0, -1, [], false, false):
				missed.append(i)
		if not missed.is_empty():
			_fail("asset %d: a ray at tracer %s is not occluded" % [kind, missed])
			return
		_report.ok()
		# The ring is open: a ray between its middle and its top meets nothing, so the test above is not just always true.
		# (The middle itself can lie inside the body's bounding sphere.)
		var middle: Vector3 = ((tracers[4] as Vector3) + tracers[12]) * 0.5 + Vector3(0.0, 0.3, 0.0)
		if _occluded(origin, (node.global_transform * middle - origin).normalized(), 100.0, -1, [], false, false):
			_fail("asset %d: a ray through the open ring is occluded" % kind)
			return
		_report.ok()
		node.position = parked
	_report.emit_pass()
	quit(0)
