extends "gs_combined_1_harness.gd"

# GS-COMBINED-1: the CPU occlusion test behind the A4 and A5 references, run headless on the harness's own functions.
# A ray at any tracer of a ring must count as occluded, whichever half of the ring it is in. The broad phase once sat at
# the top of the ring, and the lower half was never looked at: A4 probes behind it counted as renderer errors.
#
# Then A4's own rays, over the whole path: no object may hide a probe, and probe 7's object reference keeps its distance
# from the soft edge of the fence (Content.pick_ring_height, Content.object_ref_offset).
#
# Last, A5's static rings: over the whole path neither ground nor fence lies behind any of their tracers' windows (#1723).

const OCCLUDER_SCENARIO := "GS Combined Occluder Geometry"
# A5's window is 3 px on each side of the centre; a tracer's glow reaches 6 px.
const RING_GAP_PX := 7.0


func _scenario_name() -> String:
	return OCCLUDER_SCENARIO


func _run() -> void:
	_report = GsRuntimeReport.new(OCCLUDER_SCENARIO)
	_camera = Camera3D.new()
	get_root().add_child(_camera)
	_camera.look_at_from_position(Vector3(0.0, 60.0, 6.0), Vector3(0.0, 60.0, 0.0), Vector3.UP)
	for index in range(Content.ASSET_COUNT):
		_assets.append(Content.build_asset(index))
	# One object per asset, far above the scene's own occluders, alone in front of the camera in its turn.
	for i in range(32):
		var node := Node3D.new()
		get_root().add_child(node)
		node.position = Vector3(1000.0 + 10.0 * i, 60.0, 0.0)
		_objects.append(node)
	for kind in range(Content.ASSET_COUNT):
		var node: Node3D = _objects[range(_objects.size()).filter(func(i: int) -> bool: return Content.asset_index(i) == kind)[0]]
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
	if not _check_a4_rays() or not _check_standing_rings():
		return
	_report.emit_pass()
	quit(0)


func _check_a4_rays() -> bool:
	get_root().size = VIEW_SIZE
	_camera.fov = 75.0
	var img := Image.create(VIEW_SIZE.x, VIEW_SIZE.y, false, Image.FORMAT_RGBA8)
	var reasons := {}
	var fewest := 8
	var nearest := INF
	for frame in range(600):
		var t := frame / 60.0
		_camera.global_transform = Content.camera_transform(t)
		for i in range(_objects.size()):
			_objects[i].transform = Content.object_transform(i, t)
		_build_sphere_cache()
		var included := 0
		for probe in _measure_a4(img, []):
			if probe["cpu_front"] == "excluded":
				reasons[probe["excluded"]] = reasons.get(probe["excluded"], 0) + 1
			else:
				included += 1
		fewest = mini(fewest, included)
		var card: Vector3 = _objects[7].position
		if card.z < Content.FENCE_Z:
			var o := _camera.global_position
			var aim := card + Vector3(Content.object_ref_offset(7), 0.0, 0.0)
			nearest = minf(nearest, _slot_margin(_fence_hit(o, aim - o)["p"].x))
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({"a4_exclusions": reasons, "a4_fewest_probes": fewest,
			"a4_probe_7_edge_distance_m": nearest})])
	for reason in reasons:
		if reason != "coplanar":
			_fail("A4 rays are excluded as %s: %s" % [reason, reasons])
			return false
	_report.ok()
	if nearest < 2.0 * Content.FENCE_SIGMA or Content.object_ref_offset(7) > Content.CARD_HALF - 3.0 * 0.035:
		_fail("probe 7's object reference passes %f m from the slot edge, %f m off its card's middle" % [nearest, Content.object_ref_offset(7)])
		return false
	_report.ok()
	return true


# How far each tracer is above the line of sight over the fence's soft top, which is above the horizon.
func _check_standing_rings() -> bool:
	var top := Content.FENCE_Y.y + 3.0 * Content.FENCE_SIGMA
	var nearest := INF
	for frame in range(600):
		var t := frame / 60.0
		_camera.global_transform = Content.camera_transform(t)
		var eye := _camera.global_position
		for i in Content.STANDING_INDICES:
			var place := Content.object_transform(i, t)
			for local in _assets[Content.asset_index(i)]["tracers"]:
				var p: Vector3 = place * local
				var at_fence := eye + (p - eye) * ((eye.z - Content.FENCE_Z) / (eye.z - p.z))
				nearest = minf(nearest, _camera.unproject_position(Vector3(at_fence.x, top, Content.FENCE_Z)).y - _camera.unproject_position(p).y)
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify({"a5_static_ring_above_fence_px": nearest})])
	if nearest < RING_GAP_PX:
		_fail("a static ring's tracer is %f px above the fence" % nearest)
		return false
	_report.ok()
	return true
