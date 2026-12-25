extends SceneTree

# Moving splat nodes on the HLOD route, judged on the image (owner condition N7, 2026-12-13).
#
# A streamed (V4 paged) splat world, three GaussianSplatNode3D that an AnimationPlayer moves, turns and scales, wind on
# one node, a recolour on another, and a directional light for which the nodes cast shadows on the world. Every judged
# frame must show, in the pixels of that same frame:
#   - each node at the place and pose the animation has in this frame (three marker balls per node fix position, rotation
#     and scale),
#   - the node's shadow on the splat world at the place the same pose projects to,
#   - the world at every sampled pixel whose ray meets it (nothing black).
# The expected pose is computed here from the authored keys, never read back from the renderer.
#
# The same judge then runs on frames with one defect each: pose one frame late, shadow rows one frame late, a node
# missing, no shadow, no world, no wind, no recolour. A defect whose named codes do not appear in EVERY frame fails the
# scenario: such a judge could not see the defect and its green frames would prove nothing.
#
# Not covered: GaussianAnimationStateMachine (per-splat keyframes) is drawn on no route (docs/features/animation.md).
#
# The runner starts this script with --fixed-fps 60 (run_runtime_validation.py), so a frame advances the animation by
# exactly STEP. The script refuses any other step: the late-pose control is only as strong as the motion per frame.

const GsRuntimeReport := preload("gs_runtime_report.gd")
const SCENARIO := "Moving Nodes On HLOD Route"
const VIEW := Vector2i(1280, 720)
const STEP := 1.0 / 60.0
const LOOP := 3.0 # One animation loop; every path below is periodic in it.
const JUDGED_FRAMES := 180 # One whole loop.
const CONTROL_FRAMES := 24
const STARTUP_MSEC := 60_000
const TIMEOUT_MSEC := 240_000
const SETTLE_FRAMES := 8 # A lower bound on good frames in a row, not a readiness budget (STARTUP_MSEC bounds that).

const CAMERA_POS := Vector3(0.0, 7.6, 10.6)
const CAMERA_TARGET := Vector3(0.5, 0.5, -0.4)
const CAMERA_FOV := 55.0
# The light's travel direction is chosen so that no node marker and no marker shadow ever overlap in the image.
const SUN := Vector3(0.04, -1.0, 1.32)
const NODE_SPACING := 3.3
const NODE_HEIGHT := 2.32
const ORBIT := 0.6
const MARKERS := [Vector3(0.0, 0.55, 0.0), Vector3(-0.5, -0.3, 0.0), Vector3(0.5, -0.3, 0.0)]
const MARKER_RADIUS := 0.12
const MARKER_REACH := 0.2 # Where a marker's splats end in the image.
const COLORS := [Color(0.95, 0.08, 0.08), Color(0.08, 0.2, 0.95), Color(0.08, 0.85, 0.08)]
const TINT := Color(0.95, 0.05, 0.95)
const TINT_PERIOD := 30 # Frames between recolour changes of node TINTED.
const WINDY := 1
const TINTED := 2
const WIND_DIRECTION := Vector3(1.0, 0.0, 0.0)
# gs_deformation.glsl: a forced instance wind has a strength of at least 1 and an opaque splat the weight 0.2.
const WIND_BOUND := 0.21
const WIND_MIN_RANGE := 0.1

# Limits, in pixels of a 1280x720 frame. The body limit is ADR dynamics-on-hlod section 7 row O2 (0.5 px object offset).
# The shadow has no threshold in an ADR. Its 5 px were set as one splat spacing of the first, coarse ground (0.08 m) at
# the farthest shadow, and stay. A late shadow is found by _best_lag, not by this limit.
const BODY_LIMIT_PX := 0.5
const SHADOW_LIMIT_PX := 5.0

const ASSET_SEED := 712
const GROUND_HALF := Vector2(8.0, 8.0)
# The size (sigma) of the ground's splats, from real captures and not from what passes: three hand-held phone scans whose
# ground plane could be fitted have median in-plane sigmas of 1.3, 2.0 and 3.1 cm (largest axis, opaque splats on that
# plane; their 90th percentiles are 3.0, 7.2 and 8.5 cm). The middle one is used. Their scale assumes a camera 1.5 m
# above the ground. Size matters: a splat is lit at its centre and the one nearer to the camera covers the next, so a
# shadow on the ground moves away from the camera by about 0.9 sigma, whatever the shadow map does.
const GROUND_SIGMA := 0.02
# The ground this scenario had first. Its shadows are measured and reported, without a verdict.
const COARSE_GROUND_SIGMA := 0.06
const COARSE_GROUND_FRAMES := 60
const GROUND_STEP_PER_SIGMA := 4.0 / 3.0
# The camera looks 33 degrees down with a half field of view of 27.5: the top image edge meets the floor 82 m ahead and
# 68 m to each side. The floor must reach farther, or the clear colour is in the image without any defect.
const FAR_HALF := 96.0

