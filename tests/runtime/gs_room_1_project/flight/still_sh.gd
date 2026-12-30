extends RefCounted

# Keep the entrance view bare for two seconds. Swing past a small SH sphere in
# front of the exhibit, on the camera side of the glass, then recover the view.
const CENTRE := Vector3(0.25, 1.38, 0.90)
const ARC := 55.0
const STILL := 120
const RETURN := 570
const FRAMES := 600

var _saved: Transform3D
var _entrance: Transform3D
var _sphere: GaussianSplatNode3D
var _asset := GaussianSplatAsset.new()
var _nonzero := 0
var _frames := 0
var _still := 0
var _framed := 0
var _left := INF
var _right := -INF
var _ordered := true


func setup(room, plan: Dictionary) -> void:
	_saved = room.camera.transform
	_entrance = Transform3D(Basis.from_euler(Vector3(-0.08, 0, 0)), Vector3(0, room.EYE, 3.4))
	room.camera.transform = _entrance
	if _asset.load_from_file(plan.object) != OK or _asset.get_splat_count() == 0:
		return
	var coefficients := _asset.get_sh_first_order_coefficients()
	if _asset.get_sh_first_order_terms() != 3 or coefficients.size() != 9 * _asset.get_splat_count():
		return
	for value in coefficients:
		if not is_finite(value):
			return
		if value != 0.0:
			_nonzero += 1
	_sphere = GaussianSplatNode3D.new()
	_sphere.position = CENTRE
	_sphere.splat_asset = _asset


func _pose(frame: int) -> Transform3D:
	# Two seconds approaching, then a 110 degree orbit and the reverse approach.
	var angle := deg_to_rad(lerpf(-ARC, ARC, smoothstep(240, 450, frame)))
	var offset := Vector3(0.88 * sin(angle), 0.16, 0.88 * cos(angle))
	var orbit := Transform3D(Basis.IDENTITY, CENTRE + offset).looking_at(CENTRE)
	var weight := smoothstep(STILL, 240, frame) * (1.0 - smoothstep(450, RETURN, frame))
	return _entrance.interpolate_with(orbit, weight)


func sample(room, local_frame: int) -> void:
	_ordered = _ordered and local_frame == _frames and room.level == 0 and room.camera.current
	_frames += 1
	if _sphere == null:
		return
	var camera: Camera3D = room.camera
	if local_frame < STILL:
		if camera.transform == _entrance and not _sphere.is_inside_tree():
			_still += 1
		return
	if local_frame == STILL:
		room.stage.add_child(_sphere)
	if local_frame == RETURN:
		camera.transform = _entrance
		room.stage.remove_child(_sphere)
	if local_frame >= RETURN:
		return
	camera.transform = _pose(local_frame)
	if _sphere.is_visible_in_tree() and _sphere.splat_asset == _asset and camera.is_position_in_frustum(_sphere.global_position):
		var offset := camera.global_position - _sphere.global_position
		var angle := rad_to_deg(atan2(offset.x, offset.z))
		_left = minf(_left, angle)
		_right = maxf(_right, angle)
		_framed += 1


func finish(room) -> Dictionary:
	var returned: bool = room.camera.transform == _entrance and _sphere != null and not _sphere.is_inside_tree()
	room.camera.transform = _saved
	if _sphere != null:
		_sphere.free()
	return {
		"complete": _ordered and _frames == FRAMES and _still == STILL and returned and _nonzero > 0
				and _framed == RETURN - STILL and _left < -54.9 and _right > 54.9,
		"still_pose_frames": _still, "returned_to_entrance": returned,
		"nonzero_first_order_coefficients": _nonzero, "sphere_centre_in_frustum_frames": _framed,
		"azimuth_span_degrees": _right - _left if _framed > 0 else null,
		"blind_spot": "Camera poses and SH input only. No pixel stability, visibility or SH response measured.",
	}
