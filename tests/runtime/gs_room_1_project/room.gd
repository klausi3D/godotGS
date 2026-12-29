extends Node3D

# GS-ROOM-1: a small room of splats with ordinary Godot objects in it. A person can walk through it, and
# tests/runtime/gs_room_1_harness.gd takes its pictures here. The splats come from tests/runtime/gs_room_1_content.py;
# the places below fit its numbers.
#
# Command line after "--": --worlds <room>,<yard> (.ply or .gsplatworld) and --shots <folder> for the P key.

const CURTAIN := AABB(Vector3(1.0, 0.0, 0.95), Vector3(1.6, 2.2, 0.1))
const WINDOW := Rect2(-1.35, 0.55, 1.5, 1.3) # x and y; it stands at WINDOW_Z between the entrance and the exhibit.
const WINDOW_Z := 0.3
const PANE := Rect2(1.5, 0.4, 1.4, 1.5) # Behind the curtain; the right end sticks out.
const PANE_Z := -0.9
const PARTICLES := Vector3(-0.6, 1.5, 0.7)
const DOOR := Vector3(1.6, 1.0, -4.0)
const LAMPS := [Vector3(0.9, 2.35, -1.0), Vector3(-2.3, 1.7, 1.6)]
const LAMP_COLORS := [Color(1.0, 0.9, 0.75), Color(0.8, 0.88, 1.0)]
const CHARACTER_PATH := Vector3(1.8, 0.0, 1.0) # He walks along z through the curtain here.
const EYE := 1.6
const HALF := [Vector2(2.75, 3.75), Vector2(5.7, 5.7)] # How far a player can go in the room and in the yard.

var keep_world_node := false
var pending_level := -1
var playing := true # The harness switches it off before the node enters the tree.
var files: PackedStringArray = [] # Two .gsplatworld files.
var level := -1
var problem := ""

var stage: Node3D # Everything of one level. A level change frees it and builds the next.
var world: GaussianSplatWorld3D
var camera: Camera3D
var environment: Environment
var lamps: Array[OmniLight3D] = []
var bulbs: Array[MeshInstance3D] = []
var window: MeshInstance3D
var pane: MeshInstance3D
var particles: GPUParticles3D
var character: Node3D
var limbs: Array[Node3D] = []

var _dim := [1.0, 1.0]
var _walk := 0.0
var _walking := true
var _yaw := 0.0
var _pitch := 0.0
var _hint: Label
var _shots := "user://"


func _ready() -> void:
	var args := OS.get_cmdline_user_args()
	if files.is_empty() and "--worlds" in args:
		files = args[args.find("--worlds") + 1].split(",")
	if "--shots" in args:
		_shots = args[args.find("--shots") + 1]
	for i in files.size():
		files[i] = baked(files[i])
	if files.size() != 2 or "" in files:
		problem = "two splat worlds are needed; start the room with tests/runtime/gs_room_1.py play"
		push_error(problem)
		return
	camera = Camera3D.new()
	camera.fov = 75.0
	camera.near = 0.05
	camera.far = 100.0
	add_child(camera)
	camera.make_current()
	environment = Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color(0.55, 0.65, 0.8)
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color.WHITE
	environment.ambient_light_energy = 0.12
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var node := WorldEnvironment.new()
	node.environment = environment
	add_child(node)
	enter(0)
	if playing:
		Input.mouse_mode = Input.MOUSE_MODE_CAPTURED
		_hint = Label.new()
		_hint.text = "WASD walk, mouse look, E door, 1 and 2 lamps on or off, mouse wheel dims both, C character, P picture, Esc quit"
		_hint.position = Vector2(12, 8)
		add_child(_hint)


# A .ply becomes a streamed world file next to it, once. That is also what a game ships.
static func baked(path: String) -> String:
	if path.get_extension() != "ply":
		return path if FileAccess.file_exists(path) else ""
	var out := path.get_basename() + ".gsplatworld"
	var data := GaussianData.new()
	if data.load_from_file(path) != OK:
		return ""
	var resource := GaussianSplatWorld.new()
	resource.gaussian_data = data
	if resource.bake_hlod() != OK or resource.save_hlod_paged(out) != OK:
		return ""
	return out