var _report := GsRuntimeReport.new(SCENARIO)
var _metrics := {"moving_nodes_status": "not_started"}
var _deadline := 0
var _scene: Node3D
var _camera: Camera3D
var _sun: DirectionalLight3D
var _world: GaussianSplatWorld3D
var _renderer: GaussianSplatRenderer
var _player: AnimationPlayer
var _nodes: Array[GaussianSplatNode3D] = []
var _paged_paths: Array[String] = []
var _tint_on := false
var _failed := false
var _frames := 0
var _shadow_off_frames := 0
var _clock := 0.0 # The animation clock while the late-pose control drives the player.
var _tint_held := false
var _trace_file: FileAccess
var _settle_image: Image # The last frame that was not good, for the diagnosis.


func _init() -> void:
	call_deferred("_run")


func _emit_metrics() -> void:
	print("%s %s" % [GsRuntimeReport.METRICS_MARKER, JSON.stringify(_metrics, "", false, true)])


func _cleanup() -> bool:
	if _world != null:
		_world.clear_world()
	_renderer = null
	_world = null
	_nodes.clear()
	if _scene != null:
		_scene.queue_free()
	_scene = null
	# On Windows an outstanding page read can hold a file: pump real frames until it is gone, inside a bound.
	var deadline := Time.get_ticks_msec() + 20_000
	while not _paged_paths.is_empty() and Time.get_ticks_msec() < deadline:
		await RenderingServer.frame_post_draw
		var path := ProjectSettings.globalize_path(_paged_paths[-1])
		if not FileAccess.file_exists(path) or DirAccess.remove_absolute(path) == OK:
			_paged_paths.pop_back()
	return _paged_paths.is_empty()


func _fail(reason: String) -> void:
	if _failed:
		return
	_failed = true
	_metrics["moving_nodes_status"] = "failed"
	_metrics["reason"] = reason
	push_error("%s %s" % [GsRuntimeReport.FAIL_MARKER, reason])
	_emit_metrics()
	await _cleanup()
	quit(1)


func _check(condition: bool, reason: String) -> bool:
	if not condition:
		_fail(reason)
		return false
	_report.ok()
	return true


# ------------------------------------------------------------------------------------------
# Content


static func _dc(c: Color) -> PackedFloat32Array:
	var k := 0.28209479177387814
	return PackedFloat32Array([(c.r - 0.5) / k, (c.g - 0.5) / k, (c.b - 0.5) / k])


func _build_paged_world(sigma: float) -> GaussianSplatWorld:
	var positions := PackedVector3Array()
	var scales := PackedVector3Array()
	var rotations: Array[Quaternion] = []
	var opacities := PackedFloat32Array()
	var sh := PackedFloat32Array()
	var gray := _dc(Color(0.6, 0.6, 0.6))
	# A dense floor that receives the shadows, and a coarse ring around it that fills the view.
	for layer in [[GROUND_HALF, sigma * GROUND_STEP_PER_SIGMA, Vector3(sigma, sigma / 6.0, sigma), false], [Vector2(FAR_HALF, FAR_HALF), 1.0, Vector3(0.8, 0.02, 0.8), true]]:
		var half: Vector2 = layer[0]
		var step: float = layer[1]
		for iz in range(roundi(2.0 * half.y / step)):
			for ix in range(roundi(2.0 * half.x / step)):
				var p := Vector3(-half.x + step * (ix + 0.5), 0.0, -half.y + step * (iz + 0.5))
				if layer[3] and absf(p.x) < GROUND_HALF.x and absf(p.z) < GROUND_HALF.y:
					continue
				# save_hlod_paged() needs centres that survive float reconstruction exactly (#1314).
				positions.append((p * 256.0).round() / 256.0)
				scales.append(layer[2])
				rotations.append(Quaternion())
				opacities.append(0.98)
				sh.append_array(gray)
	var data := GaussianData.new()
	data.resize(positions.size())
	data.set_positions(positions)
	data.set_scales(scales)
	data.set_rotations(rotations)
	data.set_opacities(opacities)
	data.set_spherical_harmonics(sh)
	_metrics["world_splats_%d_mm" % roundi(sigma * 1000.0)] = positions.size()
	var world := GaussianSplatWorld.new()
	world.gaussian_data = data
	if world.bake_hlod() != OK or not world.has_hlod_tree():
		return null
	var path := "user://moving_nodes_%d_%d.gsplatworld" % [OS.get_process_id(), Time.get_ticks_usec()]
	if world.save_hlod_paged(path) != OK:
		return null
	_paged_paths.append(path)
	return ResourceLoader.load(path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE) as GaussianSplatWorld


