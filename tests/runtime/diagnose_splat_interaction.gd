extends SceneTree

# CPU interaction with a splat object behind a splat world (#1701, #1706).
# godot --headless --path tests/runtime/splat_collision_project --script <absolute path to this file>
# No camera or rendered pixels. Headless registration can report a missing
# RenderingDevice. The queries still run against the director's scene.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const REGION := AABB(Vector3(-1, -1, -8), Vector3(2, 2, 8))
const STAGES := ["cold_hit", "blocked", "unblocked", "miss", "cold_miss", "preloaded", "switch_off"]

var _report := GsRuntimeReport.new("Splat Switch Interaction")
var _director: Object = Engine.get_singleton("GaussianSplatSceneDirector")
var _ray := GaussianSplatRayQueryParameters3D.create(Vector3.ZERO, Vector3(0, 0, -8))
var _answer := GaussianSplatRayQueryResult3D.new()
var _button := GaussianSplatNode3D.new()
var _lamp := OmniLight3D.new()
var _presses := 0
var _metrics := {"queries": [], "preparation": []}


func _init() -> void:
	_run.call_deferred()


func _run() -> void:
	root.add_child(_lamp)
	_lamp.visible = false
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(1)
	asset.set_positions(PackedFloat32Array([0, 0, 0]))
	asset.set_rotations(PackedFloat32Array([1, 0, 0, 0]))
	asset.set_scales(PackedFloat32Array([0.1, 0.1, 0.1]))
	asset.set_sh_dc_coefficients(PackedFloat32Array([0, 0, 0]))
	asset.set_opacity_logits(PackedFloat32Array([5]))
	_button.splat_asset = asset
	_button.position.z = -6
	root.add_child(_button)
	var error: String = await _exercise()
	if error.is_empty() and (_metrics["queries"].size() != STAGES.size() or _metrics["preparation"].size() != 3):
		error = "Incomplete interaction sequence"
	_metrics["error"] = error
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics)])
	if not error.is_empty():
		push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, error])
		quit(1)
		return
	_report.emit_pass()
	quit(0)


# An actual baked HLOD leaf. Its ray index starts cold even though the tiny
# source is in memory. Give each control its own world and cache identity.
func _obstacle(distance: float) -> GaussianSplatWorld3D:
	var data := GaussianData.new()
	data.resize(1)
	data.set_positions(PackedVector3Array([Vector3(0, 0, -distance)]))
	data.set_scales(PackedVector3Array([Vector3(0.25, 0.25, 0.1)]))
	var rotations: Array[Quaternion] = [Quaternion.IDENTITY]
	data.set_rotations(rotations)
	data.set_opacities(PackedFloat32Array([0.95]))
	data.set_spherical_harmonics(PackedFloat32Array([0, 0, 0]))
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if world.bake_hlod() != OK:
		return null
	var obstacle := GaussianSplatWorld3D.new()
	obstacle.set_auto_apply_on_ready(false)
	obstacle.world = world
	root.add_child(obstacle)
	obstacle.apply_world()
	return obstacle


func _prepare() -> bool:
	var deadline := Time.get_ticks_msec() + 30000
	var status: int = _director.prepare_ray_query_region(root.get_world_3d(), REGION)
	var row := {"initial": status}
	while status == ERR_BUSY and Time.get_ticks_msec() < deadline:
		await process_frame
		status = _director.prepare_ray_query_region(root.get_world_3d(), REGION)
	row["final"] = status
	_metrics["preparation"].append(row)
	return status == OK and Time.get_ticks_msec() < deadline


# The same game code runs for every query. A partial hit can be the switch
# behind an obstacle that has not been tested yet.
func _try_press() -> bool:
	var hit: bool = _director.intersect_ray(root.get_world_3d(), _ray, _answer)
	if not _answer.partial and hit and _answer.collider == _button:
		_lamp.visible = not _lamp.visible
		_presses += 1
	return hit


func _expect(stage: String, collider: Node3D, distance: float, partial: bool, presses: int) -> bool:
	var index: int = _metrics["queries"].size()
	if index >= STAGES.size() or STAGES[index] != stage:
		return false
	var hit := _try_press()
	var label := "none" if _answer.collider == null else ("switch" if _answer.collider == _button else "obstacle")
	_metrics["queries"].append({"stage": stage, "hit": hit, "collider": label, "distance": _answer.distance,
			"partial": _answer.partial, "rest_pose_only": _answer.rest_pose_only, "presses": _presses, "lit": _lamp.visible})
	if hit != (collider != null) or _answer.collider != collider or _answer.partial != partial or _answer.rest_pose_only != hit:
		return false
	if not is_equal_approx(_answer.distance, distance) or not _answer.position.is_equal_approx(Vector3(0, 0, -distance)):
		return false
	if _answer.splat_index != (0 if hit else -1) or _presses != presses or _lamp.visible != (presses % 2 == 1):
		return false
	_report.ok()
	return true


func _exercise() -> String:
	if _director == null or not _director.has_method("prepare_ray_query_region") or not _director.has_method("intersect_ray"):
		return "Missing scene director ray API"
	var obstacle := _obstacle(2.0)
	if obstacle == null or not _expect("cold_hit", _button, 6.0, true, 0):
		return "The provisional switch hit must leave the lamp off"
	if not await _prepare() or not _expect("blocked", obstacle, 2.0, false, 0):
		return "The prepared obstacle must block the switch"
	obstacle.free()
	if not _expect("unblocked", _button, 6.0, false, 1):
		return "Removing the obstacle must let the switch turn the lamp on"

	# Reuse the result after a hit. Neither kind of miss may act on stale data.
	_button.visible = false
	if not _expect("miss", null, 0.0, false, 1):
		return "A miss must clear the hit and leave the lamp alone"
	obstacle = _obstacle(3.0)
	if obstacle == null or not _expect("cold_miss", null, 0.0, true, 1) or not await _prepare():
		return "A partial miss must leave the lamp alone"
	obstacle.free()

	# The earlier cold queries requested their own leaves. Only preparation
	# can have loaded this fresh obstacle before its very first query.
	_button.visible = true
	obstacle = _obstacle(4.0)
	if obstacle == null or not await _prepare() or _metrics["preparation"][-1]["initial"] != ERR_BUSY:
		return "No independent cold region preparation"
	if not _expect("preloaded", obstacle, 4.0, false, 1):
		return "The first query after preparation must already see the obstacle"
	obstacle.free()
	if not _expect("switch_off", _button, 6.0, false, 2):
		return "A second unobstructed press must turn the lamp off"
	return ""
