extends RefCounted

# Stay at the table for a close-up. The upper half catches the wind.
# A small light marks the centre of the steady push as it crosses both halves.
const CENTRE := Vector3(-2.2, 1.08, 0.1)
const CROWN := Color(0.08, 0.85, 1.0)
const BASE := Color(1.0, 0.32, 0.04)

var _camera_pose: Transform3D
var _group: Node3D
var _ball: GaussianSplatNode3D
var _push: SphereEffector3D
var _upper := 0
var _lower := 0
var _regions := false
var _wind_frames := 0
var _push_frames := 0
var _rest_frames := 0
var _crossed := false
var _frames := 0


# Author two regions on a private copy. As in test_splat_region_animation.gd,
# bit 31 marks a valid semantic word. Bits 16..23 hold the wind weight.
func _split(asset: GaussianSplatAsset) -> bool:
	var xyz := asset.get_positions()
	if xyz.size() != asset.splat_count * 3:
		return false
	var words := PackedInt32Array()
	for i in asset.splat_count:
		if xyz[3 * i + 1] > 0.0:
			words.append(1 + (255 << 16) - 0x80000000)
			_upper += 1
		else:
			words.append(2 - 0x80000000)
			_lower += 1
	var metadata := asset.get_import_metadata().duplicate()
	metadata["gs_ply_semantics"] = {"semantic_words": words}
	metadata["regions"] = [{"id": 1, "name": "crown"}, {"id": 2, "name": "base"}]
	asset.set_import_metadata(metadata)
	return _upper > 0 and _lower > 0


func _tint(region: StringName, color: Color) -> bool:
	var id := _ball.get_region_id(region)
	if id <= 0:
		return false
	var style := GaussianSplatRegionOverride.new()
	style.tint = color
	style.tint_strength = 1.0
	style.emissive = color * 0.18
	_ball.set_region_override(id, style)
	return _ball.get("regions/%s/tint" % region) == color and _ball.get("regions/%s/tint_strength" % region) == 1.0


func setup(room, plan: Dictionary) -> void:
	_camera_pose = room.camera.transform
	var asset := GaussianSplatAsset.new()
	if asset.load_from_file(plan.object) != OK or not _split(asset):
		return
	_group = Node3D.new()
	_group.position = CENTRE
	room.stage.add_child(_group)
	room.camera.look_at_from_position(CENTRE + Vector3(0.77, 0.16, 0.05), CENTRE)
	_ball = GaussianSplatNode3D.new()
	_ball.splat_asset = asset
	_ball.set_scene_effectors_enabled(true)
	_ball.set_wind_override_enabled(true)
	_ball.set_wind_enabled(false)
	_ball.set_wind_direction(Vector3.BACK)
	_ball.set_wind_frequency(4.0)
	_group.add_child(_ball)
	_regions = (_tint(&"crown", CROWN) and _tint(&"base", BASE)
			and _ball.get("regions/crown/tint") == CROWN)

	_push = SphereEffector3D.new()
	_push.scope_mode = SphereEffector3D.SCOPE_SUBTREE
	_push.position_mode = SphereEffector3D.POSITION_MODE_STEADY_PUSH
	_push.radius = 0.27
	_push.strength = 0.19
	_push.falloff = 1.0
	_group.add_child(_push)
	var marker := MeshInstance3D.new()
	marker.mesh = SphereMesh.new()
	marker.mesh.radius = 0.04
	marker.mesh.height = 0.08
	marker.material_override = room.material(Color.WHITE, false)
	marker.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	_push.add_child(marker)
	_push.hide()


func sample(_room, local_frame: int) -> void:
	if _ball == null or local_frame != _frames:
		return
	_frames += 1
	var wind := local_frame >= 30 and local_frame < 210
	_ball.set_wind_enabled(wind)
	if wind:
		var gust := 0.15 * sin(PI * (local_frame - 29.5) / 180.0)
		_ball.set_wind_strength(gust)
		if (_ball.is_wind_override_enabled() and _ball.is_wind_enabled()
				and is_equal_approx(_ball.get_wind_strength(), gust)
				and _ball.get_wind_direction() == Vector3.BACK and _ball.get_wind_frequency() > 0.0):
			_wind_frames += 1

	var active := local_frame >= 210 and local_frame < 450
	_push.enabled = active # Visibility alone only hides the marker.
	_push.visible = active
	if active:
		var t := (local_frame - 210.0) / 239.0
		_push.position = Vector3(0.065, 0.085 * sin(TAU * t), -0.5 * cos(PI * t))
	var state := _ball.get_scene_effector_debug_state()
	match local_frame:
		210:
			_crossed = _push.position.z < -0.45
		330:
			_crossed = _crossed and _push.global_position.distance_to(_ball.global_position) < _push.radius
		449:
			_crossed = _crossed and _push.position.z > 0.45
	if active:
		if (state.get("position_active", false) and _push.get_instance_id() in state.get("selected_effector_ids", [])
				and _push.position_mode == SphereEffector3D.POSITION_MODE_STEADY_PUSH and not _ball.is_wind_enabled()):
			_push_frames += 1
	elif (state.get("bound_count", -1) == 0 and not state.get("position_active", true)
			and not wind and not _ball.is_wind_enabled()):
		_rest_frames += 1


func finish(room) -> Dictionary:
	room.camera.transform = _camera_pose
	if _group != null:
		_group.free()
	return {
		"complete": (_frames == 480 and _regions and _wind_frames == 180
				and _push_frames == 240 and _crossed and _rest_frames == 60),
		"frames": _frames, "crown_splats": _upper, "base_splats": _lower, "region_tints": _regions,
		"wind_configured_frames": _wind_frames, "steady_push_bound_frames": _push_frames,
		"rest_frames": _rest_frames, "push_crossed_object": _crossed,
		"limits": "In-memory region and wind properties and CPU effector selection. No GPU displacement or colour measurement."
	}