# Three marker balls. Each ball is point-symmetric about its centre, so its image is centred on the projected centre.
func _build_asset(color: Color) -> GaussianSplatAsset:
	var rng := RandomNumberGenerator.new()
	rng.seed = ASSET_SEED
	var offsets := PackedVector3Array()
	while offsets.size() < 600:
		var v := Vector3(rng.randf_range(-1, 1), rng.randf_range(-1, 1), rng.randf_range(-1, 1))
		if v.length() <= 1.0:
			offsets.append(v * MARKER_RADIUS)
			offsets.append(-v * MARKER_RADIUS)
	var p := PackedFloat32Array()
	var s := PackedFloat32Array()
	var r := PackedFloat32Array()
	var d := PackedFloat32Array()
	var o := PackedFloat32Array()
	var dc := _dc(color)
	for marker in MARKERS:
		for offset in offsets:
			var q: Vector3 = marker + offset
			p.append_array(PackedFloat32Array([q.x, q.y, q.z]))
			s.append_array(PackedFloat32Array([0.025, 0.025, 0.025]))
			r.append_array(PackedFloat32Array([0.0, 0.0, 0.0, 1.0]))
			d.append_array(dc)
			o.append(6.0)
	var asset := GaussianSplatAsset.new()
	asset.set_splat_count(p.size() / 3)
	asset.set_positions(p)
	asset.set_scales(s)
	asset.set_rotations(r)
	asset.set_sh_dc_coefficients(d)
	asset.set_opacity_logits(o)
	return asset


# The authored path of node k. Keys are sampled from it every frame step; _pose() below reads the keys, as the player does.
static func _path(k: int, t: float) -> Array:
	var a := TAU * (t + k / 3.0)
	var position := Vector3((k - 1) * NODE_SPACING + ORBIT * cos(a), NODE_HEIGHT + 0.25 * sin(a), ORBIT * sin(a))
	var roll := 0.7 * sin(TAU * (t / 1.5 + k * 0.21))
	var yaw := 0.4 * sin(TAU * (t / 3.0 + k * 0.4))
	var rotation := Quaternion(Vector3.UP, yaw) * Quaternion(Vector3.BACK, roll)
	return [position, rotation, 1.0 + 0.2 * sin(TAU * (t / 0.75 + k * 0.3))]


const KEY_STEP := 1.0 / 20.0 # Coarser than a frame: the player really interpolates.


static func _pose(k: int, t: float) -> Transform3D:
	var local := fposmod(t, LOOP)
	var key := floorf(local / KEY_STEP + 1e-6)
	var w := clampf(local / KEY_STEP - key, 0.0, 1.0)
	var a := _path(k, key * KEY_STEP)
	var b := _path(k, (key + 1.0) * KEY_STEP)
	var basis := Basis((a[1] as Quaternion).slerp(b[1], w))
	return Transform3D(basis.scaled_local(Vector3.ONE * lerpf(a[2], b[2], w)), (a[0] as Vector3).lerp(b[0], w))


func _build_player() -> void:
	var animation := Animation.new()
	animation.length = LOOP
	animation.loop_mode = Animation.LOOP_LINEAR
	for k in range(3):
		var path := NodePath("Mover%d" % k)
		var position := animation.add_track(Animation.TYPE_POSITION_3D)
		var rotation := animation.add_track(Animation.TYPE_ROTATION_3D)
		var scale := animation.add_track(Animation.TYPE_SCALE_3D)
		for track in [position, rotation, scale]:
			animation.track_set_path(track, path)
		for i in range(int(round(LOOP / KEY_STEP)) + 1):
			var time := minf(i * KEY_STEP, LOOP)
			var key := _path(k, time)
			animation.position_track_insert_key(position, time, key[0])
			animation.rotation_track_insert_key(rotation, time, key[1])
			animation.scale_track_insert_key(scale, time, Vector3.ONE * float(key[2]))
	var library := AnimationLibrary.new()
	library.add_animation("move", animation)
	_player = AnimationPlayer.new()
	_scene.add_child(_player)
	_player.root_node = _player.get_path_to(_scene)
	_player.add_animation_library("", library)
	_player.play("move")


func _build_scene(world: GaussianSplatWorld) -> void:
	_scene = Node3D.new()
	get_root().add_child(_scene)
	var environment := Environment.new()
	environment.background_mode = Environment.BG_COLOR
	environment.background_color = Color.BLACK
	environment.ambient_light_source = Environment.AMBIENT_SOURCE_COLOR
	environment.ambient_light_color = Color(0.3, 0.3, 0.3)
	environment.tonemap_mode = Environment.TONE_MAPPER_LINEAR
	var world_environment := WorldEnvironment.new()
	world_environment.environment = environment
	_scene.add_child(world_environment)
	_camera = Camera3D.new()
	_camera.fov = CAMERA_FOV
	_camera.near = 0.1
	_camera.far = 200.0
	_scene.add_child(_camera)
	_camera.look_at_from_position(CAMERA_POS, CAMERA_TARGET, Vector3.UP)
	_camera.make_current()
	_sun = DirectionalLight3D.new()
	_sun.shadow_enabled = true
	_sun.directional_shadow_mode = DirectionalLight3D.SHADOW_ORTHOGONAL
	_sun.directional_shadow_max_distance = 30.0
	# The light keeps its default bias, as in a game. It moves every shadow by the same amount in every frame: a constant
	# offset, judged against SHADOW_LIMIT_PX, and not to be taken for a late shadow (see _best_lag).
	_scene.add_child(_sun)
	_sun.look_at_from_position(Vector3.ZERO, SUN, Vector3.UP)
	_world = GaussianSplatWorld3D.new()
	_world.set_auto_apply_on_ready(false)
	_world.world = world
	_world.set_hlod_tau_px(1.0)
	_scene.add_child(_world)
	_world.apply_world()
	for k in range(3):
		var node := GaussianSplatNode3D.new()
		node.name = "Mover%d" % k
		node.set_splat_asset(_build_asset(COLORS[k]))
		node.set_cast_shadow(true)
		node.set_wind_override_enabled(true)
		node.set_wind_direction(WIND_DIRECTION)
		node.set_wind_strength(1.0)
		node.set_wind_frequency(5.0)
		node.set_wind_enabled(k == WINDY)
		_scene.add_child(node)
		_nodes.append(node)
	_build_player()