func enter(index: int) -> void:
	var incoming := ResourceLoader.load(files[index], "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatWorld
	if incoming == null:
		problem = "cannot load " + files[index]
		push_error(problem)
		return
	if keep_world_node and world != null:
		# Assigning the resource on the running node lets the renderer prepare
		# the incoming root while the previous world can still be drawn.
		world.world = incoming
		pending_level = index
		# The world node handles frame_pre_draw first. Keep the old camera and
		# furniture together until the node actually publishes its replacement.
		RenderingServer.frame_pre_draw.connect(_follow_world)
	else:
		_show_level(index, incoming)


func _follow_world() -> void:
	var status := world.get_edit_status()
	if status == GaussianSplatWorld3D.EDIT_STATUS_UPDATING:
		return
	RenderingServer.frame_pre_draw.disconnect(_follow_world)
	var next := pending_level
	pending_level = -1
	if status in [GaussianSplatWorld3D.EDIT_STATUS_FAILED, GaussianSplatWorld3D.EDIT_STATUS_NEEDS_BAKE]:
		problem = "world switch failed"
		return
	_show_level(next, null)
	# frame_pre_draw follows the ordinary transform flush. Without this the
	# renderer can cull the new world from outside its walls for one frame.
	camera.force_update_transform()
	# Newly attached lights, meshes and the particle emitter need their first
	# world transform before rendering and frozen particle pre-processing.
	stage.propagate_call(&"force_update_transform")


func _show_level(index: int, incoming: GaussianSplatWorld) -> void:
	if stage != null:
		remove_child(stage)
		stage.queue_free()
	level = index
	stage = Node3D.new()
	add_child(stage)
	lamps.clear()
	bulbs.clear()
	limbs.clear()
	if incoming != null:
		world = GaussianSplatWorld3D.new()
		world.world = incoming
		if keep_world_node:
			add_child(world)
		else:
			stage.add_child(world)
	_add_lamps()
	_add_character()
	_add_door()
	if index == 0:
		_add_furniture()
		_add_glass()
		_add_particles()
		_place(Vector3(0.0, EYE, 2.4 if incoming == null else 3.4), 0.0, -0.08)
	else:
		_place(Vector3(0.0, EYE, 4.5), 0.0, -0.1)


func _place(at: Vector3, yaw: float, pitch: float) -> void:
	_yaw = yaw
	_pitch = pitch
	camera.position = at
	camera.rotation = Vector3(pitch, yaw, 0.0)


# ---- What is in the room ----


static func material(color: Color, shaded := true) -> StandardMaterial3D:
	var out := StandardMaterial3D.new()
	out.albedo_color = color
	out.roughness = 0.9
	if not shaded:
		out.shading_mode = BaseMaterial3D.SHADING_MODE_UNSHADED
	if color.a < 1.0:
		out.transparency = BaseMaterial3D.TRANSPARENCY_ALPHA
		out.cull_mode = BaseMaterial3D.CULL_DISABLED
	return out


static func box(parent: Node, at: Vector3, size: Vector3, look: Material) -> MeshInstance3D:
	var node := MeshInstance3D.new()
	node.mesh = BoxMesh.new()
	node.mesh.size = size
	node.material_override = look
	node.position = at
	parent.add_child(node)
	return node


func _add_lamps() -> void:
	for i in 2:
		var lamp := OmniLight3D.new()
		lamp.position = LAMPS[i]
		lamp.light_color = LAMP_COLORS[i]
		lamp.omni_range = 6.0
		lamp.shadow_enabled = true
		stage.add_child(lamp)
		lamps.append(lamp)
		var bulb := MeshInstance3D.new()
		bulb.mesh = SphereMesh.new()
		bulb.mesh.radius = 0.07
		bulb.mesh.height = 0.14
		bulb.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
		bulb.material_override = material(Color.WHITE, false)
		bulb.position = LAMPS[i]
		stage.add_child(bulb) # Not a child of the lamp: it stays when the lamp is hidden.
		bulbs.append(bulb)
		dim(i, _dim[i])


func dim(index: int, energy: float) -> void:
	_dim[index] = energy
	lamps[index].light_energy = energy
	bulbs[index].material_override.albedo_color = Color(0.1, 0.1, 0.1).lerp(LAMP_COLORS[index], minf(energy, 1.0))


func _add_furniture() -> void:
	var wood := material(Color(0.45, 0.30, 0.18))
	box(stage, Vector3(-2.2, 0.72, 0.1), Vector3(0.8, 0.05, 1.2), wood)
	for x in [-2.55, -1.85]:
		for z in [-0.45, 0.65]:
			box(stage, Vector3(x, 0.35, z), Vector3(0.06, 0.7, 0.06), wood)


func _glass(area: Rect2, z: float, color: Color) -> MeshInstance3D:
	var node := MeshInstance3D.new()
	node.mesh = QuadMesh.new()
	node.mesh.size = area.size
	node.position = Vector3(area.get_center().x, area.get_center().y, z)
	node.material_override = material(color, false)
	node.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	stage.add_child(node)
	var frame := material(Color(0.85, 0.85, 0.82))
	for side in [-1.0, 1.0]:
		var middle := area.get_center()
		box(stage, Vector3(middle.x + side * (area.size.x / 2 + 0.03), middle.y, z), Vector3(0.06, area.size.y + 0.12, 0.05), frame)
		box(stage, Vector3(middle.x, middle.y + side * (area.size.y / 2 + 0.03), z), Vector3(area.size.x, 0.06, 0.05), frame)
	return node


func _add_glass() -> void:
	window = _glass(WINDOW, WINDOW_Z, Color(0.25, 0.75, 0.85, 0.35))
	pane = _glass(PANE, PANE_Z, Color(0.95, 0.45, 0.2, 0.5))


func _add_particles() -> void:
	particles = GPUParticles3D.new()
	particles.amount = 60
	particles.lifetime = 4.0
	particles.preprocess = 4.0
	particles.use_fixed_seed = true
	particles.seed = 7
	particles.position = PARTICLES
	particles.visibility_aabb = AABB(Vector3(-1, -1, -1), Vector3(2, 3, 2))
	var process := ParticleProcessMaterial.new()
	process.emission_shape = ParticleProcessMaterial.EMISSION_SHAPE_BOX
	process.emission_box_extents = Vector3(0.45, 0.35, 0.1)
	process.gravity = Vector3.ZERO
	process.direction = Vector3.UP
	process.initial_velocity_min = 0.02
	process.initial_velocity_max = 0.08
	particles.process_material = process
	particles.speed_scale = 1.0 if playing else 0.0 # Standing still, the seed alone decides where they are.
	var quad := QuadMesh.new()
	quad.size = Vector2(0.06, 0.06)
	quad.material = material(Color(1.0, 0.95, 0.6, 0.6), false)
	quad.material.billboard_mode = BaseMaterial3D.BILLBOARD_PARTICLES
	particles.draw_pass_1 = quad
	particles.cast_shadow = GeometryInstance3D.SHADOW_CASTING_SETTING_OFF
	stage.add_child(particles)


func _add_character() -> void:
	character = Node3D.new()
	stage.add_child(character)
	var coat := material(Color(0.85, 0.20, 0.45))
	var skin := material(Color(0.90, 0.70, 0.55))
	var trousers := material(Color(0.90, 0.90, 0.95)) # Bright: he must stand out from the floor in every light.
	box(character, Vector3(0, 1.1, 0), Vector3(0.42, 0.62, 0.24), coat)
	box(character, Vector3(0, 1.58, 0), Vector3(0.22, 0.26, 0.22), skin)
	for limb in [[Vector3(-0.27, 1.38, 0), 0.6, coat], [Vector3(0.27, 1.38, 0), 0.6, coat],
			[Vector3(0.11, 0.8, 0), 0.8, trousers], [Vector3(-0.11, 0.8, 0), 0.8, trousers]]:
		var joint := Node3D.new()
		joint.position = limb[0]
		character.add_child(joint)
		box(joint, Vector3(0, -limb[1] / 2, 0), Vector3(0.12, limb[1], 0.13), limb[2])
		limbs.append(joint)
	pose(1.4, 0.0, 0.5)


# Where he stands on his line through the curtain, how he is turned, and how far he strides out (-1 to 1).
func pose(z: float, yaw: float, stride: float) -> void:
	character.position = Vector3(CHARACTER_PATH.x, 0.0, z)
	character.rotation.y = yaw
	for i in 4:
		limbs[i].rotation.x = 0.7 * stride * (1.0 if i % 2 == 0 else -1.0)


func _add_door() -> void:
	var at := DOOR if level == 0 else Vector3(0.0, 1.0, -5.9)
	box(stage, at, Vector3(0.95, 2.1, 0.06), material(Color(0.30, 0.16, 0.10)))
	box(stage, at + Vector3(0.36, 0.0, 0.05), Vector3(0.06, 0.06, 0.06), material(Color(0.9, 0.75, 0.3)))


# ---- Play ----


func _process(delta: float) -> void:
	if not playing or stage == null:
		return
	if _walking:
		_walk += delta
		pose(1.0 + 1.5 * sin(0.5 * _walk), 0.0 if cos(0.5 * _walk) > 0.0 else PI, sin(5.0 * _walk))
	var move := Vector3(int(Input.is_physical_key_pressed(KEY_D)) - int(Input.is_physical_key_pressed(KEY_A)), 0.0,
			int(Input.is_physical_key_pressed(KEY_S)) - int(Input.is_physical_key_pressed(KEY_W)))
	var at := camera.position + move.normalized().rotated(Vector3.UP, _yaw) * 1.8 * delta
	camera.position = Vector3(clampf(at.x, -HALF[level].x, HALF[level].x), EYE, clampf(at.z, -HALF[level].y, HALF[level].y))


func _unhandled_input(event: InputEvent) -> void:
	if not playing or stage == null:
		return
	if event is InputEventMouseMotion:
		_yaw -= event.relative.x * 0.003
		_pitch = clampf(_pitch - event.relative.y * 0.003, -1.5, 1.5)
		camera.rotation = Vector3(_pitch, _yaw, 0.0)
	elif event is InputEventMouseButton and event.pressed and event.button_index in [MOUSE_BUTTON_WHEEL_UP, MOUSE_BUTTON_WHEEL_DOWN]:
		var step := 0.1 if event.button_index == MOUSE_BUTTON_WHEEL_UP else -0.1
		for i in 2:
			dim(i, clampf(_dim[i] + step, 0.0, 3.0))
	elif event is InputEventKey and event.pressed and not event.echo:
		match event.physical_keycode:
			KEY_1, KEY_2:
				var i: int = event.physical_keycode - KEY_1
				dim(i, 0.0 if _dim[i] > 0.0 else 1.0)
			KEY_E:
				enter(1 - level)
			KEY_C:
				_walking = not _walking
			KEY_P:
				_save_picture()
			KEY_ESCAPE:
				get_tree().quit()


func _save_picture() -> void:
	_hint.visible = false
	await get_tree().process_frame
	await get_tree().process_frame
	var path := _shots.path_join("room_%s.png" % Time.get_datetime_string_from_system().replace(":", "-"))
	get_viewport().get_texture().get_image().save_png(path)
	print("picture: %s at %s looking %s, lamps %s" % [ProjectSettings.globalize_path(path), camera.position, camera.rotation, _dim])
	_hint.visible = true
