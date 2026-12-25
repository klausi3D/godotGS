extends "test_hlod_streamed_resize_views.gd"

# #1844: dynamic resolution as a game does it, through scaling_3d_scale, under a budget without room for a second grid. The object is in
# the scene before the world, and every run after the first loads a later world of this process. Each finished picture has to show the world,
# at the detail it has at rest, and no page pool may be built for a size that comes and goes.
const CHANGING_SCENARIO := "Streamed HLOD Changing Resolution"
const VIEW := Vector2i(960, 540)
const SCALES := [0.8, 1.0]
const RUNS := 3
const SWITCH := 7
const FRAMES := 84


func _object() -> GaussianSplatNode3D:
	var asset := GaussianSplatAsset.new()
	var positions := PackedFloat32Array()
	var rotations := PackedFloat32Array()
	var scales := PackedFloat32Array()
	var opacity := PackedFloat32Array()
	var dc := PackedFloat32Array()
	for i in 1024:
		positions.append_array(PackedFloat32Array([(i % 32 - 15.5) * 0.01, ((i >> 5) - 15.5) * 0.01, 0.0]))
		rotations.append_array(PackedFloat32Array([0.0, 0.0, 0.0, 1.0]))
		scales.append_array(PackedFloat32Array([0.01, 0.01, 0.01]))
		opacity.append(6.0)
		dc.append_array(PackedFloat32Array([-1.7, -1.7, 1.7]))
	asset.set_splat_count(1024)
	asset.set_positions(positions)
	asset.set_rotations(rotations)
	asset.set_scales(scales)
	asset.set_sh_dc_coefficients(dc)
	asset.set_opacity_logits(opacity)
	var node := GaussianSplatNode3D.new()
	node.set_splat_asset(asset)
	node.position = Vector3(-1.42, 0.32, -1.6)
	return node


# The splats of a view whose cut no longer changes; -1 (and failed) at the deadline.
func _rest(view: SubViewport, node: GaussianSplatWorld3D, label: String) -> int:
	var same := 0
	var last := -1
	while same < 20:
		var row := await _shadow_frame(view, node)
		if not _check(Time.get_ticks_msec() < _deadline, "%s: not at rest before the deadline (%s)" % [label, row]):
			return -1
		var splats: int = row["splats"] if row["drawn"] else -1
		same = same + 1 if splats > 0 and splats == last else 0
		last = splats
	return last


func _changing(world: GaussianSplatWorld, run: int) -> bool:
	var label := "run %d" % run
	var view := SubViewport.new()
	view.own_world_3d = true
	view.render_target_update_mode = SubViewport.UPDATE_ALWAYS
	view.msaa_3d = Viewport.MSAA_DISABLED
	view.size = VIEW
	get_root().add_child(view)
	view.add_child(_object())
	for i in 10:
		await RenderingServer.frame_post_draw
	var node := _growth_scene(view, world, false)
	var rest := {}
	for scale in [1.0, 0.8, 1.0]:
		view.scaling_3d_scale = scale
		rest[scale] = await _rest(view, node, "%s at %d percent" % [label, roundi(scale * 100)])
		if rest[scale] < 0:
			return false
	var renderer := node.get_renderer()
	var before := renderer.get_render_stats()
	# Without this the switching would prove nothing: there would be room for a second grid.
	var second := int(VIEW.x * 0.8) * int(VIEW.y * 0.8) * 48
	if not _check(before.get("hlod_streaming") == true and int(before.get("hlod_route_live_bytes", 0)) + second > BUDGET_MB * 1024 * 1024,
			"%s: forcing premise: a second grid fits beside %s bytes" % [label, before.get("hlod_route_live_bytes")]):
		return false
	var empty := 0
	var first_empty := ""
	var coarser := 0
	var targets := {}
	for i in FRAMES:
		var scale: float = SCALES[(i / SWITCH) % 2]
		view.scaling_3d_scale = scale
		var row := await _shadow_frame(view, node)
		var stats := renderer.get_render_stats()
		targets[stats.get("hlod_resize_target")] = true
		if not row["drawn"]:
			empty += 1
			if first_empty.is_empty():
				first_empty = "frame %d, %s" % [i, row["reason"]]
		elif int(row["splats"]) * 100 < int(rest[scale]) * 98:
			coarser += 1
	var built := int(renderer.get_render_stats().get("hlod_bundle_builds", -1)) - int(before.get("hlod_bundle_builds", -1))
	_metrics["samples"][label] = {"frames": FRAMES, "empty": empty, "coarser": coarser, "pools": built, "rest_100": rest[1.0], "rest_80": rest[0.8]}
	if not _check(targets.size() == 2, "%s: forcing premise: the resolution did not change (%s)" % [label, targets.keys()]):
		return false
	if not _check(empty == 0, "%s: %d of %d pictures show no world; the first: %s" % [label, empty, FRAMES, first_empty]):
		return false
	if not _check(built == 0 and coarser == 0, "%s: %d pools built, %d pictures coarser than at rest" % [label, built, coarser]):
		return false
	view.queue_free()
	await process_frame
	return true


func _run() -> void:
	_report = GsRuntimeReport.new(CHANGING_SCENARIO)
	_metrics = {"samples": {}}
	_deadline = Time.get_ticks_msec() + TIMEOUT_MSEC
	if not _check(RenderingServer.get_rendering_device() != null and not OS.has_feature("headless"), "Native RenderingDevice required"):
		return
	ProjectSettings.set_setting("rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled", true)
	ProjectSettings.set_setting("rendering/gaussian_splatting/streaming/route_policy", 0)
	ProjectSettings.set_setting("rendering/gaussian_splatting/resident/atlas_vram_budget_override_mb", 0)
	ProjectSettings.set_setting("rendering/gaussian_splatting/hlod/route_vram_budget_mb", BUDGET_MB)
	ProjectSettings.emit_signal("settings_changed")
	_set_size(MAIN)
	RenderingServer.set_default_clear_color(Color.BLACK)
	var world := _build_world(BUDGET_SPLATS)
	if not _check(world != null, "Synthetic HLOD bake failed"):
		return
	for run in RUNS:
		if not await _changing(world, run + 1):
			return
	_metrics["changing_resolution"] = "passed"
	_emit_metrics()
	_report.emit_pass()
	quit(0)