# ------------------------------------------------------------------------------------------
# The judge


# Where a point of the scene is in the image, with the camera of this frame.
func _screen(p: Vector3) -> Vector2:
	return _camera.unproject_position(p)


# The floor point that a point's shadow falls on (the floor is y = 0).
static func _floor_point(p: Vector3) -> Vector3:
	return p - SUN * (p.y / SUN.y)


# Centre of the pixels around `at` that `weight` accepts, or null when there are too few. A pixel's weight is clamped to
# 0..1, so the centre follows the shape and not its shading.
static func _centroid(img: Image, at: Vector2, radius: int, weight: Callable) -> Variant:
	var cx := int(floor(at.x))
	var cy := int(floor(at.y))
	if cx - radius < 0 or cy - radius < 0 or cx + radius >= img.get_width() or cy + radius >= img.get_height():
		return null
	var total := 0.0
	var sum := Vector2.ZERO
	for y in range(cy - radius, cy + radius + 1):
		for x in range(cx - radius, cx + radius + 1):
			var w: float = clampf(weight.call(img.get_pixel(x, y)), 0.0, 1.0)
			total += w
			sum += w * Vector2(x + 0.5, y + 0.5)
	return sum / total if total >= 30.0 else null


static func _body_weight(hue: int, c: Color) -> float:
	# hue 0..2: that channel above the two others; 3: magenta, red and blue above green.
	var v := [c.r, c.g, c.b]
	var lead := 0.0
	if hue == 3:
		lead = minf(c.r, c.b) - c.g
	else:
		lead = v[hue] - maxf(v[(hue + 1) % 3], v[(hue + 2) % 3])
	return (lead - 0.1) * 8.0


# The marker's shape: its colour, or the dark side it shades itself. Only the colour says that the marker is there.
# The weakest channel, because it is near 0 on every marker, in the light and in the shade. The strongest one depends on
# how bright the ambient light leaves the dark side, and moved the measured centre by up to 0.1 px (#1861).
static func _shape_weight(hue: int, floor_luma: float, c: Color) -> float:
	return maxf(_body_weight(hue, c), (1.0 - minf(c.r, minf(c.g, c.b)) / floor_luma - 0.1) * 8.0)


func _expected_hue(k: int) -> int:
	if k == TINTED and _tint_on:
		return 3
	return [0, 2, 1][k]


# Judges one image against the animation time `t`. Returns the sorted codes of everything wrong in it, and the numbers.
func _judge(img: Image, t: float, floor_luma: float) -> Dictionary:
	var codes := {}
	var body_max := 0.0
	var shadow_max := 0.0
	var wind := []
	var points := [] # Per node: what was measured, [bodies, shadows].
	for k in range(3):
		var pose := _pose(k, t)
		var hue := _expected_hue(k)
		var body_found := _find(img, pose, hue, floor_luma, false, 0.0, WIND_BOUND if k == WINDY else 0.0)
		# Wind moves the whole node along one known direction by one unknown distance: the six measured coordinates of the
		# body must agree on it, and the shadow must be where that same sway puts it.
		var shift := 0.0
		if k == WINDY and not body_found.has(null):
			# A window that holds the largest sway (0.21 m each way) reaches the neighbour marker: they are 0.9 m apart
			# at scale 1 and 0.73 m at scale 0.8, and sway together. So it only says where to look: the measurement uses
			# the window of a still node, moved by the sway. A wrong place cuts the marker and shows as an error.
			for pass_index in range(2):
				if not body_found.has(null):
					body_found = _find(img, pose, hue, floor_luma, false, _solve_shift(pose, body_found, false), 0.0)
			if not body_found.has(null):
				shift = _solve_shift(pose, body_found, false)
				wind.append(shift)
				if absf(shift) > WIND_BOUND:
					codes["body_wind_out_of_range:%d" % k] = true
		var shadow_found := _find(img, pose, hue, floor_luma, true, shift, 0.0)
		points.append([body_found, shadow_found])
		for list in [[body_found, "body", false], [shadow_found, "shadow", true]]:
			var found: Array = list[0]
			var what: String = list[1]
			if found.has(null):
				codes["%s_missing:%d" % [what, k]] = true
				continue
			var error := 0.0
			for m in range(3):
				var q: Vector3 = pose * MARKERS[m] + WIND_DIRECTION * shift
				error = maxf(error, _screen(_floor_point(q) if list[2] else q).distance_to(found[m]))
			if what == "body":
				body_max = maxf(body_max, error)
				if error > BODY_LIMIT_PX:
					codes["body_off:%d" % k] = true
			else:
				shadow_max = maxf(shadow_max, error)
				if error > SHADOW_LIMIT_PX:
					codes["shadow_off:%d" % k] = true
	var black := _black_world_samples(img)
	if black > 0:
		codes["world_black"] = true
	var names := codes.keys()
	names.sort()
	return {"codes": names, "body_px": body_max, "shadow_px": shadow_max, "wind_m": wind, "world_black": black, "points": points}


