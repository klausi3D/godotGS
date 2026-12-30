extends RefCounted

# Matched inputs, top to bottom: object splats and unshaded meshes.
# The room behind the chart is the independently graded world.
const PATCHES := [
	Color(0.08, 0.08, 0.08), Color(0.4, 0.4, 0.4), Color(0.92, 0.92, 0.92),
	Color(0.8, 0.15, 0.12), Color(0.15, 0.68, 0.2), Color(0.12, 0.28, 0.84),
	Color(0.08, 0.64, 0.68), Color(0.8, 0.62, 0.1),
]
const SIDE := 14
const PHASE := 120

var _chart := Node3D.new()
var _object := GaussianSplatNode3D.new()
var _meshes: Array[MeshInstance3D] = []
var _world_grade := ColorGradingResource.new()
var _object_grade := ColorGradingResource.new()
var _saved_grade: ColorGradingResource
var _saved_mode: Environment.ToneMapper
var _frames := 0
var _matched := [0, 0, 0, 0, 0]
var _ordered := true


func _make_chart(room) -> void:
	var positions := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var logits := PackedFloat32Array()
	var dc := PackedFloat32Array()
	for i in PATCHES.size():
		var colour: Color = PATCHES[i]
		var centre := 0.36 * (i - 0.5 * (PATCHES.size() - 1))
		_meshes.append(room.box(_chart, Vector3(centre, -0.18, 0),
				Vector3(0.29, 0.29, 0.01), room.material(colour, false)))
		for y in SIDE:
			for x in SIDE:
				var u := (x - 0.5 * (SIDE - 1)) * 0.02
				var v := (y - 0.5 * (SIDE - 1)) * 0.02
				positions.append_array([centre + u, 0.18 + v, 0.0])
				scales.append_array([0.021, 0.021, 0.003])
				rotations.append_array([1.0, 0.0, 0.0, 0.0])
				logits.append(6.0)
				dc.append_array([colour.r - 0.5, colour.g - 0.5, colour.b - 0.5])
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(logits.size())
	asset.set_positions(positions)
	asset.set_scales(scales)
	asset.set_rotations(rotations)
	asset.set_opacity_logits(logits)
	asset.set_sh_dc_coefficients(dc)
	_object.splat_asset = asset
	_chart.add_child(_object)
	room.box(_chart, Vector3(0, 0, -0.04), Vector3(2.98, 0.8, 0.02), room.material(Color(0.15, 0.15, 0.15), false))


# Check the actual material and corresponding object DC data at each patch.
func _matching_inputs() -> int:
	var dc := _object.splat_asset.get_sh_dc_coefficients()
	if dc.size() != PATCHES.size() * SIDE * SIDE * 3:
		return 0
	var matches := 0
	for i in _meshes.size():
		var material := _meshes[i].material_override as StandardMaterial3D
		if not _meshes[i].is_visible_in_tree() or material == null:
			continue
		if material.shading_mode != BaseMaterial3D.SHADING_MODE_UNSHADED or not material.albedo_color.is_equal_approx(PATCHES[i]):
			continue
		var start := 3 * SIDE * SIDE * i
		var same := true
		for j in range(start, start + 3 * SIDE * SIDE, 3):
			var colour := Color(dc[j] + 0.5, dc[j + 1] + 0.5, dc[j + 2] + 0.5)
			if not material.albedo_color.is_equal_approx(colour):
				same = false
				break
		if same:
			matches += 1
	return matches


func setup(room, _plan: Dictionary) -> void:
	_saved_grade = room.world.get_color_grading()
	_saved_mode = room.environment.tonemap_mode
	_world_grade.exposure = -1.0
	_object_grade.exposure = 0.75
	_make_chart(room)
	_chart.transform = room.camera.transform.translated_local(Vector3(0, 0, -1.6))
	room.stage.add_child(_chart)


func sample(room, local_frame: int) -> void:
	_ordered = _ordered and local_frame == _frames and room.level == 0 and room.camera.current
	_frames += 1
	# Baseline, ACES, world only, object only, baseline again.
	var phase := floori(float(local_frame) / PHASE)
	var mode := Environment.TONE_MAPPER_ACES if phase == 1 else Environment.TONE_MAPPER_LINEAR
	var world_grade: ColorGradingResource = _world_grade if phase == 2 else null
	var object_grade: ColorGradingResource = _object_grade if phase == 3 else null
	if local_frame % PHASE == 0:
		room.environment.tonemap_mode = mode
		room.world.set_color_grading(world_grade)
		_object.set_color_grading(object_grade)
	if room.environment.tonemap_mode == mode and room.world.get_color_grading() == world_grade \
			and _object.get_color_grading() == object_grade and _object.is_visible_in_tree() \
			and room.world.is_visible_in_tree() and room.camera.is_position_in_frustum(_object.global_position):
		_matched[phase] += 1


func finish(room) -> Dictionary:
	room.environment.tonemap_mode = _saved_mode
	room.world.set_color_grading(_saved_grade)
	var restored: bool = room.environment.tonemap_mode == _saved_mode and room.world.get_color_grading() == _saved_grade
	var patches := _matching_inputs()
	var count := _object.splat_asset.get_splat_count()
	var graded := (_world_grade.enabled and _world_grade.exposure == -1.0
			and _object_grade.enabled and _object_grade.exposure == 0.75)
	_chart.free()
	return {
		"complete": _ordered and _frames == PHASE * _matched.size() and _matched.count(PHASE) == _matched.size()
				and graded and restored and patches == PATCHES.size() and count == patches * SIDE * SIDE,
		"matching_input_pairs": patches, "object_splats": count, "restored": restored,
		"baseline_frames": _matched[0], "aces_frames": _matched[1], "world_grade_only_frames": _matched[2],
		"object_grade_only_frames": _matched[3], "reset_frames": _matched[4],
		"blind_spot": "Scene properties only. Pixel values, grading response and splat versus mesh agreement unmeasured.",
	}
