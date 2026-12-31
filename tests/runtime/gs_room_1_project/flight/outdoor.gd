extends RefCounted

const Room := preload("res://room.gd")
const SPAWN := 480
var _sun: DirectionalLight3D
var _asset: GaussianSplatAsset
var _nodes: Array[GaussianSplatNode3D] = []
var _target := 120
var _max_admitted := -1
var _max_refused := -1
var _deck_probe := false
var _main_before_spawn: Variant
var _admission_samples: Array[Dictionary] = []


func setup(room: Room, plan: Dictionary) -> void:
	if room.level != 1:
		room.problem = "outdoor needs the yard"
		return
	_asset = GaussianSplatAsset.new()
	if _asset.load_from_file(plan["object"]) != OK or _asset.splat_count <= 0:
		room.problem = "outdoor object could not be loaded"
		return
	_target = 100 if plan["deck"] else 120
	_deck_probe = plan.get("deck_probe", false)
	_sun = DirectionalLight3D.new()
	_sun.rotation_degrees = Vector3(-54, -32, 0)
	_sun.shadow_enabled = true
	_sun.light_energy = 0.85
	room.stage.add_child(_sun)


func sample(room: Room, local_frame: int) -> void:
	# Two sweeping turns past the corners, then hold all rows in the frustum.
	var t := smoothstep(0.0, 570.0, local_frame)
	var a := TAU * t
	room.camera.position = Vector3(4.5 * sin(a), 3.0 + 1.5 * t + sin(2 * a), 5.0 * cos(a))
	room.camera.rotation = Vector3(-0.35 - 0.3 * t, a, 0)
	if _deck_probe and local_frame >= SPAWN - 1:
		# sample() runs before the draw. Include the spawn draw and the final
		# outdoor draw, with the preceding main view only as a clock anchor.
		RenderingServer.frame_post_draw.connect(_observe_draw.bind(room, local_frame), CONNECT_ONE_SHOT)
	if local_frame == SPAWN:
		for i in _target:
			var node := GaussianSplatNode3D.new()
			node.splat_asset = _asset
			node.position = Vector3((i % 12 - 5.5) * 0.55, 0.65, (floori(i / 12.0) - 4.5) * 0.55)
			room.stage.add_child(node)
			_nodes.append(node)
	if local_frame >= SPAWN:
		for i in _nodes.size():
			_nodes[i].position.y = 0.65 + 0.3 * sin(0.04 * (local_frame - SPAWN) + i * 0.35)
		if _deck_probe:
			return
		var renderer: Object = room.world.get_renderer()
		if renderer != null:
			var stats: Dictionary = renderer.get_render_stats()
			_max_admitted = maxi(_max_admitted, int(stats.get("hlod_instance_admitted_objects", -1)))
			_max_refused = maxi(_max_refused, int(stats.get("hlod_instance_refused_objects", -1)))


func _observe_draw(room: Room, local_frame: int) -> void:
	var renderer: Object = room.world.get_renderer()
	var stats: Dictionary = {} if renderer == null else renderer.get_render_stats()
	if local_frame == SPAWN - 1:
		_main_before_spawn = stats.get("main_view_frame_count")
		return
	var admitted: Variant = stats.get("hlod_instance_admitted_objects")
	var refused: Variant = stats.get("hlod_instance_refused_objects")
	_admission_samples.append({
		"local_frame": local_frame, "submission": stats.get("production_metrics", {}).get("gs_game_1_submission_frame"),
		"main_view": stats.get("main_view_frame_count"), "active": stats.get("hlod_active"),
		"camera_frame": stats.get("render_frame_counter"), "view_frame": stats.get("hlod_instance_view_frame"),
		"visible": stats.get("hlod_instance_visible_objects"), "admitted": admitted, "refused": refused,
	})
	if admitted is int and refused is int and admitted >= 0 and refused >= 0:
		_max_admitted = maxi(_max_admitted, admitted)
		_max_refused = maxi(_max_refused, refused)


func finish(_room: Room) -> Dictionary:
	var count := _nodes.size()
	for node in _nodes:
		node.queue_free()
	_nodes.clear()
	_sun.queue_free()
	var result := {"complete": count == _target, "spawn_local_frame": SPAWN, "copies": count,
			"max_admitted": _max_admitted, "max_refused": _max_refused,
			"visible_per_copy": "NOT MEASURED"}
	if _deck_probe:
		result["main_before_spawn"] = _main_before_spawn
		result["admission_samples"] = _admission_samples
	return result