# The centres of node pose's markers (or of their shadows), searched around the pose moved by `shift` along the wind. The
# window holds a marker plus `slack` metres.
func _find(img: Image, pose: Transform3D, hue: int, floor_luma: float, on_floor: bool, shift: float, slack: float) -> Array:
	var found := []
	for marker in MARKERS:
		var p: Vector3 = pose * marker + WIND_DIRECTION * shift
		var depth := -(_camera.global_transform.affine_inverse() * p).z
		var px_per_m := VIEW.y / (2.0 * tan(deg_to_rad(CAMERA_FOV) * 0.5)) / maxf(0.1, depth)
		var radius := int(ceil((MARKER_REACH * pose.basis.get_scale().x * 1.25 + slack) * px_per_m))
		if on_floor:
			found.append(_centroid(img, _screen(_floor_point(p)), radius, func(c: Color) -> float:
				# Dark and grey: a marker is never grey.
				var spread := maxf(c.r, maxf(c.g, c.b)) - minf(c.r, minf(c.g, c.b))
				return 0.0 if spread > 0.08 else (0.8 * floor_luma - c.g) / (0.3 * floor_luma)))
			continue
		var coloured = _centroid(img, _screen(p), radius, func(c: Color) -> float: return _body_weight(hue, c))
		found.append(null if coloured == null else _centroid(img, _screen(p), radius,
				func(c: Color) -> float: return _shape_weight(hue, floor_luma, c)))
	return found


# Which frame an image series shows: the lag in frames (-1, 0 or 1) whose poses fit the measured points best, once each
# node's constant offset is taken out. This is what tells a late node or shadow from one that merely sits beside its
# place. Only the two nodes without wind. A sample is [t, points of _judge].
func _best_lag(samples: Array, on_floor: bool) -> Dictionary:
	var spread := []
	for lag in [-1, 0, 1]:
		var total := 0.0
		var count := 0
		for k in range(3):
			if k == WINDY:
				continue
			var errors := PackedVector2Array()
			var mean := Vector2.ZERO
			for sample in samples:
				var pose := _pose(k, sample[0] - lag * STEP)
				var found: Array = sample[1][k][1 if on_floor else 0]
				for m in range(3):
					if found[m] == null:
						return {"lag": null, "spread_px": []} # A missing marker proves no time.
					var p: Vector3 = pose * MARKERS[m]
					errors.append((found[m] as Vector2) - _screen(_floor_point(p) if on_floor else p))
					mean += errors[-1]
			mean /= errors.size()
			for e in errors:
				total += (e - mean).length_squared()
			count += errors.size()
		spread.append(sqrt(total / count))
	return {"lag": spread.find(spread.min()) - 1, "spread_px": spread}


func _solve_shift(pose: Transform3D, found: Array, on_floor: bool) -> float:
	var num := 0.0
	var den := 0.0
	for m in range(3):
		var p: Vector3 = pose * MARKERS[m]
		var q := p + WIND_DIRECTION * 0.1
		var base := _screen(_floor_point(p) if on_floor else p)
		var slope := (_screen(_floor_point(q) if on_floor else q) - base) / 0.1
		num += slope.dot((found[m] as Vector2) - base)
		den += slope.dot(slope)
	return num / den


# Pixels on a fixed grid whose ray meets the floor and that are black. The clear colour is black, the floor is lit by the
# ambient light even in shadow, and a marker in front of it is coloured: black means nothing was drawn there.
func _black_world_samples(img: Image) -> int:
	var black := 0
	for y in range(8, VIEW.y, 16):
		for x in range(8, VIEW.x, 16):
			var c := img.get_pixel(x, y)
			if maxf(c.r, maxf(c.g, c.b)) < 0.04:
				black += 1
	return black


func _floor_luma(img: Image) -> float:
	# Median of a row of floor pixels no marker and no shadow reaches (top of the image).
	var v := []
	for x in range(8, VIEW.x, 16):
		v.append(img.get_pixel(x, 60).g)
	v.sort()
	return v[v.size() / 2]


# ------------------------------------------------------------------------------------------
# Frames


# One engine frame: the animation, the wind and the recolour of this frame, then its image and the animation time the
# image must show. With `late` the nodes get the pose of the frame before while the clock goes on.
func _frame(late := false) -> Dictionary:
	_frames += 1
	if _frames % TINT_PERIOD == 0 and not _tint_held:
		_set_tint(not _tint_on)
	if late:
		_clock += STEP
		_player.seek(fposmod(_clock - STEP, LOOP), true)
	await RenderingServer.frame_post_draw
	return {"t": fposmod(_clock, LOOP) if late else _player.current_animation_position,
		"stats": _renderer.get_render_stats() if _renderer != null else {}, "img": get_root().get_texture().get_image()}


func _set_tint(on: bool) -> void:
	_tint_on = on
	_nodes[TINTED].set_tint(TINT, 1.0 if on else 0.0)


# What the renderer says about the frame. The image decides; this names the route the image came from.
func _route_codes(stats: Dictionary) -> Array:
	var codes := []
	if not bool(stats.get("hlod_active", false)):
		codes.append("route:not_active(%s)" % str(stats.get("hlod_reason", "missing")))
	if not bool(stats.get("hlod_stream_paged", false)):
		codes.append("route:not_paged")
	if int(stats.get("hlod_world_draw_records", 0)) <= 0:
		codes.append("route:no_world_records")
	if int(stats.get("hlod_instance_admitted_objects", 0)) != 3:
		codes.append("route:admitted_objects=%s" % str(stats.get("hlod_instance_admitted_objects", "missing")))
	if int(stats.get("hlod_stream_nonresident_drawn", -1)) != 0:
		codes.append("route:nonresident_drawn")
	return codes


func _save(img: Image, name: String) -> void:
	var dir := OS.get_environment("GODOTGS_MOVING_NODES_IMAGES")
	if not dir.is_empty():
		img.save_png(dir.path_join(name + ".png"))


# One line per judged image, to tell a constant offset from a late one afterwards.
func _trace(verdict: Dictionary) -> void:
	var dir := OS.get_environment("GODOTGS_MOVING_NODES_IMAGES")
	if dir.is_empty():
		return
	if _trace_file == null:
		_trace_file = FileAccess.open(dir.path_join("trace.jsonl"), FileAccess.WRITE)
	var flat := []
	for node in verdict["points"]:
		for list in node:
			for point in list:
				flat.append(null if point == null else [point.x, point.y])
	_trace_file.store_line(JSON.stringify({"t": verdict["t"], "codes": verdict["codes"], "points": flat}))


func _run_judged() -> bool:
	var body := []
	var shadow := []
	var sway := []
	var tints := {}
	var last_t := -1.0
	var samples := []
	for i in range(JUDGED_FRAMES):
		if not _check(Time.get_ticks_msec() < _deadline, "deadline in judged frame %d" % i):
			return false
		var frame := await _frame()
		var t: float = frame["t"]
		if last_t >= 0.0 and not _check(absf(fposmod(t - last_t, LOOP) - STEP) < 1e-4, "frame %d advanced the animation by %f s, not by one fixed step: start this script with --fixed-fps 60" % [i, fposmod(t - last_t, LOOP)]):
			return false
		last_t = t
		# The AnimationPlayer, and nothing else, put the nodes where the keys say.
		for k in range(3):
			if not _check(_nodes[k].transform.is_equal_approx(_pose(k, t)), "frame %d: node %d is not at the animation's pose: %s, expected %s" % [i, k, _nodes[k].transform, _pose(k, t)]):
				return false
		var verdict := _judge(frame["img"], t, _floor_luma(frame["img"]))
		var codes: Array = verdict["codes"] + _route_codes(frame["stats"])
		verdict["t"] = t
		_trace(verdict)
		if i % 45 == 0 or not codes.is_empty():
			_save(frame["img"], "judged_%03d" % i)
		_metrics["judged_last"] = {"frame": i, "t": t, "codes": codes, "body_px": verdict["body_px"], "shadow_px": verdict["shadow_px"], "wind_m": verdict["wind_m"], "world_black": verdict["world_black"]}
		samples.append([t, verdict["points"]])
		# The shadow's constant offset is judged at the end of the run, so that it cannot hide what the controls say.
		var other := codes.filter(func(code: String) -> bool: return not code.begins_with("shadow_off:"))
		if other.size() < codes.size():
			_shadow_off_frames += 1
		if not _check(other.is_empty(), "judged frame %d: %s" % [i, ", ".join(codes)]):
			return false
		body.append(verdict["body_px"])
		shadow.append(verdict["shadow_px"])
		sway.append(verdict["wind_m"][0])
		tints[_tint_on] = true
	_metrics["judged_frames"] = JUDGED_FRAMES
	_metrics["body_px_max"] = body.max()
	_metrics["shadow_px_max"] = shadow.max()
	_metrics["wind_range_m"] = [sway.min(), sway.max()]
	if not _check(sway.max() - sway.min() >= WIND_MIN_RANGE, "wind did not move node %d: %s" % [WINDY, _metrics["wind_range_m"]]):
		return false
	_metrics["shadow_off_frames"] = _shadow_off_frames
	for what in ["body", "shadow"]:
		var found := _best_lag(samples, what == "shadow")
		_metrics[what + "_lag"] = found
		if not _check(found["lag"] == 0, "the %s is not from the same frame: %s" % [what, found]):
			return false
	return _check(tints.size() == 2, "the recolour never changed inside the judged frames")


# Runs the judge on frames with one defect. Every frame after the first must carry one of `expected`'s codes. With
# `lag_of` ("body" or "shadow") the series must also be found one frame late, and in time again afterwards.
func _run_control(name: String, expected: Array, begin: Callable, end: Callable, late := false, lag_of := "") -> bool:
	if late:
		_clock = _player.current_animation_position
		_player.pause()
	await begin.call()
	var seen := {}
	var missed := []
	var body := []
	var shadow := []
	var samples := []
	for i in range(CONTROL_FRAMES + 1):
		var frame := await _frame(late)
		if i == 0:
			continue # The frame the defect is set in.
		var verdict := _judge(frame["img"], frame["t"], _floor_luma(frame["img"]))
		var codes: Array = verdict["codes"]
		samples.append([frame["t"], verdict["points"]])
		for code in codes:
			seen[code] = int(seen.get(code, 0)) + 1
		body.append(verdict["body_px"])
		shadow.append(verdict["shadow_px"])
		if not expected.any(func(code: String) -> bool: return codes.has(code)):
			missed.append(i)
		if i == 5:
			_save(frame["img"], "control_" + name)
	await end.call()
	if late:
		_player.seek(fposmod(_clock, LOOP), true)
		_player.play()
	_metrics["control_" + name] = {"expected": expected, "seen": seen, "frames": CONTROL_FRAMES, "missed": missed, "body_px_min": body.min(), "shadow_px_min": shadow.min(), "shadow_px_max": shadow.max()}
	if not _check(missed.is_empty(), "control %s: the judge saw none of %s in frames %s" % [name, expected, missed]):
		return false
	var found := {}
	if not lag_of.is_empty():
		found = _best_lag(samples, lag_of == "shadow")
		_metrics["control_" + name]["lag"] = found
		if not _check(found["lag"] == 1, "control %s: the %s was not found one frame late: %s" % [name, lag_of, found]):
			return false
	# The defect must leave with its cause, or the next control would be red for the wrong reason.
	if not await _settle("after control " + name):
		return false
	if lag_of.is_empty():
		return true
	samples = []
	for i in range(CONTROL_FRAMES):
		var frame := await _frame()
		samples.append([frame["t"], _judge(frame["img"], frame["t"], _floor_luma(frame["img"]))["points"]])
	found = _best_lag(samples, lag_of == "shadow")
	return _check(found["lag"] == 0, "after control %s: the %s is still late: %s" % [name, lag_of, found])


# Wind is judged over frames, not in one: a still node is inside the allowed range of a single frame.
func _run_wind_control() -> bool:
	_nodes[WINDY].set_wind_enabled(false)
	var sway := []
	for i in range(CONTROL_FRAMES + 1):
		var frame := await _frame()
		if i > 0:
			var wind: Array = _judge(frame["img"], frame["t"], _floor_luma(frame["img"]))["wind_m"]
			if not _check(not wind.is_empty(), "control wind_missing: node %d was not measured in frame %d" % [WINDY, i]):
				return false
			sway.append(wind[0])
	_nodes[WINDY].set_wind_enabled(true)
	_metrics["control_wind_missing"] = {"wind_range_m": [sway.min(), sway.max()], "frames": CONTROL_FRAMES}
	return _check(sway.max() - sway.min() < WIND_MIN_RANGE, "control wind_missing: the judge saw wind with the wind off: %s" % [sway.max() - sway.min()])


# How far the shadows sit from their place on the coarse ground. Reported, not judged.
func _measure_coarse_ground() -> bool:
	var coarse := _build_paged_world(COARSE_GROUND_SIGMA)
	if not _check(coarse != null, "the coarse ground could not be built"):
		return false
	_world.clear_world()
	_world.world = coarse
	_world.apply_world()
	if not await _settle("coarse ground"):
		return false
	var worst := []
	for i in range(COARSE_GROUND_FRAMES):
		var frame := await _frame()
		worst.append(_judge(frame["img"], frame["t"], _floor_luma(frame["img"]))["shadow_px"])
	_metrics["coarse_ground"] = {"sigma_m": COARSE_GROUND_SIGMA, "frames": worst.size(), "shadow_px_min": worst.min(), "shadow_px_max": worst.max(), "judged": false}
	return true


func _settle(label: String) -> bool:
	var good := 0
	var last := []
	var limit := mini(_deadline, Time.get_ticks_msec() + STARTUP_MSEC)
	while good < SETTLE_FRAMES:
		_renderer = _world.get_renderer()
		var frame := await _frame()
		if Time.get_ticks_msec() >= limit and _settle_image != null:
			_save(_settle_image, "unsettled")
		if not _check(Time.get_ticks_msec() < limit, "%s: no %d good frames in a row before the deadline; last %s" % [label, SETTLE_FRAMES, last]):
			return false
		last = _route_codes(frame["stats"])
		_metrics["settle_last"] = {"label": label, "codes": last}
		if last.is_empty():
			var verdict := _judge(frame["img"], frame["t"], _floor_luma(frame["img"]))
			last = verdict["codes"]
			verdict["label"] = label
			verdict["t"] = frame["t"]
			_metrics["settle_last"] = verdict
			_trace(verdict)
			# A constant shadow offset is no sign of an unfinished start: the judged frames decide on it.
			last = last.filter(func(code: String) -> bool: return not code.begins_with("shadow_off:"))
		good = good + 1 if last.is_empty() else 0
		if good == 0:
			_settle_image = frame["img"]
	return true


func _shadow_rows_late(on: bool) -> void:
	# Test hook of GS-GAME-1's O2 row: the shadow pass keeps the instance rows of the frame before.
	var box := {}
	RenderingServer.call_on_render_thread(func() -> void:
		box["result"] = _renderer.callv("_test_gs_game_1_control", ["O2" if on else "none"]))
	while not box.has("result"):
		await process_frame
	_metrics["shadow_rows_late_" + ("on" if on else "off")] = bool(box["result"].get("switch_observed", false))


func _run() -> void:
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RD runtime required"):
		return
	ProjectSettings.set_setting("rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled", true)
	ProjectSettings.set_setting("rendering/gaussian_splatting/streaming/route_policy", 0)
	ProjectSettings.set_setting("rendering/gaussian_splatting/instance_pipeline/enabled", true)
	ProjectSettings.set_setting("rendering/gaussian_splatting/sorting/force_cpu_sort", false)
	ProjectSettings.set_setting("rendering/gaussian_splatting/animation/wind_enabled", false)
	# The wind is a field in space: with a spatial frequency, each marker of one node sways by its own amount.
	ProjectSettings.set_setting("rendering/gaussian_splatting/animation/wind_spatial_frequency", 0.0)
	ProjectSettings.emit_signal("settings_changed")
	get_root().size = VIEW
	get_root().use_taa = false
	get_root().msaa_3d = Viewport.MSAA_DISABLED
	var world := _build_paged_world(GROUND_SIGMA)
	if not _check(world != null and world.has_hlod_paged_source() and not world.has_resident_gaussian_data(), "the world did not reload as a streamed V4 world"):
		return
	_build_scene(world)
	var begin := Time.get_ticks_msec()
	if not await _settle("startup"):
		return
	_metrics["startup_msec"] = Time.get_ticks_msec() - begin
	if not await _run_judged():
		return

	# Controls: each defect must be red under its own codes, in every frame.
	var nothing := func() -> void: pass
	if not await _run_control("pose_one_frame_late", ["body_off:0", "body_off:1", "body_off:2"], nothing, nothing, true, "body"):
		return
	if not await _run_control("shadow_one_frame_late", ["shadow_off:0", "shadow_off:1", "shadow_off:2"],
			_shadow_rows_late.bind(true), _shadow_rows_late.bind(false), false, "shadow"):
		return
	if not await _run_control("node_missing", ["body_missing:0"],
			func() -> void: _nodes[0].visible = false, func() -> void: _nodes[0].visible = true):
		return
	if not await _run_control("no_shadow", ["shadow_missing:0"],
			func() -> void: _nodes[0].set_cast_shadow(false), func() -> void: _nodes[0].set_cast_shadow(true)):
		return
	# The world leaves the renderer. Hiding its node is not enough: the visible nodes' shared renderer draws it all the same.
	if not await _run_control("world_missing", ["world_black"], _world.clear_world, func() -> void:
			_world.world = world
			_world.apply_world()):
		return
	# The recolour of this frame is withheld: the judge expects the new colour and must miss it.
	if not await _run_control("recolour_missing", ["body_missing:%d" % TINTED], func() -> void:
			_tint_held = true
			_set_tint(true)
			_nodes[TINTED].set_tint(TINT, 0.0), func() -> void:
			_tint_held = false
			_set_tint(false)):
		return
	if not await _run_wind_control():
		return
	if not await _measure_coarse_ground():
		return

	if not _check(_shadow_off_frames == 0, "the shadows sit more than %s px beside their place in %d of %d judged frames" % [SHADOW_LIMIT_PX, _shadow_off_frames, JUDGED_FRAMES]):
		return
	if not _check(await _cleanup(), "the paged world file was not released"):
		return
	_metrics["moving_nodes_status"] = "passed"
	_emit_metrics()
	_report.emit_pass()
	quit(0)
